# SentryOne

Volume-level disk encryption utility for Windows using a raw WDM upper volume filter driver, kernel-mode **AES-256-XTS** encryption (CNG / BCrypt), and direct Windows Explorer integration — with **no custom background service**.

---

## Project Structure

```text
SentryOne/
├── SentryOne.slnx                 # Visual Studio solution (SentryDrv, SentryGui, SentryShell)
├── shared.h                       # Kernel/user-mode shared IOCTLs, structs, and constants
├── ReadMe.md
├── SentryDrv/                     # Kernel-mode WDM Volume Filter Driver (SentryDrv.sys)
│   ├── driver.cpp                 # DriverEntry/DriverUnload, Control Device (\Device\SentryOneControl)
│   ├── Driver.h                   # Device extensions, 4KB disk header, ref-counted crypto key struct
│   ├── Pnp.h / Pnp.cpp            # AddDevice, IRP_MN_START_DEVICE, IRP_MN_REMOVE_DEVICE
│   ├── IoCtl.cpp / Ioctl.h        # Control IOCTLs, IOCTL_VOLUME_ONLINE, length adjustment
│   ├── DiskIO.h / DiskIO.cpp      # IRP_MJ_READ / IRP_MJ_WRITE encryption, header write, shadow MDLs
│   ├── Crypto.h / Crypto.cpp      # Kernel CNG: XTS-AES-256, PBKDF2-HMAC-SHA256, BCryptGenRandom
│   ├── Helper.h / Helper.cpp      # Safe FindVolumeById, header probe, IoVolumeDeviceToDosName
│   ├── SentryDrv.inf              # Volume class UpperFilters installation INF
│   └── SentryDrv.vcxproj
└── SentryGui/                     # User-mode UI & Explorer Shell Extension
    ├── SentryGui.cpp              # Out-of-process ImGui + DirectX 11 app (Manager + CLI modes)
    ├── DriverClient.h/.cpp        # Shared Win32 IOCTL client (used by both SentryGui & SentryShell)
    ├── VolumeProgress.h/.cpp      # Native Explorer progress UI (IProgressDialog) for Protect/Unprotect
    ├── SentryGui.vcxproj
    ├── ImGui/                     # Dear ImGui (submodule)
    └── SentryShell/               # In-process COM Shell Extension DLL (SentryShell.dll)
        ├── dllmain.cpp            # DllMain, IClassFactory, DllGetClassObject, DllCanUnloadNow
        ├── SentryShell.h          # CLSIDs, resource IDs, shared helpers
        ├── OverlayHandlers.cpp    # IShellIconOverlayIdentifier (Locked / Unlocked padlocks)
        ├── ContextMenu.cpp        # IContextMenu + IShellExtInit (right-click Drive menu)
        ├── ExecuteCommand.cpp     # IExecuteCommand (intercepts drive double-click / Open)
        ├── StateCache.cpp         # SRWLOCK TTL cache + HKLM fallback + out-of-process launcher
        ├── Registration.cpp       # DllRegisterServer / DllUnregisterServer (regsvr32)
        ├── SentryShell.def        # COM exports
        ├── SentryShell.rc         # Embedded padlock icons & version info
        ├── SentryShell.vcxproj
        └── res/
            ├── locked.ico         # Amber closed padlock overlay (16/32/48/256px)
            └── unlocked.ico       # Emerald open padlock overlay (16/32/48/256px)
```

---

## How It Works

### Architecture

`SentryShell.dll` runs inside `explorer.exe` with **zero DirectX 11 or ImGui dependencies** so UI or GPU issues can never crash Explorer. All privileged operations and UI run out-of-process in an elevated `SentryGui.exe` talking directly to `\\.\SentryOneControl`:

```mermaid
flowchart LR
    E["explorer.exe"] --> S["SentryShell.dll\n(COM Overlays, Menu, Open)"]
    S -- "elevated runas" --> G["SentryGui.exe\n(ImGui + DX11 + IProgressDialog)"]
    G -- "IOCTLs (Admin/SYSTEM)" --> C["\\Device\\SentryOneControl"]
    G -- "write drive states" --> R["HKLM\\SOFTWARE\\SentryOne\\VolumeStates"]
    S -. "read fallback (unelevated)" .-> R
    S -. "direct query (if elevated)" .-> C
    C --> D["SentryDrv.sys\n(WDM Upper Volume Filter)"]
    D --> K["Kernel CNG\n(XTS-AES-256 + PBKDF2-SHA256)"]
    D --> V["Lower Volume Driver\n(volmgr)"]
```

