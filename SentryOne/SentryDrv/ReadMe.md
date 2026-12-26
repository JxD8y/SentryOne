# SentryDrv — Kernel-Mode Volume Encryption Filter Driver

`SentryDrv.sys` is the kernel-mode WDM **Volume class upper filter driver** at the core of SentryOne. It sits directly above Windows' volume manager (`volmgr`) and transparently enforces **AES-256-XTS** sector-level encryption, passphrase-based key derivation (**PBKDF2-HMAC-SHA256**), and access control for protected volumes — without requiring a user-mode background service.

---

## Table of Contents

1. [Why SentryDrv Exists](#why-sentrydrv-exists)
2. [How It Works (Architecture & Design)](#how-it-works-architecture--design)
3. [Project File Map](#project-file-map)
4. [Constants, Headers, and Data Structures](#constants-headers-and-data-structures)
5. [Global State & Synchronization Model](#global-state--synchronization-model)
6. [IOCTL Interface & Shared Contract](#ioctl-interface--shared-contract)
7. [On-Disk Header Format & Offset Translation](#on-disk-header-format--offset-translation)
8. [Secure Passphrase Transport](#secure-passphrase-transport)
9. [Cryptography & Key Lifetime](#cryptography--key-lifetime)
10. [In-Depth Function Reference](#in-depth-function-reference)
    - [driver.cpp](#drivercpp)
    - [Pnp.cpp](#pnpcpp)
    - [IoCtl.cpp](#ioctlcpp)
    - [DiskIO.cpp](#diskiocpp)
    - [Crypto.cpp](#cryptocpp)
    - [Helper.cpp](#helpercpp)
11. [Build & INF Installation](#build--inf-installation)
12. [Known Limitations & Open Audit Findings](#known-limitations--open-audit-findings)

---

## Why SentryDrv Exists

Windows user-mode code cannot intercept arbitrary raw volume reads/writes, filesystem metadata updates, or block-level access from other processes. To achieve transparent, system-wide volume encryption with strong key isolation:

- **Kernel-resident encryption**: All plaintext-to-ciphertext and ciphertext-to-plaintext transformations occur inside `SentryDrv.sys` using kernel-mode CNG (`cng.sys`).
- **No key exposure to user mode**: The 64-byte AES-256-XTS key and 32-byte key verifier are derived entirely inside the kernel from the user's passphrase. User-mode callers never receive or compute the encryption key.
- **Zero background service**: Volume headers are probed on device start/online events, keys live only in kernel non-paged pool while unlocked, and state queries are served directly over a secured control device (`\Device\SentryOneControl`).
- **Hardened access control**: The control device uses `SDDL_DEVOBJ_SYS_ALL_ADM_ALL` with `FILE_DEVICE_SECURE_OPEN`, restricting IOCTL access to `SYSTEM` and local Administrators. Key-bearing and state-changing IOCTLs additionally require `FILE_WRITE_ACCESS` and use `METHOD_BUFFERED`.

---

## How It Works (Architecture & Design)

`SentryDrv.sys` wears two hats inside a single driver binary:

1. **Volume Filter Device Objects (`DevTypeVolumeFilter`)**: Attached via `AddDevice` as an upper filter on the `Volume` device setup class (`{71a27cdd-812a-11d0-bec7-08002be2092f}`). Every volume gets its own filter DO, `VolumeId`, `IO_REMOVE_LOCK`, `KSPIN_LOCK`, and crypto context.
2. **Control Device Object (`DevTypeControl`)**: A single named device (`\Device\SentryOneControl`, symlink `\DosDevices\SentryOneControl`, user-mode path `\\.\SentryOneControl`) that receives administrative IOCTLs from `SentryGui.exe` (and elevated `SentryShell.dll`).

Every dispatch routine inspects `((PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension)->Type` first so control requests and volume I/O never mix.

```mermaid
flowchart TD
    UM["SentryGui.exe / Elevated Client\n(\\\\.\\SentryOneControl)"]
    FS["Windows Filesystem / Raw Volume I/O"]

    subgraph DRV["SentryDrv.sys"]
        CDO["Control DO\n(DevTypeControl)\nSDDL: SYS + ADM"]
        VFO["Volume Filter DO\n(DevTypeVolumeFilter)\n1 per Volume"]
        CNG["Kernel CNG\nXTS-AES-256 (DISPATCH)\nPBKDF2-HMAC-SHA256\nBCryptGenRandom"]
    end

    VOLMGR["Lower Volume Driver\n(volmgr / disk stack)"]

    UM -- "METHOD_BUFFERED IOCTLs" --> CDO
    CDO -- "Lookup by VolumeId\n+ RemoveLock" --> VFO
    CDO -- "Key Derivation / Nonce" --> CNG
    FS -- "IRP_MJ_READ / WRITE\nIOCTL_DISK_GET_* / PnP" --> VFO
    VFO -- "Encrypt / Decrypt\n(+4096 offset shift)" --> CNG
    VFO -- "Shifted IRPs & Shadow MDLs" --> VOLMGR
```

### Volume State Machine

```mermaid
stateDiagram-v2
    [*] --> Unprotected : AddDevice (default)
    Unprotected --> ProtectedLocked : ProbeOnDiskHeader detects\nSENTRY01 v2 header
    Unprotected --> ProtectedUnlocked : IOCTL_SENTRYONE_PROTECT_VOLUME
    ProtectedUnlocked --> ProtectedLocked : IOCTL_SENTRYONE_LOCK_VOLUME
    ProtectedLocked --> ProtectedUnlocked : IOCTL_SENTRYONE_UNLOCK_VOLUME\n(valid verifier)
    ProtectedUnlocked --> Unprotected : IOCTL_SENTRYONE_UNPROTECT_VOLUME
```

| State | Enum Value | Read / Write Behavior | Length IOCTLs |
| --- | --- | --- | --- |
| **Unprotected** | `SentryOneStateUnprotected` (`0`) | Passed straight through untouched (`IoSkipCurrentIrpStackLocation`) | Passed through untouched |
| **Protected (Unlocked)** | `SentryOneStateProtectedUnlocked` (`1`) | Offset shifted `+4096`; writes copied to shadow MDL & encrypted; reads decrypted in completion routine | Subtract `4096` bytes |
| **Protected (Locked)** | `SentryOneStateProtectedLocked` (`2`) | Rejected immediately with `STATUS_ACCESS_DENIED` (`Information = 0`) | Subtract `4096` bytes |

---

## Project File Map

| File | Responsibility |
| --- | --- |
| `../shared.h` | Shared IOCTL codes, device names, limits, state enum, and request/response structs between kernel and user mode |
| `Driver.h` | Pool tag, header format (`SENTRYONE_DISK_HEADER`), crypto key context, control & volume filter extensions, read/write IRP contexts |
| `driver.cpp` | `DriverEntry` and `DriverUnload`; initializes globals, CNG providers, major function table, and control device + symbolic link |
| `Pnp.h` / `Pnp.cpp` | `AddDevice`, `DispatchPnp` (`IRP_MN_START_DEVICE`, `IRP_MN_REMOVE_DEVICE`), and synchronous PnP completion helper |
| `Ioctl.h` / `IoCtl.cpp` | `DispatchDeviceControl` (both filter and control DOs), `DispatchPassThrough`, `DispatchCreateClose`, `VolumeLengthCompletionRoutine`, nonce unmasking |
| `DiskIO.h` / `DiskIO.cpp` | `DispatchRead`, `ReadCompletionRoutine`, `DispatchWrite`, `WriteCompletionRoutine`, `WriteOnDiskHeader`, `AcquireVolumeCryptoKey` |
| `Crypto.h` / `Crypto.cpp` | Kernel CNG wrapper: XTS-AES-256, PBKDF2-HMAC-SHA256, CSPRNG, constant-time compare, ref-counted key lifetime + work-item teardown |
| `Helper.h` / `Helper.cpp` | Safe `FindVolumeById`, `ProbeOnDiskHeader`, `QueryVolumeMountPoint`, and `SyncLowerVolumeIo` |
| `SentryDrv.inf` | Boot-start (`StartType = 0`, `PnP Filter`) Volume class `UpperFilters` installation INF |
| `SentryDrv.vcxproj` | WDM x64/ARM64 kernel driver project linking `wdmsec.lib` and `cng.lib` |

---

## Constants, Headers, and Data Structures

### Key Constants (`shared.h` & `Driver.h`)

| Constant | Value | Purpose |
| --- | --- | --- |
| `SENTRYONE_NT_DEVICE_NAME` | `\Device\SentryOneControl` | NT object namespace name of the control device |
| `SENTRYONE_DOS_DEVICE_NAME` | `\DosDevices\SentryOneControl` | Symbolic link target |
| `SENTRYONE_USER_DEVICE_NAME` | `\\.\SentryOneControl` | Win32 path used by `CreateFileW` |
| `SENTRYONE_POOL_TAG` | `'1rtS'` | Non-paged pool allocation tag |
| `SENTRYONE_HEADER_SIZE` | `4096` | On-disk header size and logical-to-physical byte offset shift (aligned for 512B and 4Kn drives) |
| `SENTRYONE_SECTOR_SIZE` | `512` | XTS-AES data unit size (`BCRYPT_MESSAGE_BLOCK_LENGTH`) and tweak granularity |
| `SENTRYONE_HEADER_MAGIC` | `0x31305952544E4553ULL` | Little-endian `"SENTRY01"` signature |
| `SENTRYONE_HEADER_VER` | `2` | Header format version |
| `SENTRYONE_SALT_SIZE` | `32` | Random per-volume salt length in bytes |
| `SENTRYONE_KEY_VERIFIER_SIZE` | `32` | Derived verifier tag length in bytes |
| `SENTRYONE_XTS_KEY_SIZE` | `64` | Two concatenated 32-byte AES-256 keys for XTS mode |
| `SENTRYONE_MAX_PASSPHRASE_LEN` | `256` | Maximum passphrase length (bytes, excluding NUL) |
| `SENTRYONE_NONCE_SIZE` | `256` | Session XOR pad length (matches max passphrase length) |
| `SENTRYONE_PBKDF2_ITERATIONS` | `100000` | Default PBKDF2-HMAC-SHA256 iteration count when protecting a volume |
| `SENTRYONE_MAX_PBKDF2_ITERATIONS` | `10000000` | Upper sanity cap for header-supplied iteration counts |
| `SENTRYONE_MAX_VOLUMES` | `32` | Max volume entries returned per `IOCTL_SENTRYONE_QUERY_VOLUMES` call |
| `SENTRYONE_VOL_NAME_LEN` | `64` | `WCHAR` buffer size for PDO name (e.g., `\Device\HarddiskVolume3`) |
| `SENTRYONE_MOUNT_POINT_LEN` | `128` | `WCHAR` buffer size for DOS mount point (e.g., `E:` or `C:\Mount\Vol`) |
| `FILE_DEVICE_SENTRYONE` | `0x8000` | Vendor-defined device type for custom IOCTLs |

### Kernel Structures (`Driver.h`)

- **`SENTRYONE_DISK_HEADER`** (`#pragma pack(push, 1)`, `C_ASSERT(sizeof == 4096)`): Persistent on-disk metadata stored at physical byte offset `0`.
- **`SENTRYONE_CRYPTO_KEY`**: Reference-counted encryption context containing:
  - `volatile LONG RefCount` — initialized to `1` while owned by the volume extension; incremented per in-flight read/write.
  - `BCRYPT_KEY_HANDLE KeyHandle` — active CNG XTS-AES-256 key handle.
  - `PUCHAR KeyObject` / `ULONG KeyObjectSize` — non-paged CNG key object backing memory (zeroed with `RtlSecureZeroMemory` before free).
  - `PIO_WORKITEM DestroyWorkItem` — pre-allocated at key creation (`PASSIVE_LEVEL`) so teardown can be safely deferred if the final `ReleaseCryptoKey` drops at `DISPATCH_LEVEL`.
  - `PVOLUME_FILTER_EXTENSION VolExt` & `BOOLEAN HoldsRemoveLock` — used when queueing deferred teardown so `RemoveLock` stays held until `DestroyCryptoKeyWorkRoutine` finishes.
- **`CONTROL_HANDLE_CONTEXT`**: Per-handle session nonce context attached to `FileObject->FsContext` on `DevTypeControl`, containing its own `KSPIN_LOCK Lock`, `ULONGLONG SessionId`, `UCHAR Nonce[256]`, and `BOOLEAN NonceValid`. Eliminates cross-client nonce races and scrubs/frees automatically on `IRP_MJ_CLOSE`.
- **`DEVOBJ_TYPE`**: `DevTypeControl` (`1`) or `DevTypeVolumeFilter` (`2`).
- **`CONTROL_DEVICE_EXTENSION`**: Contains only `DEVOBJ_TYPE Type` (placed at offset 0 so any extension pointer can be checked safely).
- **`VOLUME_FILTER_EXTENSION`**:
  - `Type` (offset 0, matching `CONTROL_DEVICE_EXTENSION`)
  - `ListEntry` & `InVolumeList` — membership in global `g_VolumeList`
  - `RemoveLock` — `IO_REMOVE_LOCK` coordinating active IRPs with `IRP_MN_REMOVE_DEVICE`
  - `VolumeId` — monotonically assigned unique ID via `InterlockedIncrement(&g_NextVolumeId)`
  - `SelfDeviceObject`, `LowerDeviceObject`, `PhysicalDeviceObject`
  - `DeviceName`, `MountPoint`, `VolumeStarted`
  - `StateLock` — `KSPIN_LOCK` protecting state, key pointer, transition flag, and header metadata (spinlock is mandatory because read completion runs at `DISPATCH_LEVEL`)
  - `State`, `TransitionInProgress`
  - `HasKey`, `CryptoKey`, `KdfIterations`, `KeySalt`, `KeyVerifier`, `HeaderProbed`
- **`READ_IO_CONTEXT`**: Holds `PSENTRYONE_CRYPTO_KEY CryptoKey` across an async read so decryption uses the exact key active when the read began (even if the volume is locked mid-I/O).
- **`WRITE_SHADOW_CONTEXT`**: Holds `OriginalMdl`, `ShadowMdl`, and `ShadowBuffer` so writes encrypt into a private non-paged buffer (preventing caller buffer mutation and torn reads of ciphertext) and restore `Irp->MdlAddress` on completion.

---

## Global State & Synchronization Model

| Global | Type | Protected By | Purpose |
| --- | --- | --- | --- |
| `g_ControlDevice` | `PDEVICE_OBJECT` | Init/unload only | Control DO pointer |
| `g_VolumeList` | `LIST_ENTRY` | `g_VolumeListLock` (`KSPIN_LOCK`) | Doubly linked list of attached volume filters |
| `g_NextVolumeId` | `LONG` | `InterlockedIncrement` | Monotonic volume ID counter |
| `g_NextSessionId` | `volatile LONG64` | `InterlockedIncrement64` | Globally unique session ID generator (skips `0`); per-handle nonces live in `CONTROL_HANDLE_CONTEXT` on `FileObject->FsContext` |
| `g_XtsAlgHandle` | `BCRYPT_ALG_HANDLE` | Init/unload only | Global `BCRYPT_XTS_AES_ALGORITHM` (`BCRYPT_PROV_DISPATCH`) provider |
| `g_HmacSha256AlgHandle` | `BCRYPT_ALG_HANDLE` | Init/unload only | Global `BCRYPT_SHA256_ALGORITHM` (`BCRYPT_ALG_HANDLE_HMAC_FLAG`) provider |
| `g_XtsKeyObjectLength` | `ULONG` | Init/unload only | CNG key object allocation size for XTS-AES-256 |

### Lock Ordering

To prevent deadlocks:
- `g_VolumeListLock` may be acquired **outer** to `VolExt->StateLock` (as in `IOCTL_SENTRYONE_QUERY_VOLUMES`), never inside `StateLock`.
- `QueryVolumeMountPoint` (`IoVolumeDeviceToDosName`) requires `PASSIVE_LEVEL`, so `QUERY_VOLUMES` snapshots volume pointers while acquiring `RemoveLock`, drops `g_VolumeListLock`, queries Mount Manager at `PASSIVE_LEVEL`, and then releases `RemoveLock`.
- `TransitionInProgress` acts as a passive-level mutex flag under `StateLock` so slow operations (`BCryptDeriveKeyPBKDF2`, `WriteOnDiskHeader`) never hold a spinlock.

---

## IOCTL Interface & Shared Contract

All control IOCTLs use `METHOD_BUFFERED` on `FILE_DEVICE_SENTRYONE` (`0x8000`):

| IOCTL | Function Code | Access | Input | Output | Purpose |
| --- | --- | --- | --- | --- | --- |
| `IOCTL_SENTRYONE_QUERY_VOLUMES` | `0x801` | `FILE_READ_ACCESS` | None | `SENTRYONE_QUERY_RESPONSE` | Enumerate up to 32 volumes with live DOS mount points, state, and `HasKeyLoaded` |
| `IOCTL_SENTRYONE_GET_SESSION_NONCE` | `0x802` | `FILE_READ_ACCESS \| FILE_WRITE_ACCESS` | None | `SENTRYONE_NONCE_RESPONSE` | Generate & register a 256-byte one-time random nonce and `SessionId` |
| `IOCTL_SENTRYONE_PROTECT_VOLUME` | `0x803` | `FILE_WRITE_ACCESS` | `SENTRYONE_KEY_REQUEST` | None | Derive key with new salt, write 4KB header, transition `Unprotected → ProtectedUnlocked` |
| `IOCTL_SENTRYONE_UNLOCK_VOLUME` | `0x804` | `FILE_WRITE_ACCESS` | `SENTRYONE_KEY_REQUEST` | None | Derive key from stored salt/iterations, constant-time verify, transition `ProtectedLocked → ProtectedUnlocked` |
| `IOCTL_SENTRYONE_LOCK_VOLUME` | `0x805` | `FILE_WRITE_ACCESS` | `SENTRYONE_VOLUME_OP_REQUEST` | None | Detach & release key, transition `ProtectedUnlocked → ProtectedLocked` |
| `IOCTL_SENTRYONE_UNPROTECT_VOLUME` | `0x806` | `FILE_WRITE_ACCESS` | `SENTRYONE_VOLUME_OP_REQUEST` | None | Zero 4KB header on disk, detach & release key, scrub metadata, transition `ProtectedUnlocked → Unprotected` |

Intercepted volume-stack IOCTLs on `DevTypeVolumeFilter`:
- `IOCTL_VOLUME_ONLINE` — forwarded synchronously; sets `VolumeStarted = TRUE` (under `StateLock`) and calls `ProbeOnDiskHeader`.
- `IOCTL_DISK_GET_LENGTH_INFO`, `IOCTL_DISK_GET_PARTITION_INFO_EX`, `IOCTL_DISK_GET_PARTITION_INFO`, `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX` — when volume is protected (locked or unlocked), attaches `VolumeLengthCompletionRoutine` to subtract `4096` bytes from the reported size.

---

## On-Disk Header Format & Offset Translation

Physical offset `0..4095` of a protected volume holds `SENTRYONE_DISK_HEADER`:

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| `0x000` | `8 B` | `Magic` | `0x31305952544E4553ULL` (`"SENTRY01"`) |
| `0x008` | `4 B` | `Version` | Must equal `SENTRYONE_HEADER_VER` (`2`) |
| `0x00C` | `4 B` | `KdfIterations` | PBKDF2-HMAC-SHA256 iterations (`1..10,000,000`) |
| `0x010` | `32 B` | `Salt` | Random salt generated by `BCryptGenRandom` |
| `0x030` | `32 B` | `KeyVerifier` | Bytes `64..95` of PBKDF2 output (used to verify passphrase on unlock) |
| `0x050` | `4016 B` | `Reserved` | Zero-filled padding to 4096 bytes |

Logical offset translation when `State == SentryOneStateProtectedUnlocked`:
- **Physical Offset** = `Logical Offset + 4096`
- **XTS Tweak (8-byte `ULONGLONG`)** = `(Logical Offset + sectorOffsetInBuffer) / 512` (so each 512-byte logical sector has a unique, position-dependent tweak regardless of read/write chunking)
- **Reported Volume Length** = `Physical Length - 4096`

---

## Secure Passphrase Transport

1. User mode opens `\\.\SentryOneControl` (allocating a per-handle `CONTROL_HANDLE_CONTEXT` on `FileObject->FsContext`) and calls `IOCTL_SENTRYONE_GET_SESSION_NONCE` to obtain `(SessionId, Nonce[256])`.
2. User mode computes `MaskedPassphrase[i] = Passphrase[i] ^ Nonce[i]` for `0 <= i < PassphraseLength`.
3. User mode sends `SENTRYONE_KEY_REQUEST` over the **same handle** using `METHOD_BUFFERED` (copied by the I/O Manager into non-paged `SystemBuffer`).
4. Kernel calls `UnmaskAndConsumeSessionPassphrase(handleCtx, ...)`, which validates `PassphraseLength` and `SessionId` against that handle's own context, XOR-unmasks into a stack buffer, **immediately wipes `handleCtx->Nonce` and sets `handleCtx->NonceValid = FALSE`**, and wipes `SystemBuffer` with `RtlSecureZeroMemory` regardless of outcome. On handle close (`IRP_MJ_CLOSE`), `handleCtx->Nonce` is scrubbed and the context is freed.
5. After key derivation completes, all stack buffers (`passphrase`, `salt`, `xtsKey`, `verifier`, `candidateVerifier`, `derived`) are wiped with `RtlSecureZeroMemory`.

---

## Cryptography & Key Lifetime

- **Cipher**: `BCRYPT_XTS_AES_ALGORITHM` opened with `BCRYPT_PROV_DISPATCH`, allowing `BCryptEncrypt` and `BCryptDecrypt` at up to `DISPATCH_LEVEL` (required for `ReadCompletionRoutine`).
- **Block / Data Unit Size**: `BCRYPT_MESSAGE_BLOCK_LENGTH = 512` bytes.
- **KDF**: `BCryptDeriveKeyPBKDF2` using HMAC-SHA256 (`100,000` iterations, `32`-byte random salt) producing `96` bytes:
  - Bytes `0..63` → 64-byte AES-256-XTS key (two 32-byte keys).
  - Bytes `64..95` → 32-byte `KeyVerifier` stored in the header (plaintext verifier does not leak the encryption keys because PBKDF2 output blocks are independent HMAC evaluations).
- **Constant-Time Verification**: `ConstantTimeEqual` accumulates XOR diffs across all 32 bytes without early return to avoid timing side channels.
- **Ref-Counted Destruction**: Every active read holds an extra reference on `SENTRYONE_CRYPTO_KEY`. Locking or unprotecting detaches `VolExt->CryptoKey` and drops the owner's reference; the key object is only destroyed once the last in-flight read completes. If that happens above `PASSIVE_LEVEL`, destruction is marshaled through the pre-allocated `PIO_WORKITEM`.

---

## In-Depth Function Reference

### `driver.cpp`

#### `DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)`
Driver initialization entry point invoked by the kernel loader.
1. Initializes `g_VolumeList` and `g_VolumeListLock`.
2. Calls `CryptoInit()` to open the XTS-AES (`BCRYPT_PROV_DISPATCH`) and HMAC-SHA256 CNG providers and query `g_XtsKeyObjectLength`. Returns immediately on failure.
3. Fills all `DriverObject->MajorFunction[0..IRP_MJ_MAXIMUM_FUNCTION]` slots with `DispatchPassThrough`, then overrides `IRP_MJ_CREATE`, `IRP_MJ_CLOSE`, `IRP_MJ_READ`, `IRP_MJ_WRITE`, `IRP_MJ_DEVICE_CONTROL`, and `IRP_MJ_PNP`.
4. Registers `AddDevice` and `DriverUnload`.
5. Creates `\Device\SentryOneControl` using `IoCreateDeviceSecure` with `FILE_DEVICE_SENTRYONE`, `FILE_DEVICE_SECURE_OPEN`, and `SDDL_DEVOBJ_SYS_ALL_ADM_ALL`. Cleans up CNG handles on failure.
6. Sets `ctrlExt->Type = DevTypeControl`.
7. Creates `\DosDevices\SentryOneControl` symbolic link pointing to `\Device\SentryOneControl`; deletes the control DO and cleans up CNG on failure.
8. Sets `DO_BUFFERED_IO` and clears `DO_DEVICE_INITIALIZING`.

#### `DriverUnload(PDRIVER_OBJECT DriverObject)`
Called when the driver unloads.
1. Deletes the `\DosDevices\SentryOneControl` symbolic link.
2. Deletes `g_ControlDevice` if non-null.
3. Calls `CryptoCleanup()` to close both CNG algorithm handles and reset `g_XtsKeyObjectLength`. (Per-handle nonces are already scrubbed/freed as handles close.)

---

### `Pnp.cpp`

#### `AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject)`
Called by the PnP Manager for each volume PDO enumerated in the `Volume` class.
1. Creates an unnamed `FILE_DEVICE_DISK` filter device object with `FILE_DEVICE_SECURE_OPEN` and `sizeof(VOLUME_FILTER_EXTENSION)`.
2. Zeroes the extension and sets `Type = DevTypeVolumeFilter`, `SelfDeviceObject`, `PhysicalDeviceObject`, unique `VolumeId` (`InterlockedIncrement(&g_NextVolumeId)`), and initial state `SentryOneStateUnprotected`.
3. Initializes `StateLock` (`KeInitializeSpinLock`) and `RemoveLock` (`IoInitializeRemoveLock` with `SENTRYONE_POOL_TAG`).
4. Queries `DevicePropertyPhysicalDeviceObjectName` into `volExt->DeviceName` (up to `sizeof(DeviceName) - sizeof(WCHAR)` so it stays null-terminated; empties on error).
5. Attaches to the device stack via `IoAttachDeviceToDeviceStack`; deletes the DO and returns `STATUS_NO_SUCH_DEVICE` if attachment fails.
6. Propagates `DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE` from `LowerDeviceObject->Flags` and clears `DO_DEVICE_INITIALIZING`.
7. Inserts the extension at the tail of `g_VolumeList` under `g_VolumeListLock` and sets `InVolumeList = TRUE`.

#### `DispatchPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp)`
Handles `IRP_MJ_PNP` for both control and filter DOs.
- If `Type == DevTypeControl`: rejects with `STATUS_INVALID_DEVICE_REQUEST`.
- Acquires `RemoveLock`; if removal is already underway, completes the IRP with the lock failure status.
- **`IRP_MN_START_DEVICE`**: Copies the stack location, sets `PnpStartCompletionRoutine` with a `KEVENT`, forwards synchronously to the lower driver, and waits if `STATUS_PENDING`. On success, sets `volExt->VolumeStarted = TRUE` (under `StateLock`) and calls `ProbeOnDiskHeader(volExt)` to detect an existing `SENTRY01` header. Completes the IRP and releases `RemoveLock`.
- **`IRP_MN_SURPRISE_REMOVAL`**: Unlinks `volExt` from `g_VolumeList` under `g_VolumeListLock`; under `StateLock`, sets `VolumeStarted = FALSE`, detaches `CryptoKey`, clears `HasKey`/`KdfIterations`, scrubs `KeySalt`/`KeyVerifier`, and transitions `ProtectedUnlocked` → `ProtectedLocked`. Calls `ReleaseCryptoKey(oldKey)`, skips stack location, forwards down, and releases `RemoveLock` (keeping `IoDetachDevice`/`IoDeleteDevice` strictly in `IRP_MN_REMOVE_DEVICE`).
- **`IRP_MN_REMOVE_DEVICE`**:
  1. Unlinks `volExt` from `g_VolumeList` under `g_VolumeListLock` (guarded by `InVolumeList`).
  2. Under `StateLock`, detaches `volExt->CryptoKey`, clears `HasKey` and `KdfIterations`, and scrubs `KeySalt` and `KeyVerifier`.
  3. Calls `IoReleaseRemoveLockAndWait(&volExt->RemoveLock, Irp)` so all other active IRPs drain.
  4. Calls `ReleaseCryptoKey(oldKey)` at `PASSIVE_LEVEL`.
  5. Skips stack location and forwards `IRP_MN_REMOVE_DEVICE` down.
  6. Calls `IoDetachDevice` and `IoDeleteDevice`.
- **Default**: Skips stack location, forwards to lower driver, and releases `RemoveLock`.

#### `PnpStartCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)`
Signals the `PKEVENT` passed in `Context` and returns `STATUS_MORE_PROCESSING_REQUIRED` so the caller (`DispatchPnp` for `IRP_MN_START_DEVICE` or `DispatchDeviceControl` for `IOCTL_VOLUME_ONLINE`) retains ownership of the IRP to run post-start probing and complete it.

---

### `IoCtl.cpp`

#### `IsSystemDriveVolume(PVOLUME_FILTER_EXTENSION VolExt)`
Static safeguard running at `PASSIVE_LEVEL`. Compares the volume's DOS mount point (via `QueryVolumeMountPoint`) against `SharedUserData->NtSystemRoot[0]`, matching only the exact OS drive root (not folder-mounted child volumes hosted under `C:\...`). Used to block `IOCTL_SENTRYONE_PROTECT_VOLUME` and `IOCTL_SENTRYONE_LOCK_VOLUME` from locking or shifting the Windows boot drive (`STATUS_ACCESS_DENIED`). `IOCTL_SENTRYONE_UNLOCK_VOLUME` is intentionally not blocked.

#### `DispatchDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)`
Handles `IRP_MJ_DEVICE_CONTROL` for both DO types.

- **Volume Filter Path (`DevTypeVolumeFilter`)**:
  - Acquires `RemoveLock`.
  - **`IOCTL_VOLUME_ONLINE`**: Forwards synchronously using `PnpStartCompletionRoutine` + `KEVENT`. On success, marks `VolumeStarted = TRUE` (under `StateLock`) and calls `ProbeOnDiskHeader(volExt)`. Completes the IRP and releases `RemoveLock`.
  - **`IOCTL_DISK_GET_LENGTH_INFO` / `IOCTL_DISK_GET_PARTITION_INFO_EX` / `IOCTL_DISK_GET_PARTITION_INFO` / `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX`**: Reads `State` under `StateLock`. If not `SentryOneStateUnprotected`, sets `VolumeLengthCompletionRoutine` to subtract `4096` bytes from the returned size and forwards asynchronously.
  - All other volume IOCTLs: copies stack location, attaches `RemoveLockCompletionRoutine`, and forwards asynchronously so `RemoveLock` is released on actual completion.

- **Control Device Path (`DevTypeControl`)**:
  - **`IOCTL_SENTRYONE_QUERY_VOLUMES`**: Validates `outLen >= sizeof(SENTRYONE_QUERY_RESPONSE)`. Under `g_VolumeListLock`, iterates up to `SENTRYONE_MAX_VOLUMES` volumes, acquires each volume's `RemoveLock`, copies `VolumeId`, `DeviceName`, and (`State`, `HasKeyLoaded` under `StateLock`). Drops `g_VolumeListLock`, calls `QueryVolumeMountPoint` at `PASSIVE_LEVEL` for each snapshot entry, caches the result in `v->MountPoint` under `StateLock` (keeping truncated strings consistent on `STATUS_BUFFER_OVERFLOW` and clearing both on other errors), and releases each `RemoveLock`. Sets `resp->Count` and returns `sizeof(SENTRYONE_QUERY_RESPONSE)`.
  - **`IOCTL_SENTRYONE_GET_SESSION_NONCE`**: Validates output buffer and `FileObject->FsContext` (`CONTROL_HANDLE_CONTEXT`), generates 256 random bytes via `GenerateRandomBytes`, allocates a globally unique `SessionId` via `InterlockedIncrement64(&g_NextSessionId)` (skipping `0`), stores `(SessionId, Nonce, NonceValid = TRUE)` under `handleCtx->Lock`, copies `(SessionId, Nonce)` to response, and scrubs the stack copy.
  - **`IOCTL_SENTRYONE_PROTECT_VOLUME`**: Validates input buffer (scrubbing `sysBuf` on any error). Looks up volume by ID via `FindVolumeById` (holds `RemoveLock`). Unmasks and consumes the per-handle session nonce, immediately scrubbing `sysBuf`. Rejects the Windows system drive via `IsSystemDriveVolume(v)` (`STATUS_ACCESS_DENIED`, scrubbing passphrase). Under `StateLock`, verifies `State == SentryOneStateUnprotected` and `!TransitionInProgress`, then sets `TransitionInProgress = TRUE`. At `PASSIVE_LEVEL`: generates 32-byte salt, derives XTS key + verifier (`100,000` iterations), allocates `newKeyCtx` via `CreateCryptoKeyContext`, and writes the 4KB header via `WriteOnDiskHeader`. Under `StateLock`: on success installs `CryptoKey`, copies metadata, sets `HasKey = TRUE`, `HeaderProbed = TRUE`, `State = SentryOneStateProtectedUnlocked`; always clears `TransitionInProgress`. Releases unused `newKeyCtx` on failure, scrubs all key/passphrase buffers, and releases `RemoveLock`.
  - **`IOCTL_SENTRYONE_UNLOCK_VOLUME`**: Same buffer validation, lookup, and per-handle nonce consumption flow (does not block system drive). Under `StateLock`, verifies `State == SentryOneStateProtectedLocked` and `!TransitionInProgress`, copies `KdfIterations`, `KeySalt`, and `KeyVerifier`, sets `TransitionInProgress = TRUE`. At `PASSIVE_LEVEL`: derives candidate key + verifier, verifies with `ConstantTimeEqual` (returns `STATUS_WRONG_PASSWORD` on mismatch), builds `newKeyCtx`. Under `StateLock`: installs key and transitions to `SentryOneStateProtectedUnlocked` on success; always clears `TransitionInProgress`. Scrubs all stack buffers and releases `RemoveLock`.
  - **`IOCTL_SENTRYONE_LOCK_VOLUME`**: Validates input buffer, finds volume, rejects the Windows system drive (`IsSystemDriveVolume`), and under `StateLock` checks `State == SentryOneStateProtectedUnlocked` and `!TransitionInProgress`. Detaches `oldKey = v->CryptoKey`, clears `CryptoKey` / `HasKey`, sets `State = SentryOneStateProtectedLocked`. Calls `ReleaseCryptoKey(oldKey)` outside the spinlock and releases `RemoveLock`.
  - **`IOCTL_SENTRYONE_UNPROTECT_VOLUME`**: Validates input buffer, finds volume, and under `StateLock` checks `State == SentryOneStateProtectedUnlocked` and `!TransitionInProgress`, setting `TransitionInProgress = TRUE`. At `PASSIVE_LEVEL`, wipes physical offset `0..4095` via `WriteOnDiskHeader(v, FALSE, 0, NULL, NULL)`. Under `StateLock`: on success detaches `oldKey`, zeroes `HasKey`, `KdfIterations`, `KeySalt`, `KeyVerifier`, and sets `State = SentryOneStateUnprotected`; always clears `TransitionInProgress`. Calls `ReleaseCryptoKey(oldKey)` and releases `RemoveLock`.

#### `DispatchPassThrough(PDEVICE_OBJECT DeviceObject, PIRP Irp)`
Default handler for all non-overridden `IRP_MJ_*` codes. Rejects requests targeting `DevTypeControl` with `STATUS_INVALID_DEVICE_REQUEST`; for `DevTypeVolumeFilter`, acquires `RemoveLock`, copies the stack location, attaches `RemoveLockCompletionRoutine`, and forwards down via `IoCallDriver`.

#### `DispatchCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)`
Handles `IRP_MJ_CREATE` and `IRP_MJ_CLOSE`.
- For `DevTypeControl`: on `IRP_MJ_CREATE`, allocates and initializes a `CONTROL_HANDLE_CONTEXT` on `FileObject->FsContext` (returning `STATUS_INSUFFICIENT_RESOURCES` on failure); on `IRP_MJ_CLOSE`, scrubs `Nonce` with `RtlSecureZeroMemory` and frees `FsContext`.
- For `DevTypeVolumeFilter`: acquires `RemoveLock`, copies stack location, attaches `RemoveLockCompletionRoutine`, and forwards down.

#### `RemoveLockCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)`
Shared completion routine for pass-through, create/close, and unprotected read/write IRPs. Propagates `PendingReturned` via `IoMarkIrpPending`, calls `IoReleaseRemoveLock(&volExt->RemoveLock, Irp)`, and returns `STATUS_SUCCESS`.

#### `VolumeLengthCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)`
Completion routine for length/partition/geometry queries on protected volumes.
1. Propagates `PendingReturned` via `IoMarkIrpPending`.
2. If the IRP succeeded and `SystemBuffer != NULL`, inspects `IoControlCode` and `IoStatus.Information` and subtracts `SENTRYONE_HEADER_SIZE` (`4096`) from:
   - `GET_LENGTH_INFORMATION::Length.QuadPart`
   - `PARTITION_INFORMATION_EX::PartitionLength.QuadPart`
   - `PARTITION_INFORMATION::PartitionLength.QuadPart`
   - `DISK_GEOMETRY_EX::DiskSize.QuadPart` (when `info >= FIELD_OFFSET(DISK_GEOMETRY_EX, Data)`)
   (Only if the reported length is strictly greater than `4096`.)
3. Releases `RemoveLock` and returns `STATUS_SUCCESS`.

#### `UnmaskAndConsumeSessionPassphrase(PCONTROL_HANDLE_CONTEXT HandleCtx, PSENTRYONE_KEY_REQUEST Req, PUCHAR OutPassphrase, PULONG OutPassphraseLen)`
1. Zeroes output buffer and sets `*OutPassphraseLen = 0`.
2. Rejects `HandleCtx == NULL` with `STATUS_INVALID_HANDLE`, and `PassphraseLength == 0` or `> SENTRYONE_MAX_PASSPHRASE_LEN` with `STATUS_INVALID_PARAMETER` (without consuming the nonce).
3. Under `HandleCtx->Lock`, checks `HandleCtx->NonceValid && Req->SessionId != 0 && Req->SessionId == HandleCtx->SessionId`.
4. If matched: XOR-decodes `Req->MaskedPassphrase[0..len-1]` with `HandleCtx->Nonce`, scrubs `HandleCtx->Nonce`, sets `HandleCtx->NonceValid = FALSE`, and returns `STATUS_SUCCESS`; otherwise returns `STATUS_ACCESS_DENIED`.

---

### `DiskIO.cpp`

#### `IsValidProtectedIoRange(LARGE_INTEGER ByteOffset, ULONG Length)`
Static range validator for reads/writes on protected volumes. Rejects negative `ByteOffset`, offsets above `(ULONGLONG)MAXLONGLONG - SENTRYONE_HEADER_SIZE`, any `(ULONGLONG)Length > (ULONGLONG)MAXLONGLONG - SENTRYONE_HEADER_SIZE - offset` (preventing signed `LONGLONG` overflow after shifting), and any `ByteOffset` or `Length` not aligned to `SENTRYONE_SECTOR_SIZE` (`512`).

#### `AcquireVolumeCryptoKey(PVOLUME_FILTER_EXTENSION VolExt, SENTRYONE_VOLUME_STATE* OutState, BOOLEAN* OutTransitioning)`
Acquires `VolExt->StateLock`, captures `*OutState = VolExt->State` and `*OutTransitioning = VolExt->TransitionInProgress`, and if `!TransitionInProgress && State == SentryOneStateProtectedUnlocked && HasKey && CryptoKey != NULL`, takes an extra reference via `ReferenceCryptoKey` and returns the key pointer before releasing the spinlock.

#### `DispatchRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)`
Handles `IRP_MJ_READ`.
1. Rejects requests targeting `DevTypeControl` (`STATUS_INVALID_DEVICE_REQUEST`).
2. Acquires `RemoveLock`.
3. Calls `AcquireVolumeCryptoKey(volExt, &state, &transitioning)`.
4. If `transitioning`: completes IRP with `STATUS_DEVICE_BUSY` and releases `RemoveLock` (prevents I/O racing with `WriteOnDiskHeader`).
5. If `ProtectedLocked`: drops key ref (if any), completes IRP with `STATUS_ACCESS_DENIED`, releases `RemoveLock`.
6. If `Unprotected` or `Length == 0`: drops key ref, copies stack location, attaches `RemoveLockCompletionRoutine`, and forwards down.
7. Validates `keyCtx != NULL`, `Irp->MdlAddress != NULL`, and `IsValidProtectedIoRange`.
8. Allocates `READ_IO_CONTEXT` from non-paged pool and stores `keyCtx`.
9. Copies stack location to next, adds `SENTRYONE_HEADER_SIZE` (`4096`) to `nextSp->Parameters.Read.ByteOffset.QuadPart`, installs `ReadCompletionRoutine` (called on success, error, and cancel), and forwards down.

#### `ReadCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)`
Runs when a protected read completes (typically at `DISPATCH_LEVEL`).
1. Calls `IoMarkIrpPending` if `Irp->PendingReturned`.
2. If the read succeeded with `Information > 0` and `ctx->CryptoKey != NULL`:
   - Maps `Irp->MdlAddress` with `MmGetSystemAddressForMdlSafe(..., NormalPagePriority)` (fails IRP with `STATUS_INSUFFICIENT_RESOURCES` if null).
   - Verifies `Irp->IoStatus.Information <= (ULONG_PTR)MmGetMdlByteCount(Irp->MdlAddress)` (fails with `STATUS_DATA_ERROR` if out of bounds) before casting to `ULONG`.
   - Reads the original **logical** `ByteOffset` from the current stack location (which was intentionally left unshifted).
   - Calls `XtsTransformBuffer(..., Encrypt = FALSE)` to decrypt in place using the logical offset as the tweak base. On failure, sets `IoStatus.Status` to the error and `Information = 0`.
3. Releases `ctx->CryptoKey` (deferring teardown to `PIO_WORKITEM` with `RemoveLock` held if IRQL > `PASSIVE_LEVEL` and refcount hits 0), frees `ctx`, releases `RemoveLock`, and returns `STATUS_SUCCESS`.

#### `DispatchWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp)`
Handles `IRP_MJ_WRITE`.
1. Same control-DO rejection, `RemoveLock` acquisition, `AcquireVolumeCryptoKey`, `transitioning` (`STATUS_DEVICE_BUSY`), locked rejection, unprotected/zero-length `RemoveLockCompletionRoutine` passthrough, and range/MDL validation (additionally verifying `MmGetMdlByteCount(Irp->MdlAddress) >= writeLen`) as `DispatchRead`.
2. Maps the caller's plaintext buffer via `MmGetSystemAddressForMdlSafe`.
3. Allocates `WRITE_SHADOW_CONTEXT`, a non-paged `shadowBuf` of size `writeLen`, and a `shadowMdl` describing `shadowBuf` (`MmBuildMdlForNonPagedPool`).
4. Copies plaintext into `shadowBuf`, calls `XtsTransformBuffer(..., Encrypt = TRUE)` using the logical `ByteOffset`, and immediately releases `keyCtx` (no longer needed once ciphertext is produced). On encryption error, scrubs `shadowBuf`, frees allocations, and completes with the error.
5. Saves `OriginalMdl`, `ShadowMdl`, and `ShadowBuffer` in `ctx`, swaps `Irp->MdlAddress = shadowMdl`, copies stack location, shifts `nextSp->Parameters.Write.ByteOffset.QuadPart += 4096`, installs `WriteCompletionRoutine`, and forwards down.

#### `WriteCompletionRoutine(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)`
Propagates `PendingReturned`, restores `Irp->MdlAddress = ctx->OriginalMdl`, frees `ShadowMdl`, `ShadowBuffer`, and `ctx`, releases `RemoveLock`, and returns `STATUS_SUCCESS`.

#### `WriteOnDiskHeader(PVOLUME_FILTER_EXTENSION VolExt, BOOLEAN WriteValidHeader, ULONG KdfIterations, const UCHAR* Salt, const UCHAR* KeyVerifier)`
Allocates a zero-filled 4KB non-paged `SENTRYONE_DISK_HEADER` buffer. If `WriteValidHeader` is `TRUE`, populates `Magic`, `Version`, `KdfIterations`, `Salt`, and `KeyVerifier` (validating non-null pointers and non-zero iterations); if `FALSE`, leaves it all zeros to wipe the header. Calls `SyncLowerVolumeIo(..., IRP_MJ_WRITE, hdr, 4096, 0)`, then scrubs and frees `hdr`.

---

### `Crypto.cpp`

#### `DestroyCryptoKeyImmediate(PSENTRYONE_CRYPTO_KEY Ctx)`
Static teardown routine (must run at `PASSIVE_LEVEL`). Calls `BCryptDestroyKey` if `KeyHandle` is set, scrubs and frees `KeyObject`, frees `DestroyWorkItem` via `IoFreeWorkItem`, and frees `Ctx`.

#### `DestroyCryptoKeyWorkRoutine(PDEVICE_OBJECT DeviceObject, PVOID Context)`
`IO_WORKITEM` callback that runs at `PASSIVE_LEVEL`. Saves `volExt = ctx->HoldsRemoveLock ? ctx->VolExt : NULL`, calls `DestroyCryptoKeyImmediate(ctx)`, and releases `volExt->RemoveLock` (using `ctx` as the tag) if acquired.

#### `CryptoInit(VOID)`
Opens `BCRYPT_XTS_AES_ALGORITHM` with `BCRYPT_PROV_DISPATCH`, queries `BCRYPT_OBJECT_LENGTH` into `g_XtsKeyObjectLength` (verifying non-zero), and opens `BCRYPT_SHA256_ALGORITHM` with `BCRYPT_ALG_HANDLE_HMAC_FLAG`. Calls `CryptoCleanup()` on any failure.

#### `CryptoCleanup(VOID)`
Closes `g_HmacSha256AlgHandle` and `g_XtsAlgHandle` if open, and resets `g_XtsKeyObjectLength` to `0`.

#### `GenerateRandomBytes(PUCHAR Buffer, ULONG Len)`
Validates parameters and calls `BCryptGenRandom(NULL, Buffer, Len, BCRYPT_USE_SYSTEM_PREFERRED_RNG)`.

#### `DeriveVolumeKeyAndVerifier(const UCHAR* Passphrase, ULONG PassphraseLen, const UCHAR* Salt, ULONG SaltLen, ULONG Iterations, PUCHAR OutXtsKey, PUCHAR OutVerifier)`
Validates algorithm readiness, passphrase length (`1..256`), non-empty salt, and iteration count (`1..10,000,000`). Runs `BCryptDeriveKeyPBKDF2` with HMAC-SHA256 into a 96-byte stack buffer, splits bytes `0..63` to `OutXtsKey` and `64..95` to `OutVerifier`, and wipes the temporary buffer with `RtlSecureZeroMemory`.

#### `ConstantTimeEqual(const UCHAR* A, const UCHAR* B, ULONG Len)`
OR-accumulates `A[i] ^ B[i]` across all `Len` bytes and returns `diff == 0`, preventing early-exit timing leaks when checking `KeyVerifier`.

#### `CreateCryptoKeyContext(PDEVICE_OBJECT DeviceObject, const UCHAR* XtsKey, PSENTRYONE_CRYPTO_KEY* OutCtx)`
Allocates `SENTRYONE_CRYPTO_KEY` and `KeyObject` from non-paged pool, pre-allocates `DestroyWorkItem` via `IoAllocateWorkItem(DeviceObject)`, creates the symmetric key via `BCryptGenerateSymmetricKey`, sets `BCRYPT_MESSAGE_BLOCK_LENGTH` to `512`, stores `VolExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension`, sets `HoldsRemoveLock = FALSE`, and initializes `RefCount = 1`. Cleans up completely on any failure.

#### `ReferenceCryptoKey(PSENTRYONE_CRYPTO_KEY Ctx)`
Atomically increments `Ctx->RefCount` via `InterlockedIncrement`.

#### `ReleaseCryptoKey(PSENTRYONE_CRYPTO_KEY Ctx)`
Null-safe atomic decrement via `InterlockedDecrement`. When the count reaches `0`:
- At `PASSIVE_LEVEL`: calls `DestroyCryptoKeyImmediate(Ctx)` directly.
- Above `PASSIVE_LEVEL`: acquires `Ctx->VolExt->RemoveLock` (recording `HoldsRemoveLock = TRUE` on success) and queues `DestroyCryptoKeyWorkRoutine` on `DelayedWorkQueue` using the pre-allocated `DestroyWorkItem`.

#### `XtsTransformBuffer(PSENTRYONE_CRYPTO_KEY KeyCtx, PUCHAR Buffer, ULONG Length, ULONGLONG ByteOffset, BOOLEAN Encrypt)`
Encrypts or decrypts `Buffer` in place, 512 bytes at a time. Returns `STATUS_SUCCESS` immediately if `Length == 0`; rejects non-512-byte-aligned `ByteOffset` or `Length`. For each 512-byte sector, computes `ULONGLONG tweak = (ByteOffset + offset) / 512`, calls `BCryptEncrypt` or `BCryptDecrypt` with the 8-byte tweak as `pbIV`, and verifies `cbResult == 512`.

---

### `Helper.cpp`

#### `FindVolumeById(ULONG VolumeId, PVOID LockTag)`
Acquires `g_VolumeListLock`, walks `g_VolumeList` matching `ext->VolumeId == VolumeId`, and if found attempts `IoAcquireRemoveLock(&ext->RemoveLock, LockTag)`. Releases `g_VolumeListLock` and returns the pointer only if the remove lock was acquired (preventing races with PnP removal).

#### `ProbeOnDiskHeader(PVOLUME_FILTER_EXTENSION VolExt)`
Checks `HeaderProbed` and `TransitionInProgress` under `StateLock` and returns early if already probed or transitioning. Otherwise allocates a 4KB non-paged buffer and reads physical offset `0` via `SyncLowerVolumeIo`. On success, re-acquires `StateLock`; if still unprobed, not transitioning, and `Unprotected`, sets `HeaderProbed = TRUE`. If `Magic == SENTRYONE_HEADER_MAGIC`, `Version == 2`, and `KdfIterations` is in `1..10,000,000`, copies `KdfIterations`, `Salt`, and `KeyVerifier` into `VolExt`, leaves `HasKey = FALSE` / `CryptoKey = NULL`, and transitions the volume to `SentryOneStateProtectedLocked`. Always scrubs and frees the temporary buffer.

#### `QueryVolumeMountPoint(PVOLUME_FILTER_EXTENSION VolExt, PWCHAR OutBuf, ULONG OutCch)`
Zeroes `OutBuf`, enforces `PASSIVE_LEVEL`, reads `VolumeStarted` under `StateLock`, verifies `started && PhysicalDeviceObject != NULL`, and calls `IoVolumeDeviceToDosName`. Copies up to `dosName.Length / sizeof(WCHAR)` characters into `OutBuf` via `RtlStringCchCopyNW` (null-terminating on overflow) and frees `dosName.Buffer` with `ExFreePool`.

#### `SyncLowerVolumeIo(PDEVICE_OBJECT LowerDevice, ULONG MajorFunction, PVOID Buffer, ULONG Length, ULONGLONG PhysicalOffset)`
Builds a synchronous `IRP_MJ_READ` or `IRP_MJ_WRITE` IRP with `IoBuildSynchronousFsdRequest` targeting `LowerDevice` at `PhysicalOffset`, calls `IoCallDriver`, waits on the `KEVENT` if `STATUS_PENDING`, verifies `iosb.Information == (ULONG_PTR)Length` on success (returning `STATUS_DATA_ERROR` on short transfers), and returns the resulting `NTSTATUS`.

---

## Build & INF Installation

- **Build**: Open `SentryOne/SentryOne.slnx` in Visual Studio with the Windows Driver Kit (WDK) installed and build `SentryDrv` (`x64`, `Debug` or `Release`; `ARM64` is configured but unverified). Links `wdmsec.lib` and `cng.lib`.
- **INF behavior** (`SentryDrv.inf`):
  - Class: `Volume` (`{71a27cdd-812a-11d0-bec7-08002be2092f}`)
  - Copies `SentryDrv.sys` to `System32\drivers` (`12`)
  - Appends `"SentryDrv"` to `UpperFilters` (`0x00010008` = `FLG_ADDREG_TYPE_MULTI_SZ | FLG_ADDREG_APPEND`)
  - Installs service with `ServiceType = 1` (`SERVICE_KERNEL_DRIVER`), `StartType = 0` (`SERVICE_BOOT_START`), `ErrorControl = 1`, `LoadOrderGroup = "PnP Filter"`.

---

## Known Limitations & Design Notes

The earlier code-review bugs (signed offset check, `TransitionInProgress` I/O guard, system-drive protection, per-handle session nonces, `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX`, MDL/short-transfer checks, `IRP_MN_SURPRISE_REMOVAL`, `RemoveLockCompletionRoutine`, deferred key-destroy `RemoveLock`, `VolumeStarted` synchronization, mount-point truncation consistency, and `SentryDrv.inf` metadata) have been fixed on `master` (`fix/critical-bugs` and `fix/driver-hardening`).

Remaining design limitations / future work:

1. **4KB offset shift**: Enabling or removing protection shifts existing raw volume offsets by 4096 bytes; previously formatted filesystems appear RAW unless reformatted and restored from backup. (A tail header after shrinking the filesystem would eliminate this.)
2. **No header checksum or backup copy**: `SENTRYONE_DISK_HEADER` exists only at physical offset `0..4095` without a CRC/MAC or mirror copy.
3. **Direct key derivation (no key-wrapping slots)**: Changing a passphrase requires re-encrypting the volume, and there is no recovery-key slot yet.
4. **No auto-lock power hook**: Keys are not yet automatically scrubbed on sleep/hibernate/shutdown.
5. **Not yet compile/runtime verified in this environment**: Build `SentryDrv.vcxproj` (`x64` / `ARM64`) with WDK and validate under **Driver Verifier** and **SDV** before real-disk deployment.
