# SentryDrv — Engineering Guide

`SentryDrv.sys` is a Windows kernel-mode **WDM Volume class upper filter driver** providing transparent **AES-256-XTS** sector encryption, authenticated **Volume Master Key (VMK)** slots (passphrase and optional 256-bit recovery key), and non-destructive in-place volume protection.

---

## Table of Contents

1. [Architecture & Module Map](#architecture--module-map)
2. [Driver Entry, Dual Roles & Access Control](#1-driver-entry-dual-roles--access-control)
3. [Device Filtering, Discovery & PnP Lifecycle](#2-device-filtering-discovery--pnp-lifecycle)
4. [Kernel-Mode Cryptography & Safe Key Lifetime](#3-kernel-mode-cryptography--safe-key-lifetime)
5. [Dual Tail Header Layout & Integrity](#4-dual-tail-header-layout--integrity)
6. [v4 Key Slots: VMK, Recovery Key & Passphrase Reset](#5-v4-key-slots-vmk-recovery-key--passphrase-reset)
7. [Transparent Read/Write Interception & Size Clamping](#6-transparent-readwrite-interception--size-clamping)
8. [In-Place Transformation, Sparse Mode & Chunked Sessions](#7-in-place-transformation-sparse-mode--chunked-sessions)
9. [Control Channel & Session Nonce Masking](#8-control-channel--session-nonce-masking)
10. [Build, Install & Uninstall](#9-build-install--uninstall)
11. [Known Limitations & Design Trade-offs](#known-limitations--design-trade-offs)

---

## Architecture & Module Map

```mermaid
flowchart LR
    UM["Elevated User-Mode Client"]
    FS["Windows Filesystems\n(NTFS / FAT32 / exFAT)"]
    CDO["Control DO\n(DevTypeControl)\nSDDL: SYS + ADM"]
    VFO["Volume Filter DO\n(DevTypeVolumeFilter)\nOne per writable block volume"]
    VOL["Lower Volume Driver\n(volmgr.sys)"]

    UM -- "Control IOCTLs\n(buffered)" --> CDO
    CDO -- "FindVolumeById + RemoveLock" --> VFO
    FS -- "IRP_MJ_READ / WRITE / PnP / IOCTL" --> VFO
    VFO -- "Shadow MDLs & clamped size" --> VOL
```

| File | Responsibility |
| --- | --- |
| [Driver.h](Driver.h) | On-disk header/slot structs (`SENTRYONE_DISK_HEADER`, `SENTRYONE_KEY_SLOT`), crypto/handle/device extensions, layout and crypto constants |
| [driver.cpp](driver.cpp) | `DriverEntry`, `DriverUnload`, dispatch table registration, and Control DO creation |
| [Pnp.h](Pnp.h) / [Pnp.cpp](Pnp.cpp) | `AddDevice` PDO filtering, `IRP_MN_START_DEVICE` probing, `SURPRISE_REMOVAL` / `REMOVE_DEVICE` teardown |
| [Crypto.h](Crypto.h) / [Crypto.cpp](Crypto.cpp) | CNG initialization, CSPRNG, PBKDF2-HMAC-SHA256, v4 VMK slot wrap/unwrap, ref-counted XTS key context, sector transform |
| [DiskIO.h](DiskIO.h) / [DiskIO.cpp](DiskIO.cpp) | Read/write interception, shadow MDLs, tail header writers, sparse in-place transform and rollback |
| [Helper.h](Helper.h) / [Helper.cpp](Helper.cpp) | Volume lookup, tail layout math, FNV-1a checksums, header validation/probing/self-heal, synchronous lower I/O, mount-point query |
| [Ioctl.h](Ioctl.h) / [IoCtl.cpp](IoCtl.cpp) | Volume-stack size clamping, `IOCTL_VOLUME_ONLINE` probing, control IOCTL handlers, per-handle nonce context, session cleanup |
| [SentryDrv.inf](SentryDrv.inf) | Standalone HINF install/uninstall registering `SentryDrv` as a boot-start Volume class upper filter |
| [SentryDrv.vcxproj](SentryDrv.vcxproj) | WDK WDM project targeting `x64` and `ARM64` (`Debug` / `Release`), linking `wdmsec.lib` and `cng.lib` |

---

## 1. Driver Entry, Dual Roles & Access Control

To intercept raw block I/O transparently above `volmgr.sys` while giving an elevated user-mode client a secure management channel inaccessible to unprivileged processes, `SentryDrv` registers two device roles inside one boot-start WDM binary: a single named **Control Device Object (CDO)** and one unnamed **Volume Filter Device Object** per attached writable block volume.

1. [`DriverEntry`](driver.cpp#L30-L86) initializes `g_VolumeList` and `g_VolumeListLock`, then calls `CryptoInit()`.
2. It defaults every `MajorFunction` slot to `DispatchPassThrough` and overrides `CREATE`, `CLOSE`, `READ`, `WRITE`, `DEVICE_CONTROL`, `PNP`, `AddDevice`, and `DriverUnload`.
3. It creates the CDO with `IoCreateDeviceSecure`, `FILE_DEVICE_SECURE_OPEN`, and `SDDL_DEVOBJ_SYS_ALL_ADM_ALL` ([driver.cpp](driver.cpp#L56-L66)) so only `SYSTEM` and local Administrators can open it.
4. It publishes the CDO at `SENTRYONE_NT_DEVICE_NAME` / `SENTRYONE_DOS_DEVICE_NAME` and sets `DO_BUFFERED_IO`.
5. Both [`CONTROL_DEVICE_EXTENSION`](Driver.h#L109-L111) and [`VOLUME_FILTER_EXTENSION`](Driver.h#L114-L161) put `DEVOBJ_TYPE Type` at offset `0` (`DevTypeControl` or `DevTypeVolumeFilter`), so every dispatch routine routes control IOCTLs separately from storage IRPs on the first line.
6. On unload, [`DriverUnload`](driver.cpp#L17-L28) deletes the symbolic link and CDO, then calls `CryptoCleanup()`.

---

## 2. Device Filtering, Discovery & PnP Lifecycle

Windows calls a Volume class upper filter's `AddDevice` for devices we must never encrypt (optical, network/non-block, read-only, EFI/MSR/Recovery partitions, and the OS boot drive), while protected volumes need to start **locked** and survive unplug/removal without use-after-free crashes; `SentryDrv` handles this by filtering PDOs, tracking volumes with `IO_REMOVE_LOCK`, probing headers on start/online, guarding the system drive, and scrubbing state on removal.

1. When PnP enumerates a device, [`AddDevice`](Pnp.cpp#L200-L261) calls [`IsSupportedBlockVolumePdo`](Pnp.cpp#L182-L198) to skip NULL PDOs, non-`FILE_DEVICE_DISK` / non-`FILE_DEVICE_MASS_STORAGE` types, and `FILE_READ_ONLY_DEVICE`.
2. For accepted volumes, `AddDevice` creates a filter DO, assigns a monotonic `VolumeId` via `InterlockedIncrement(&g_NextVolumeId)`, sets `State = SentryOneStateUnprotected`, initializes `StateLock` and `RemoveLock`, records the PDO name, attaches with `IoAttachDeviceToDeviceStack`, copies `DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE`, and inserts into `g_VolumeList`.
3. In [`DispatchPnp`](Pnp.cpp#L5-L165), `IRP_MN_START_DEVICE` is forwarded synchronously via [`PnpStartCompletionRoutine`](Pnp.cpp#L168-L179); once started, it sets `VolumeStarted = TRUE` and calls `ProbeOnDiskHeader(volExt)` (the same sequence runs on `IOCTL_VOLUME_ONLINE` in [`DispatchDeviceControl`](IoCtl.cpp#L48-L73)).
4. When a client calls [`IOCTL_SENTRYONE_QUERY_VOLUMES`](IoCtl.cpp#L109-L187), the driver snapshots up to `SENTRYONE_MAX_VOLUMES * 2` writable block volumes under `g_VolumeListLock` while acquiring each volume's `RemoveLock`.
5. Outside the spin lock at `PASSIVE_LEVEL`, it resolves live DOS mount points via [`QueryVolumeMountPoint`](Helper.cpp#L272-L315) (`IoVolumeDeviceToDosName`) and returns only mounted volumes along with `State`, `HasKeyLoaded`, `HasRecoveryKey`, and `SupportsPassphraseReset` (`HeaderVersion == SENTRYONE_HEADER_VER`).
6. [`IsSystemDriveVolume`](IoCtl.cpp#L3-L30) compares the volume's drive letter to `SharedUserData->NtSystemRoot[0]`, causing `PROTECT_VOLUME`, `BEGIN_TRANSFORM` (protect), and `LOCK_VOLUME` to reject the system drive with `STATUS_ACCESS_DENIED`.
7. Control IOCTLs look up volumes through [`FindVolumeById`](Helper.cpp#L4-L22), which acquires `RemoveLock` while holding `g_VolumeListLock` so a volume cannot disappear mid-operation.
8. On [`IRP_MN_SURPRISE_REMOVAL`](Pnp.cpp#L57-L102), the driver unlinks the volume, clears `VolumeStarted`, detaches `CryptoKey` and `TransformKey`, scrubs all salt/verifier/slot buffers, forces `ProtectedUnlocked` back to `ProtectedLocked`, and releases both key references.
9. On [`IRP_MN_REMOVE_DEVICE`](Pnp.cpp#L104-L155), it performs the same unlink and scrub, waits for active IRPs with `IoReleaseRemoveLockAndWait`, releases the key references, forwards the IRP down, and calls `IoDetachDevice` and `IoDeleteDevice`.

---

## 3. Kernel-Mode Cryptography & Safe Key Lifetime

To run strong, sector-independent disk encryption safely at `DISPATCH_LEVEL` (where `IRP_MJ_READ` completions execute) and destroy keys cleanly without racing in-flight reads, `SentryDrv` uses Windows **CNG** (`cng.sys`) with `BCRYPT_PROV_DISPATCH`, 512-byte sector-indexed XTS tweaks, and reference-counted [`SENTRYONE_CRYPTO_KEY`](Driver.h#L81-L91) contexts.

1. [`CryptoInit`](Crypto.cpp#L46-L87) opens `BCRYPT_XTS_AES_ALGORITHM` with `BCRYPT_PROV_DISPATCH`, caches `BCRYPT_OBJECT_LENGTH` in `g_XtsKeyObjectLength`, and opens `BCRYPT_SHA256_ALGORITHM` with `BCRYPT_ALG_HANDLE_HMAC_FLAG`.
2. [`GenerateRandomBytes`](Crypto.cpp#L104-L114) wraps `BCryptGenRandom(..., BCRYPT_USE_SYSTEM_PREFERRED_RNG)` for VMKs, salts, IVs, and nonces.
3. For legacy v3 unlock, [`DeriveVolumeKeyAndVerifier`](Crypto.cpp#L116-L155) calls `BCryptDeriveKeyPBKDF2` (default `SENTRYONE_PBKDF2_ITERATIONS = 100000`, cap `SENTRYONE_MAX_PBKDF2_ITERATIONS = 10000000` in [Driver.h](Driver.h#L44-L45)) to derive the 64-byte XTS key plus 32-byte verifier, then scrubs the temp buffer.
4. Verifiers and MAC tags are always checked with [`ConstantTimeEqual`](Crypto.cpp#L157-L168) to avoid timing leaks.
5. [`CreateCryptoKeyContext`](Crypto.cpp#L496-L571) runs at `PASSIVE_LEVEL` to allocate `SENTRYONE_CRYPTO_KEY`, its non-paged `KeyObject`, and a pre-allocated `DestroyWorkItem`, creates the symmetric key with `BCRYPT_MESSAGE_BLOCK_LENGTH = 512`, saves `RawXtsKey` (retained only while unlocked for passphrase resets), and sets `RefCount = 1`.
6. [`XtsTransformBufferEx`](Crypto.cpp#L610-L679) verifies 512-byte alignment, skips sectors where [`IsAllZeroSector`](Crypto.cpp#L597-L608) is true (when `SkipZeroSectors` is enabled), sets the 8-byte tweak to `(ByteOffset + offset) / 512`, and calls `BCryptEncrypt` or `BCryptDecrypt` in place.
7. Every active read acquires a key reference through [`AcquireVolumeCryptoKey`](DiskIO.cpp#L720-L744) (incrementing `RefCount` under `StateLock` via [`ReferenceCryptoKey`](Crypto.cpp#L573-L576)).
8. [`ReleaseCryptoKey`](Crypto.cpp#L578-L595) decrements `RefCount`; when it hits `0`, it calls [`DestroyCryptoKeyImmediate`](Crypto.cpp#L7-L28) directly at `PASSIVE_LEVEL`, or else acquires `RemoveLock` and queues [`DestroyCryptoKeyWorkRoutine`](Crypto.cpp#L30-L44) on `DelayedWorkQueue` so `RawXtsKey` and `KeyObject` are scrubbed with `RtlSecureZeroMemory`, destroyed via `BCryptDestroyKey`, and freed safely.

---

## 4. Dual Tail Header Layout & Integrity

Storing metadata at offset `0` would overwrite an existing filesystem's boot sector and shift every disk offset, so `SentryDrv` reserves the last **8 KB** (`SENTRYONE_RESERVED_TAIL = 4096 * 2`) aligned down to a 4 KB boundary to hold two identical 4 KB [`SENTRYONE_DISK_HEADER`](Driver.h#L58-L74) copies (`C_ASSERT` size check at [Driver.h](Driver.h#L76)), keeping `logical offset == physical offset` and surviving formatting and interrupted header writes.

```text
0                              UsableLength           PrimaryOffset         tailBase
|-------- Encrypted User Data --------|-- Backup Header (4KB) --|-- Primary Header (4KB) --|
       logical offset == physical       tailBase - 8KB            tailBase - 4KB
```

1. [`ComputeTailLayout`](Helper.cpp#L48-L58) aligns `tailBase = PhysicalLength & ~(4096ULL - 1)` and sets `BackupOffset = tailBase - 8192`, `PrimaryOffset = tailBase - 4096`, and `UsableLength = BackupOffset` (minimum volume size `SENTRYONE_MIN_VOLUME_SIZE = 64 KB` in [Driver.h](Driver.h#L28); any bytes between `tailBase` and `PhysicalLength` stay outside the tail).
2. [`WriteOnDiskHeader`](DiskIO.cpp#L336-L402) and [`WriteOnDiskHeaderV4`](DiskIO.cpp#L404-L478) write the **backup** copy first and the **primary** copy second via [`SyncLowerVolumeIo`](Helper.cpp#L319-L356), then scrub and free the header buffer so a crash mid-write leaves one intact copy.
3. [`IsValidDiskHeader`](Helper.cpp#L61-L99) verifies magic (`"SENTRY01"` / `0x31305952544E4553ULL`), version (`3` or `4`), `Reserved0 == 0`, valid `KdfIterations`, `SENTRYONE_HDR_FLAG_ENCRYPTED`, aligned/bounded `UsableLength`, and FNV-1a 64-bit checksums from [`ComputeHeaderChecksum`](Helper.cpp#L24-L34) and [`ComputeSlotsChecksum`](Helper.cpp#L36-L46).
4. For v4 headers, it additionally checks that `PasswordSlot` is marked used with valid iterations and that `SENTRYONE_HDR_FLAG_HAS_RECOVERY` matches `RecoverySlot.Flags & SENTRYONE_SLOT_FLAG_USED`.
5. On start/online, [`ProbeOnDiskHeader`](Helper.cpp#L145-L270) queries the physical length with [`SyncQueryLowerVolumeLength`](Helper.cpp#L101-L143) and reads the primary header first.
6. If primary is missing or invalid, it reads the backup header; if valid, it immediately rewrites primary to self-heal it.
7. Once a valid header is found, it caches the header/slot metadata in `VOLUME_FILTER_EXTENSION` and transitions the volume to `SentryOneStateProtectedLocked`.

---

## 5. v4 Key Slots: VMK, Recovery Key & Passphrase Reset

Deriving the XTS disk key directly from a passphrase would require full-disk re-encryption to change it and leave no room for a recovery key, so version 4 (`SENTRYONE_HEADER_VER = 4`) generates a random 64-byte **Volume Master Key (VMK)** per volume and wraps it inside independent, HMAC-SHA256-authenticated [`SENTRYONE_KEY_SLOT`](Driver.h#L49-L56) entries — while still letting legacy v3 headers (`SENTRYONE_HEADER_VER_V3 = 3`, using `Salt` + `KeyVerifier`) be unlocked (reset and recovery return `STATUS_NOT_SUPPORTED` for v3).

1. **Keystream & MAC derivation:** [`ComputeSlotKeystreamAndTag`](Crypto.cpp#L234-L275) builds a 64-byte keystream from `HMAC-SHA256(EncKey, "S1-KS" || Iv || 0x00)` concatenated with `HMAC-SHA256(EncKey, "S1-KS" || Iv || 0x01)`.
2. **Encrypt-then-MAC wrapping:** [`WrapVmkWithDerivedKeys`](Crypto.cpp#L277-L306) XORs the VMK with the keystream into `WrappedVmk`, then computes `Tag = HMAC-SHA256(MacKey, "S1-MAC" || SlotId || Flags || KdfIterations || Salt || Iv || WrappedVmk)`.
3. **Passphrase slot (Slot 0, `SENTRYONE_SLOT_ID_PASSPHRASE`):** [`WrapVmkWithPassphrase`](Crypto.cpp#L308-L356) / [`UnwrapVmkWithPassphrase`](Crypto.cpp#L358-L411) generate/read a 32-byte `Salt` and 16-byte `Iv` and derive `(EncKey, MacKey)` via `BCryptDeriveKeyPBKDF2`.
4. **Recovery slot (Slot 1, `SENTRYONE_SLOT_ID_RECOVERY`, optional):** [`DeriveSlotWrapKeysFromRecoveryKey`](Crypto.cpp#L207-L232) expands the 256-bit CSPRNG recovery key with domain-separated HMAC-SHA256 labels `"SentryOne-RecEnc-v4"` and `"SentryOne-RecMac-v4"` concatenated with `Salt` (`KdfIterations = 0`), used by [`WrapVmkWithRecoveryKey`](Crypto.cpp#L413-L450) / [`UnwrapVmkWithRecoveryKey`](Crypto.cpp#L452-L494).
5. **Verified unwrap:** Every unwrap checks `Tag` with `ConstantTimeEqual` **before** XOR-unwrapping the VMK, returning `STATUS_WRONG_PASSWORD` on mismatch.
6. **Zero-re-encryption passphrase reset:** [`IOCTL_SENTRYONE_RESET_PASSPHRASE`](IoCtl.cpp#L563-L659) re-wraps `activeKey->RawXtsKey` into a new Slot 0 on an unlocked v4 volume, preserves any existing `RecoverySlot`, writes dual v4 headers via `WriteOnDiskHeaderV4`, and updates the cached slot without touching data sectors.
7. **Recovery unlock:** [`IOCTL_SENTRYONE_UNLOCK_WITH_RECOVERY`](IoCtl.cpp#L484-L561) unwraps Slot 1 with the session-unmasked recovery key, builds a new `SENTRYONE_CRYPTO_KEY`, and moves the volume to `ProtectedUnlocked`.

---

## 6. Transparent Read/Write Interception & Size Clamping

To block I/O when locked or transitioning, transparently decrypt reads and encrypt writes when unlocked without mutating caller-owned plaintext write buffers, forbid access to the reserved 8 KB tail headers, and hide those 8 KB from Windows and formatting tools, `SentryDrv` intercepts `IRP_MJ_READ`, `IRP_MJ_WRITE`, and length IOCTLs on every volume filter DO.

1. Both [`DispatchRead`](DiskIO.cpp#L97-L176) and [`DispatchWrite`](DiskIO.cpp#L205-L334) acquire `RemoveLock` and call [`AcquireVolumeCryptoKey`](DiskIO.cpp#L720-L744).
2. They return `STATUS_DEVICE_BUSY` during transitions, return `STATUS_ACCESS_DENIED` when locked, or pass through unprotected / zero-length requests with [`RemoveLockCompletionRoutine`](IoCtl.cpp#L1391-L1406).
3. For protected I/O, [`IsValidProtectedIoRange`](DiskIO.cpp#L5-L30) rejects negative offsets, non-512-byte alignment, integer overflow, and any range extending past `UsableLength`.
4. **Read path:** `DispatchRead` allocates a [`READ_IO_CONTEXT`](Driver.h#L164-L166) carrying the referenced `CryptoKey` and forwards the IRP; [`ReadCompletionRoutine`](DiskIO.cpp#L32-L95) maps `Irp->MdlAddress` via `MmGetSystemAddressForMdlSafe`, checks `Irp->IoStatus.Information <= mdlByteCount`, decrypts in place with `XtsTransformBufferEx(..., FALSE, ctx->CryptoKey->SparseMode)`, frees the context, releases the key, and releases `RemoveLock`.
5. **Write path:** `DispatchWrite` allocates a non-paged `shadowBuf`, [`WRITE_SHADOW_CONTEXT`](Driver.h#L169-L173), and `shadowMdl` (`IoAllocateMdl` + `MmBuildMdlForNonPagedPool`), copies caller plaintext into `shadowBuf`, encrypts it with [`XtsTransformBuffer`](Crypto.cpp#L681-L690) (`SkipZeroSectors = FALSE`), and swaps `Irp->MdlAddress = shadowMdl`.
6. When the write finishes, [`WriteCompletionRoutine`](DiskIO.cpp#L178-L203) restores `OriginalMdl`, frees the shadow MDL/buffer/context, and releases `RemoveLock`. *(Sparse note: initial encryption and reads skip all-zero sectors in sparse mode, while live writes encrypt freshly zeroed sectors to ciphertext that decrypts back to zeros on read.)*
7. **Size clamping:** [`DispatchDeviceControl`](IoCtl.cpp#L75-L95) attaches [`VolumeLengthCompletionRoutine`](IoCtl.cpp#L1408-L1472) to `IOCTL_DISK_GET_LENGTH_INFO`, `IOCTL_DISK_GET_PARTITION_INFO_EX`, `IOCTL_DISK_GET_PARTITION_INFO`, and `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX` on non-unprotected volumes to clamp reported sizes to `UsableLength` (or subtract `SENTRYONE_RESERVED_TAIL` if `UsableLength` is `0`).

---

## 7. In-Place Transformation, Sparse Mode & Chunked Sessions

Protecting an existing volume or unprotecting it back to plaintext must avoid data loss, avoid inflating thin-provisioned virtual disks by encrypting empty zero space, roll back mid-run I/O failures, and let user mode track progress with optional recovery keys; `SentryDrv` solves this with a sparse-aware chunked engine exposed via both single-shot and handle-owned session IOCTLs.

1. [`TransformRangeInPlaceInternal`](DiskIO.cpp#L500-L670) reads `[StartOffset, StartOffset + RangeLength)` in **512 KB** chunks (`SENTRYONE_TRANSFORM_CHUNK_SIZE`, falling back to 4 KB on low memory) via `SyncLowerVolumeIo`.
2. If `SkipZeroSectors` is false, it transforms and writes every chunk; if true and [`IsAllZeroBuffer`](DiskIO.cpp#L480-L498) matches, it issues zero writes; on mixed chunks, it transforms only non-zero 512-byte sectors and flushes each contiguous modified run.
3. On error with `AllowRollback = TRUE` ([`TransformRangeInPlace`](DiskIO.cpp#L672-L694)), it immediately reverses `[StartOffset, committedEnd)`; [`TransformVolumeInPlace`](DiskIO.cpp#L696-L718) sets `AllowRollback = FALSE` because single-shot callers roll back `[0, transformed)` themselves.
4. **Single-shot Protect:** [`IOCTL_SENTRYONE_PROTECT_VOLUME`](IoCtl.cpp#L242-L376) claims `TransitionInProgress`, generates a VMK, wraps Slot 0 (passphrase only, `RecoverySlot = NULL`), encrypts `[0, usableLength)` with `SkipZeroSectors = TRUE`, writes dual v4 headers (`ENCRYPTED | SPARSE`), and rolls back on failure.
5. **Single-shot Unprotect:** [`IOCTL_SENTRYONE_UNPROTECT_VOLUME`](IoCtl.cpp#L702-L800) decrypts `[0, usableLength)` with `activeKey->SparseMode`, rolls back to ciphertext on failure, and wipes both tail headers with `WriteOnDiskHeader(v, FALSE, ...)`.
6. **Chunked step 1 — Begin:** [`IOCTL_SENTRYONE_BEGIN_TRANSFORM`](IoCtl.cpp#L802-L1035) binds the session to `irpSp->FileObject` (`TransformOwner`), unmasks the passphrase and optional recovery key, prepares `TransformKey` and slots (or reuses `CryptoKey` for Unprotect), and returns `PhysicalLength`, `UsableLength`, `HeaderSize`, `ReservedTail`, and `SparseMode`.
7. **Chunked step 2 — Range:** [`IOCTL_SENTRYONE_TRANSFORM_RANGE`](IoCtl.cpp#L1037-L1112) verifies ownership, `Length <= SENTRYONE_MAX_TRANSFORM_RANGE`, and bounds within `TransformUsableLength`, runs `TransformRangeInPlace`, and returns `BytesRead` and `BytesWritten`.
8. **Chunked step 3 — End:** [`IOCTL_SENTRYONE_END_TRANSFORM`](IoCtl.cpp#L1114-L1280) either aborts and scrubs/releases `TransformKey` (`Commit == FALSE`) or commits/wipes dual tail headers (`Commit == TRUE`, leaving the session active on header I/O failure so user mode can roll back and abort).
9. **Orphan cleanup:** On Control DO close, [`DispatchCreateClose`](IoCtl.cpp#L1304-L1389) scans `g_VolumeList`, clears any active session owned by the closing `PFILE_OBJECT`, scrubs its transform metadata, clears `TransitionInProgress`, and releases `TransformKey`.

---

## 8. Control Channel & Session Nonce Masking

To keep raw plaintext passphrases and recovery keys out of IOCTL buffers, stop replayed requests across calls or handles, and serialize state transitions cleanly, `SentryDrv` tracks a per-handle nonce context on the Control DO and guards every volume's `Unprotected` ↔ `ProtectedUnlocked` ↔ `ProtectedLocked` state machine with `StateLock` (`KSPIN_LOCK`) and `TransitionInProgress`.

1. On `IRP_MJ_CREATE` for the Control DO, [`DispatchCreateClose`](IoCtl.cpp#L1304-L1389) allocates a [`CONTROL_HANDLE_CONTEXT`](Driver.h#L94-L100) and stores it in `FileObject->FsContext`.
2. [`IOCTL_SENTRYONE_GET_SESSION_NONCE`](IoCtl.cpp#L189-L240) fills random `Nonce` and `RecoveryNonce` arrays, increments `g_NextSessionId` (skipping `0`), sets `NonceValid = TRUE`, and returns them to the caller.
3. When a credential IOCTL arrives, [`UnmaskAndConsumeSessionPassphrase`](IoCtl.cpp#L1474-L1509) or [`UnmaskAndConsumeSessionRecoveryKey`](IoCtl.cpp#L1511-L1540) (or the inline dual unmask in `BEGIN_TRANSFORM`) checks `NonceValid && SessionId != 0 && SessionId == handleCtx->SessionId`, XOR-unmasks the payload, scrubs both nonce arrays, and immediately sets `NonceValid = FALSE`.
4. The handler immediately scrubs `Irp->AssociatedIrp.SystemBuffer` with `RtlSecureZeroMemory`.
5. Under `StateLock`, invalid states fail with `STATUS_INVALID_DEVICE_STATE` and concurrent transitions fail with `STATUS_DEVICE_BUSY`.
6. On `IRP_MJ_CLOSE`, `DispatchCreateClose` scrubs and frees `CONTROL_HANDLE_CONTEXT` alongside any abandoned transform session.

### Control IOCTL Reference

| IOCTL | Precondition | Purpose |
| --- | --- | --- |
| `IOCTL_SENTRYONE_QUERY_VOLUMES` | Any | List mounted writable block volumes and their state/capabilities |
| `IOCTL_SENTRYONE_GET_SESSION_NONCE` | Open Control handle | Issue a single-use `SessionId`, `Nonce`, and `RecoveryNonce` |
| `IOCTL_SENTRYONE_PROTECT_VOLUME` | `Unprotected`, non-system | Single-shot in-place protect (v4 header, passphrase slot only) |
| `IOCTL_SENTRYONE_UNLOCK_VOLUME` | `ProtectedLocked` | Unlock v4 (Slot 0) or legacy v3 volume with passphrase |
| `IOCTL_SENTRYONE_UNLOCK_WITH_RECOVERY` | `ProtectedLocked`, v4 + recovery | Unlock volume with 256-bit recovery key (Slot 1) |
| `IOCTL_SENTRYONE_RESET_PASSPHRASE` | `ProtectedUnlocked`, v4 | Re-wrap active VMK into a new Slot 0 without re-encrypting disk |
| `IOCTL_SENTRYONE_LOCK_VOLUME` | `ProtectedUnlocked`, non-system | Drop active key (deferred scrub) and block sector I/O |
| `IOCTL_SENTRYONE_UNPROTECT_VOLUME` | `ProtectedUnlocked` | Single-shot in-place decrypt and wipe both tail headers |
| `IOCTL_SENTRYONE_BEGIN_TRANSFORM` | `Unprotected` (protect) / `ProtectedUnlocked` (unprotect) | Start handle-owned chunked session (supports optional recovery key) |
| `IOCTL_SENTRYONE_TRANSFORM_RANGE` | Active session owner | Transform one sector-aligned range (`<= SENTRYONE_MAX_TRANSFORM_RANGE`) |
| `IOCTL_SENTRYONE_END_TRANSFORM` | Active session owner | Commit header change or abort session and release resources |

---

## 9. Build, Install & Uninstall

To build cleanly for both `x64` and `ARM64` and install or remove **only** `SentryDrv` without disturbing other Volume class upper filters (like `fvevol` or `volsnap`), [SentryDrv.vcxproj](SentryDrv.vcxproj) and [SentryDrv.inf](SentryDrv.inf) use a standalone WDM + HINF setup.

1. Build `SentryDrv.sys` with Visual Studio / MSBuild and the WDK using `WindowsKernelModeDriver10.0` (`DriverType = WDM`, `TargetVersion = Windows10`, `Inf2CatNoCatalog = true`), linking `wdmsec.lib` and `cng.lib` for `Debug|x64`, `Release|x64`, `Debug|ARM64`, or `Release|ARM64`.
2. Keep `SentryDrv.sys` in the same folder as [SentryDrv.inf](SentryDrv.inf) and sign appropriately for loading (e.g. test-signing in a VM, since `Inf2CatNoCatalog` is enabled).
3. Install from an elevated prompt (registers `SentryDrv` under Volume class GUID `{71a27cdd-812a-11d0-bec7-08002be2092f}` as `SERVICE_BOOT_START`, `LoadOrderGroup = "PnP Filter"`, using `REG_MULTI_SZ | APPEND` flag `0x00010008`), or uninstall (removes only `SentryDrv` via `FLG_DELREG_MULTI_SZ_DELSTRING` flag `0x00018002`) — replace `NTamd64` with `NTarm64` for ARM64:
   ```cmd
   :: Install
   rundll32.exe setupapi.dll,InstallHinfSection DefaultInstall.NTamd64 132 SentryDrv.inf

   :: Uninstall
   rundll32.exe setupapi.dll,InstallHinfSection DefaultUninstall.NTamd64 132 SentryDrv.inf
   ```
4. Reboot so the boot-start Volume filter attaches or detaches cleanly.

---

## Known Limitations & Design Trade-offs

These constraints are directly visible in the current `SentryDrv` implementation:

- **Header checksums vs. authentication:** Key slots (`PasswordSlot`, `RecoverySlot`) are authenticated with **HMAC-SHA256**, but the outer header checksums (`HeaderChecksum`, `SlotsChecksum`) use **FNV-1a 64-bit** — they detect accidental corruption rather than adversarial tampering of outer fields such as `UsableLength` or `HeaderFlags`.
- **VMK retained while unlocked:** `SENTRYONE_CRYPTO_KEY::RawXtsKey` stays in kernel non-paged pool while a volume is unlocked to support `IOCTL_SENTRYONE_RESET_PASSPHRASE` and is scrubbed on lock/removal/destruction.
- **No crash-journaling during in-place transform:** Mid-run I/O errors are rolled back in software, but sudden power loss during `Protect` or `Unprotect` can leave a volume partially transformed because there is no persistent progress journal.
- **Single-shot vs. chunked recovery key:** Only `IOCTL_SENTRYONE_BEGIN_TRANSFORM` accepts an optional recovery key; single-shot `IOCTL_SENTRYONE_PROTECT_VOLUME` passes `NULL` for `RecoverySlot`.
- **512-byte sectors only:** `XtsTransformBufferEx` and `IsValidProtectedIoRange` require 512-byte sector alignment (`SENTRYONE_SECTOR_SIZE = 512`).
- **System drive and non-block exclusions:** Protecting or locking the OS/system drive is explicitly denied, and read-only, optical, and network devices are skipped.
- **Session nonce scope:** Single-use XOR masking prevents accidental plaintext reuse and simple replay of IOCTL buffers, but it does not defend against an already-elevated `SYSTEM`/Administrator caller with access to the device ACL.