### 1. Kernel Volume Filter Driver (`SentryDrv.sys`)

- Attaches as a `Volume` class upper filter (`AddDevice`) and creates a secured control device (`\Device\SentryOneControl`, `SDDL_DEVOBJ_SYS_ALL_ADM_ALL`).
- Tracks each volume with an `IO_REMOVE_LOCK`, `KSPIN_LOCK` state lock, and `TransitionInProgress` guard to prevent races during concurrent I/O, state transitions, and PnP removal.
- Resolves live DOS mount points (`C:`, `D:`, or folder mount paths) on demand at `PASSIVE_LEVEL` in `IOCTL_SENTRYONE_QUERY_VOLUMES` via `IoVolumeDeviceToDosName`.

#### Volume State Machine

```mermaid
stateDiagram-v2
    [*] --> Unprotected
    Unprotected --> ProtectedUnlocked : PROTECT_VOLUME
    ProtectedUnlocked --> ProtectedLocked : LOCK_VOLUME
    ProtectedLocked --> ProtectedUnlocked : UNLOCK_VOLUME
    ProtectedUnlocked --> Unprotected : UNPROTECT_VOLUME
```

- **Unprotected**: Read/write IRPs pass straight through.
- **ProtectedUnlocked**: All read/write offsets are shifted by `+4096` bytes (past the header). Writes copy into a non-paged shadow MDL and encrypt with AES-256-XTS before passing down; reads decrypt in-place in the completion routine.
- **ProtectedLocked**: Key context is detached and destroyed; read/write IRPs are rejected with `STATUS_ACCESS_DENIED`.

### 2. Encryption & Key Derivation

- **Cipher**: Kernel-mode CNG `BCRYPT_XTS_AES_ALGORITHM` with `BCRYPT_PROV_DISPATCH` so encryption/decryption runs safely up to `DISPATCH_LEVEL`.
- **Sector framing**: 512-byte data units (`BCRYPT_MESSAGE_BLOCK_LENGTH = 512`), encrypted/decrypted sector-by-sector with an 8-byte logical sector index tweak (`ByteOffset / 512`).
- **Key derivation**: User-mode never derives the disk key. `SentryDrv` derives a **64-byte XTS-AES-256 key** + **32-byte key verifier** from the user's passphrase string using `BCryptDeriveKeyPBKDF2` (HMAC-SHA256, `100,000` iterations, 32-byte per-volume random salt from `BCryptGenRandom`).
- **Key verification**: On unlock, the candidate verifier is compared against the header verifier in constant time (`ConstantTimeEqual`).
- **Key lifetime**: Active `BCRYPT_KEY_HANDLE` contexts are reference-counted; if the last reference drops above `PASSIVE_LEVEL`, destruction (`BCryptDestroyKey` + memory scrub) is deferred to a `PIO_WORKITEM`.

#### On-Disk Header (Physical Offset `0`, `4096` bytes)

| Field | Size | Description |
| --- | --- | --- |
| `Magic` | 8 B | `"SENTRY01"` (`0x31305952544E4553`) |
| `Version` | 4 B | Header format version (`2`) |
| `KdfIterations` | 4 B | PBKDF2-HMAC-SHA256 iteration count |
| `Salt` | 32 B | Per-volume random salt |
| `KeyVerifier` | 32 B | Derived verification tag (bytes 64..95) |
| `Reserved` | 4016 B | Zero-filled padding to 4KB |

Because the header occupies the first 4KB, `IOCTL_DISK_GET_LENGTH_INFO`, `IOCTL_DISK_GET_PARTITION_INFO`, and `IOCTL_DISK_GET_PARTITION_INFO_EX` subtract `4096` bytes when a volume is protected.

### 3. Secure Passphrase Transport

1. `SentryGui` pins local request/nonce structs in RAM with `VirtualLock`.
2. Calls `IOCTL_SENTRYONE_GET_SESSION_NONCE` to fetch a one-time `256`-byte random nonce and `SessionId`.
3. XOR-masks the UTF-8 passphrase with the nonce and sends `SENTRYONE_KEY_REQUEST` over `METHOD_BUFFERED` (`FILE_WRITE_ACCESS`).
4. Both kernel and user mode immediately consume/invalidate the nonce and scrub all sensitive buffers with `RtlSecureZeroMemory` / `SecureZeroMemory`.

### 4. Windows Explorer Integration (`SentryShell.dll`)

- **Icon overlays** (`IShellIconOverlayIdentifier`): Shows `locked.ico` on locked drives, `unlocked.ico` on unlocked drives, and no overlay on unprotected drives. Non-root paths are rejected immediately to keep Explorer fast.
- **Context menu** (`IContextMenu` + `IShellExtInit`): Adds state-appropriate entries when right-clicking a drive (**Protect Drive with SentryOne...**, **Unlock Drive with SentryOne...**, **Lock Drive (SentryOne)**, **Turn Off SentryOne Protection...**).
- **Double-click / Open intercept** (`IExecuteCommand`): Overrides the `Drive\shell` default verb (backing up the previous value for clean uninstall). Double-clicking a locked drive opens `SentryGui.exe --unlock "X:\" --open-after`; unlocked/unprotected drives open normally via `explorer.exe "X:\"`.
- **Unelevated state fallback**: Because `explorer.exe` runs unelevated while `\\.\SentryOneControl` requires Admin privileges, `SentryShell.dll` queries the driver directly when permitted and otherwise reads `HKLM\SOFTWARE\SentryOne\VolumeStates` (updated by elevated `SentryGui.exe`).

### 5. Protect / Unprotect Migration (`VolumeProgress.cpp`)

- Uses Windows Shell's native **`IProgressDialog`** (the standard Explorer file-transfer dialog with progress bar, filename, ETA, and Cancel button).
- **Protect**: Scans existing files (skipping `System Volume Information` and `$RECYCLE.BIN`), checks staging space on another drive, copies files to a staging folder, dismounts and calls `PROTECT_VOLUME`, then writes files back through `SentryDrv` (transparently encrypted). Cancelling during staging leaves the original volume untouched.
- **Unprotect**: Requires explicit confirmation in `SentryGui`, stages decrypted files off the protected volume, calls `UNPROTECT_VOLUME`, and restores plaintext files.

---

## Build & Setup

### Building

Open `SentryOne/SentryOne.slnx` in Visual Studio (with WDK installed for `SentryDrv`), or build via MSBuild (`x64`, `Debug` or `Release`):

- `SentryDrv/SentryDrv.vcxproj` → `SentryDrv.sys` (links `wdmsec.lib` and `cng.lib`)
- `SentryGui/SentryGui.vcxproj` → `SentryOne/x64/<Config>/SentryGui.exe`
- `SentryGui/SentryShell/SentryShell.vcxproj` → `SentryOne/x64/<Config>/SentryShell.dll`

### Registering the Explorer Extension

Keep `SentryGui.exe` and `SentryShell.dll` in the same folder, then either click **Install Explorer Extension** in `SentryGui.exe` or run as Administrator:

```cmd
regsvr32 SentryShell.dll
```

To unregister (and restore the previous `Drive\shell` default verb):

```cmd
regsvr32 /u SentryShell.dll
```

Restart `explorer.exe` if overlay icons do not refresh immediately.

### `SentryGui.exe` CLI Modes

| Command | Action |
| --- | --- |
| `SentryGui.exe` | Open the Volume Manager UI |
| `SentryGui.exe --unlock <Drive\|Id> [--open-after]` | Prompt to unlock volume (optionally opens it in Explorer) |
| `SentryGui.exe --protect <Drive\|Id>` | Open Protect Drive UI and run `IProgressDialog` migration |
| `SentryGui.exe --lock <Drive\|Id>` | Dismount and lock volume immediately |
| `SentryGui.exe --unprotect <Drive\|Id>` | Open Unprotect confirmation UI and run `IProgressDialog` migration |
| `SentryGui.exe --open <Drive>` | Prompt to unlock if locked; otherwise open drive normally |
| `SentryGui.exe --install-shell` | Register `SentryShell.dll` |
| `SentryGui.exe --uninstall-shell` | Unregister `SentryShell.dll` |

---

## Notes & Limitations

- **Overlay icon slots**: Windows limits Explorer to 15 active shell icon overlay handlers. `SentryShell.dll` prioritizes its keys with leading spaces, though other sync tools (OneDrive, Dropbox, TortoiseGit) may still compete if all slots are occupied.
- **4KB header offset shift**: Enabling or removing protection shifts raw volume offsets by 4096 bytes. If Windows reports the filesystem needs formatting right after changing header state, `VolumeProgress` preserves the staged backup folder and displays its path instead of deleting it.
- **Initial state visibility**: Run `SentryGui.exe` once after boot/driver load (or invoke a drive action) so `HKLM\SOFTWARE\SentryOne\VolumeStates` reflects current volume states inside unelevated Explorer.
- **Architecture**: `x64` builds are verified; `ARM64` is configured in `SentryDrv.vcxproj` (`cng.lib` linked) but not yet built or tested.
