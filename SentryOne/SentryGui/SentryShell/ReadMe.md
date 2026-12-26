# SentryOne Explorer Integration (`SentryShell.dll` & `SentryGui.exe`)

The SentryOne Explorer integration provides native Windows Explorer support for `SentryDrv.sys` volumes: **padlock icon overlays**, **state-aware drive right-click menus**, **double-click unlock interception**, **native Explorer file migration progress (`IProgressDialog`)**, and an **out-of-process ImGui + DirectX 11 manager/auth UI** — all with **no custom background service**.

---

## Table of Contents

1. [Why This Architecture Exists](#why-this-architecture-exists)
2. [How It Works (Architecture & Data Flow)](#how-it-works-architecture--data-flow)
3. [Project File Map](#project-file-map)
4. [COM Identities, Registry Layout & CLI Contract](#com-identities-registry-layout--cli-contract)
5. [In-Depth Function Reference — `SentryShell.dll`](#in-depth-function-reference--sentryshelldll)
   - [dllmain.cpp](#dllmaincpp)
   - [OverlayHandlers.cpp](#overlayhandlerscpp)
   - [ContextMenu.cpp](#contextmenucpp)
   - [ExecuteCommand.cpp](#executecommandcpp)
   - [StateCache.cpp](#statecachecpp)
   - [Registration.cpp](#registrationcpp)
6. [In-Depth Function Reference — Shared Client (`DriverClient.cpp`)](#in-depth-function-reference--shared-client-driverclientcpp)
7. [In-Depth Function Reference — Migration UI (`VolumeProgress.cpp`)](#in-depth-function-reference--migration-ui-volumeprogresscpp)
8. [In-Depth Function Reference — Manager & Prompt UI (`SentryGui.cpp`)](#in-depth-function-reference--manager--prompt-ui-sentryguicpp)
9. [Build, Registration & Usage](#build-registration--usage)
10. [Known Limitations & Open Audit Findings](#known-limitations--open-audit-findings)

---

## Why This Architecture Exists

Integrating a kernel encryption driver into Windows Explorer introduces three competing constraints:

1. **Explorer stability**: Loading DirectX 11, ImGui, fonts, or heavy UI frameworks inside `explorer.exe` risks GPU driver crashes, memory bloat, and shell hangs. Therefore, `SentryShell.dll` is a minimal, pure Win32/COM DLL with **zero UI/GPU dependencies**. All prompts, migration, and privileged actions run out-of-process in `SentryGui.exe`.
2. **Privilege boundary (UAC)**: `explorer.exe` runs unelevated, while `\\.\SentryOneControl` enforces `SDDL_DEVOBJ_SYS_ALL_ADM_ALL` (Admin/SYSTEM only). Rather than adding a background service or weakening the driver's SDDL, elevated `SentryGui.exe` publishes drive states to read-only `HKLM\SOFTWARE\SentryOne\VolumeStates`. `SentryShell.dll` queries the driver directly if permitted (e.g., an elevated shell) and seamlessly falls back to the registry cache when unelevated.
3. **Explorer responsiveness**: `IShellIconOverlayIdentifier::IsMemberOf` is called for *every* visible item in Explorer. `SentryShell.dll` rejects any path that is not a 2–3 character drive root (`C:` / `C:\`) in `O(1)` before touching locks, the driver, or the registry, and caches drive states behind an `SRWLOCK` with a short TTL (`1000 ms` driver / `2500 ms` registry).

---

## How It Works (Architecture & Data Flow)

```mermaid
flowchart LR
    EX["explorer.exe\n(unelevated)"]

    subgraph SHELL["SentryShell.dll (In-Proc COM, no D3D/ImGui)"]
        OV["OverlayHandlers\nIShellIconOverlayIdentifier\n(locked.ico / unlocked.ico)"]
        CM["ContextMenu\nIShellExtInit + IContextMenu"]
        EC["ExecuteCommand\nIExecuteCommand\n(Drive\\shell default verb)"]
        SC["StateCache\nSRWLOCK + TTL cache"]
    end

    REG["HKLM\\SOFTWARE\\SentryOne\\VolumeStates\n(REG_DWORD per drive letter A-Z)"]

    subgraph GUI["SentryGui.exe (Out-of-Proc, runas)"]
        UI["ImGui + DX11 UI\nManager / Unlock / Protect / Lock / Unprotect"]
        VP["VolumeProgress\nNative IProgressDialog migration"]
        DC["DriverClient\nShared Win32 IOCTL wrapper"]
    end

    DRV["\\\\.\\SentryOneControl\n(SentryDrv.sys)"]

    EX --> OV & CM & EC
    OV & CM & EC --> SC
    SC -. "if elevated" .-> DC
    SC -. "fallback (unelevated)" .-> REG
    CM & EC -- "ShellExecuteExW (runas)" --> UI
    UI --> VP & DC
    UI -- "PublishVolumeStatesToRegistry" --> REG
    VP --> DC
    DC -- "IOCTLs (Admin/SYSTEM)" --> DRV
```

### End-to-End Flows

- **Overlay Rendering**: Explorer calls `IsMemberOf("E:\\", ...)` → `IsDriveRootPath` accepts `"E:\\"` → `GetCachedDriveState` refreshes cache if stale (direct IOCTL or registry fallback) → returns `S_OK` only when the handler matches (`ProtectedLocked` for `locked.ico`, `ProtectedUnlocked` for `unlocked.ico`).
- **Right-Click Menu**: Explorer calls `Initialize` with `CF_HDROP` → verifies single drive root & caches state → `QueryContextMenu` inserts only state-valid entries (Protect if unprotected, Unlock if locked, Lock + Turn Off Protection if unlocked) → `InvokeCommand` spawns elevated `SentryGui.exe` with the matching CLI flag.
- **Double-Click / Open Drive**: Explorer invokes `Drive\shell\SentryOneOpen` via `DelegateExecute` → `CSentryExecuteCommand::Execute` checks cached state → if `ProtectedLocked`, launches elevated `SentryGui.exe --unlock ... --open-after` (which unlocks, dismounts to remount decrypted FS, updates registry, notifies Explorer, and opens the drive); otherwise calls `OpenDriveNormally` (`explorer.exe "X:\"`).
- **Protect / Unprotect Migration**: `SentryGui.exe` runs `VolumeProgress` on a background worker thread with Windows' native `IProgressDialog`, staging files off the target volume to `%TEMP%\SentryOne_Stage_<pid>_<tick>`, dismounting, issuing `PROTECT_VOLUME` or `UNPROTECT_VOLUME`, and restoring files back onto the volume (preserving the staged folder if the volume reports RAW after the 4KB header shift).

---

## Project File Map

| File | Built Into | Responsibility |
| --- | --- | --- |
| `SentryShell/SentryShell.h` | `SentryShell.dll` | Icon resource IDs, CLSID declarations, `DllAddRef`/`DllRelease`, shared helper prototypes |
| `SentryShell/dllmain.cpp` | `SentryShell.dll` | `DllMain`, CLSID definitions, `CClassFactory`, `DllGetClassObject`, `DllCanUnloadNow` |
| `SentryShell/OverlayHandlers.cpp` | `SentryShell.dll` | `CSentryOverlayHandler` (`IShellIconOverlayIdentifier`) for locked & unlocked padlock badges |
| `SentryShell/ContextMenu.cpp` | `SentryShell.dll` | `CSentryContextMenu` (`IShellExtInit`, `IContextMenu`) for drive context menus |
| `SentryShell/ExecuteCommand.cpp` | `SentryShell.dll` | `CSentryExecuteCommand` (`IExecuteCommand`, `IObjectWithSelection`, `IInitializeCommand`) |
| `SentryShell/StateCache.cpp` | `SentryShell.dll` | `SRWLOCK` TTL cache, registry fallback, `IsDriveRootPath`, `LaunchSentryGui`, `OpenDriveNormally` |
| `SentryShell/Registration.cpp` | `SentryShell.dll` | `DllRegisterServer` / `DllUnregisterServer` (`regsvr32`) with default-verb backup & restore |
| `SentryShell/SentryShell.def` | `SentryShell.dll` | Exports `DllCanUnloadNow`, `DllGetClassObject`, `DllRegisterServer`, `DllUnregisterServer` |
| `SentryShell/SentryShell.rc` | `SentryShell.dll` | Embeds `res/locked.ico` (`101`), `res/unlocked.ico` (`102`), and version info |
| `SentryShell/SentryShell.vcxproj` | `SentryShell.dll` | x64 DLL project (links `DriverClient.cpp`; zero ImGui/D3D11 dependencies) |
| `DriverClient.h` / `DriverClient.cpp` | Both | Shared Win32 IOCTL wrapper, path normalization, dismount, shell notifications, error formatting |
| `VolumeProgress.h` / `VolumeProgress.cpp` | `SentryGui.exe` | Two-phase backup/restore migration with native Explorer `IProgressDialog` |
| `SentryGui.cpp` | `SentryGui.exe` | Out-of-process ImGui + DirectX 11 UI, CLI mode dispatcher, registry state publisher, `regsvr32` wrapper |

---

## COM Identities, Registry Layout & CLI Contract

### COM Classes (`dllmain.cpp`)

| Symbol | CLSID | Interface(s) | Purpose |
| --- | --- | --- | --- |
| `CLSID_SentryLockedOverlay` | `{A7E3C1D0-4F2B-4A8E-9C1D-100000000001}` | `IShellIconOverlayIdentifier` | Amber closed padlock (`IDI_SENTRY_LOCKED = 101`) |
| `CLSID_SentryUnlockedOverlay` | `{A7E3C1D0-4F2B-4A8E-9C1D-100000000002}` | `IShellIconOverlayIdentifier` | Emerald open padlock (`IDI_SENTRY_UNLOCKED = 102`) |
| `CLSID_SentryContextMenu` | `{A7E3C1D0-4F2B-4A8E-9C1D-100000000003}` | `IShellExtInit`, `IContextMenu` | Right-click drive menu entries |
| `CLSID_SentryOpenCommand` | `{A7E3C1D0-4F2B-4A8E-9C1D-100000000004}` | `IExecuteCommand`, `IObjectWithSelection`, `IInitializeCommand` | Intercepts drive double-click / Open |

All four register `ThreadingModel = Apartment` under `HKCR\CLSID\{...}\InprocServer32` and add themselves to `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Shell Extensions\Approved`.

### Registry Keys

| Key | Value | Purpose |
| --- | --- | --- |
| `HKLM\...\Explorer\ShellIconOverlayIdentifiers\   SentryOneLocked` | `(Default)` = CLSID | Leading spaces prioritize overlay in Windows' 15-overlay cap |
| `HKLM\...\Explorer\ShellIconOverlayIdentifiers\   SentryOneUnlocked` | `(Default)` = CLSID | Leading spaces prioritize overlay in Windows' 15-overlay cap |
| `HKCR\Drive\shellex\ContextMenuHandlers\SentryOne` | `(Default)` = CLSID | Attaches context menu handler to drives |
| `HKCR\Drive\shell` | `(Default)` = `SentryOneOpen` | Overrides default drive double-click verb |
| `HKCR\Drive\shell\SentryOneOpen` | `ProgrammaticAccessOnly` = `""` | Keeps verb invokable for default double-click without duplicating `"Open"` in right-click menus |
| `HKCR\Drive\shell\SentryOneOpen\command` | `DelegateExecute` = CLSID | Binds verb to `CLSID_SentryOpenCommand` |
| `HKLM\SOFTWARE\SentryOne` | `PreviousDriveDefaultVerb` (`REG_SZ`) | Saved previous `Drive\shell` default verb (restored and deleted on uninstall) |
| `HKLM\SOFTWARE\SentryOne\VolumeStates` | `A`..`Z` (`REG_DWORD`) | Cached `SENTRYONE_VOLUME_STATE` (`0`/`1`/`2`) written by elevated `SentryGui.exe` |

### `SentryGui.exe` CLI Modes

| Command | Behavior |
| --- | --- |
| `SentryGui.exe` | Opens Manager UI listing all volumes |
| `SentryGui.exe --unlock <Drive\|Id> [--open-after]` | Opens Unlock prompt; if `--open-after` is set, opens the drive in Explorer and exits after unlock |
| `SentryGui.exe --protect <Drive\|Id>` | Opens Protect UI to enter passphrase and launch `IProgressDialog` migration |
| `SentryGui.exe --unprotect <Drive\|Id>` | Opens Unprotect confirmation UI and launches `IProgressDialog` migration |
| `SentryGui.exe --lock <Drive\|Id>` | Attempts headless dismount + lock and exits immediately on success; falls back to GUI on failure |
| `SentryGui.exe --open <Drive>` | Unlocks (with `--open-after`) if locked; otherwise opens drive directly via `explorer.exe` and exits |
| `SentryGui.exe --install-shell` | Runs elevated `regsvr32 /s SentryShell.dll` and exits with `0`/`1` |
| `SentryGui.exe --uninstall-shell` | Runs elevated `regsvr32 /u /s SentryShell.dll` and exits with `0`/`1` |

---

## In-Depth Function Reference — `SentryShell.dll`

### `dllmain.cpp`

- **`DllMain(HMODULE hModule, DWORD ulReason, LPVOID lpReserved)`**: On `DLL_PROCESS_ATTACH`, saves `hModule` to `g_hModule` (so `GetModuleFileNameW` resolves `SentryShell.dll` rather than `explorer.exe`) and calls `DisableThreadLibraryCalls` to reduce loader overhead.
- **`DllCanUnloadNow()`**: Returns `S_OK` when `g_DllRefCount == 0`, else `S_FALSE`. Every active COM object and `LockServer(TRUE)` holds a DLL refcount.
- **`DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv)`**: Validates `ppv`, maps `rclsid` to one of the four `HandlerKind` values (else `CLASS_E_CLASSNOTAVAILABLE`), allocates `CClassFactory` with `new (std::nothrow)`, queries `riid`, and releases the creator reference.
- **`CClassFactory`**:
  - Constructor/destructor call `DllAddRef()` / `DllRelease()`.
  - `QueryInterface`: exposes `IID_IUnknown` and `IID_IClassFactory`.
  - `AddRef` / `Release`: atomic refcount via `InterlockedIncrement` / `InterlockedDecrement`; deletes `this` at `0`.
  - `CreateInstance`: rejects aggregation (`CLASS_E_NOAGGREGATION`) and delegates to `CreateOverlayHandler(true/false)`, `CreateContextMenuHandler`, or `CreateExecuteCommandHandler`.
  - `LockServer`: calls `DllAddRef()` if `fLock` is true, else `DllRelease()`.

### `OverlayHandlers.cpp`

- **`CSentryOverlayHandler`**: Constructed with `bool m_ForLocked` (`true` for locked padlock, `false` for unlocked padlock). Tracks DLL lifetime via `DllAddRef`/`DllRelease`.
  - `QueryInterface` / `AddRef` / `Release`: standard atomic COM implementation exposing `IID_IUnknown` and `IID_IShellIconOverlayIdentifier`.
  - **`IsMemberOf(LPCWSTR pwszPath, DWORD dwAttrib)`**: Fast-rejects null or non-drive-root paths via `IsDriveRootPath`. Calls `GetCachedDriveState(root, state)` and returns `S_OK` iff `m_ForLocked && state == ProtectedLocked` or `!m_ForLocked && state == ProtectedUnlocked`.
  - **`GetOverlayInfo(LPWSTR pwszIconFile, int cchMax, int* pIndex, DWORD* pdwFlags)`**: Writes full path of `SentryShell.dll` via `GetModuleFileNameW(g_hModule, ...)`, sets `*pIndex = -(IDI_SENTRY_LOCKED or IDI_SENTRY_UNLOCKED)` (negative means resource ID), and sets `*pdwFlags = ISIOI_ICONFILE | ISIOI_ICONINDEX`.
  - **`GetPriority(int* pPriority)`**: Returns `0` (highest priority in Explorer's `0..100` scale).
- **`CreateOverlayHandler(bool forLocked, REFIID riid, void** ppv)`**: Factory helper allocating `CSentryOverlayHandler` with `new (std::nothrow)`.

### `ContextMenu.cpp`

- **`CSentryContextMenu`**: Implements `IShellExtInit` and `IContextMenu`. Holds `m_DriveRoot[4]`, `m_State`, `m_HasDrive`, and `m_CmdMap` (maps menu item offsets to `CmdProtect`, `CmdUnlock`, `CmdLock`, `CmdUnprotect`).
  - `QueryInterface` / `AddRef` / `Release`: standard atomic COM implementation exposing `IUnknown`, `IShellExtInit`, and `IContextMenu`.
  - **`Initialize(PCIDLIST_ABSOLUTE pidlFolder, IDataObject* pdtobj, HKEY hkeyProgID)`**: Resets previous state, requests `CF_HDROP` (`TYMED_HGLOBAL`) from `pdtobj`, locks `sm.hGlobal`, checks `DragQueryFileW(hDrop, 0xFFFFFFFF, ...) == 1`, retrieves the single path, verifies it via `IsDriveRootPath`, and caches its state with `GetCachedDriveState`. Always unlocks and calls `ReleaseStgMedium`. Returns `S_OK` only if a single drive root was selected.
  - **`QueryContextMenu(HMENU hmenu, UINT indexMenu, UINT idCmdFirst, UINT idCmdLast, UINT uFlags)`**: Returns `0` items when `!m_HasDrive`, `CMF_DEFAULTONLY`, or `idCmdLast - idCmdFirst + 1` lacks space for the required items (`2` when unlocked, `1` otherwise). Inserts separators around state-appropriate menu items:
    - `ProtectedLocked` → **Unlock Drive with SentryOne...** (`CmdUnlock`)
    - `ProtectedUnlocked` → **Lock Drive (SentryOne)** (`CmdLock`) + **Turn Off SentryOne Protection...** (`CmdUnprotect`)
    - `Unprotected` → **Protect Drive with SentryOne...** (`CmdProtect`)
    Returns `MAKE_HRESULT(SEVERITY_SUCCESS, 0, nextOffset)`.
  - **`InvokeCommand(CMINVOKECOMMANDINFO* pici)`**: Rejects null/uninitialized calls, non-integer `lpVerb` via `!IS_INTRESOURCE(pici->lpVerb)` (safe on x64 pointers), and non-integer Unicode `lpVerbW` when `CMINVOKECOMMANDINFOEX` + `CMIC_MASK_UNICODE` is passed. Validates `LOWORD(pici->lpVerb) < m_CmdMap.size()`, formats unquoted CLI arguments (`--protect E:\`, `--unlock E:\`, `--lock E:\`, `--unprotect E:\` so `CommandLineToArgvW` does not escape a closing quote), and spawns elevated `SentryGui.exe` via `LaunchSentryGui(args, true)`.
  - **`GetCommandString(UINT_PTR idCmd, UINT uType, UINT* pReserved, LPSTR pszName, UINT cchMax)`**: Returns status-bar help text for `GCS_HELPTEXTW` and `E_NOTIMPL` for other query types.
- **`CreateContextMenuHandler(REFIID riid, void** ppv)`**: Factory helper.

### `ExecuteCommand.cpp`

- **`CSentryExecuteCommand`**: Implements `IExecuteCommand`, `IObjectWithSelection`, and `IInitializeCommand`. Destructor releases `m_Selection` and calls `DllRelease()`.
  - `QueryInterface` / `AddRef` / `Release`: exposes all three interfaces plus `IUnknown`.
  - **`Initialize(LPCWSTR pszCommandName, IPropertyBag* ppb)`**: No-op returning `S_OK`.
  - **`SetSelection(IShellItemArray* psia)`**: Calls `AddRef()` on the incoming `psia` **before** releasing the old `m_Selection` (prevents COM self-assignment use-after-free).
  - **`GetSelection(REFIID riid, void** ppv)`**: Queries `riid` from `m_Selection` if set, else `E_FAIL`.
  - **`SetKeyState` / `SetParameters` / `SetPosition` / `SetShowWindow` / `SetNoShowUI` / `SetDirectory`**: No-op setters returning `S_OK`.
  - **`Execute()`**: Iterates every item in `m_Selection`, fetches `SIGDN_FILESYSPATH`, and frees it with `CoTaskMemFree`. For drive roots (`IsDriveRootPath`), queries `GetCachedDriveState`: if `ProtectedLocked`, spawns elevated `SentryGui.exe --unlock <root> --open-after` (unquoted so `\"` does not corrupt parsing); otherwise calls `OpenDriveNormally(root)`. For any unexpected non-drive path, calls `ShellExecuteW(..., L"open", path, ...)`.
- **`CreateExecuteCommandHandler(REFIID riid, void** ppv)`**: Factory helper.

### `StateCache.cpp`

- **`LoadRegistryDriveStates(SENTRYONE_VOLUME_STATE outStates[26])`**: Static helper opening `HKLM\SOFTWARE\SentryOne\VolumeStates` **once** per refresh and reading `REG_DWORD` values `A`–`Z` (validating `value <= SentryOneStateProtectedLocked`).
- **`RefreshCacheIfNeeded()`**: Double-checked TTL cache guarded by `SRWLOCK g_CacheLock`:
  - Takes a shared lock first; returns immediately if cache age < TTL (`1000 ms` when driver reachable, `2500 ms` in registry-fallback mode).
  - Otherwise acquires the exclusive lock, re-checks TTL, resets `g_DriveStates[0..25]` to `Unprotected`, and attempts `SentryClient::QueryVolumes`.
  - On success: sets `g_DriverAvailable = true` and populates drive letters via `NormalizeDriveColon`.
  - On failure: sets `g_DriverAvailable = false` and populates `A`–`Z` via `LoadRegistryDriveStates`.
- **`IsDriveRootPath(LPCWSTR path, WCHAR outRoot[4])`**: Fast-path guard rejecting null strings or lengths outside `2..3`, then delegating to `SentryClient::NormalizeDriveRoot`.
- **`GetCachedDriveState(LPCWSTR path, SENTRYONE_VOLUME_STATE& outState)`**: Validates drive root, computes index `root[0] - L'A'`, calls `RefreshCacheIfNeeded()`, and reads `g_DriveStates[idx]` under shared `g_CacheLock`.
- **`LaunchSentryGui(LPCWSTR arguments, bool elevate)`**: Resolves the directory containing `SentryShell.dll` via `GetModuleFileNameW(g_hModule, ...)` (verifying `0 < pathLen < MAX_PATH`), appends `SentryGui.exe`, and launches it via `ShellExecuteExW` (`runas` when `elevate == true`, else `open`).
- **`OpenDriveNormally(LPCWSTR driveRoot)`**: Normalizes drive root and runs `ShellExecuteW(nullptr, L"open", L"explorer.exe", "\"X:\\\"", ...)` to avoid recursing into the `Drive\shell` default verb override.

### `Registration.cpp`

- **`SetRegString` / `ReadRegString`**: Thin Win32 registry helpers for `REG_SZ` write (with `RegCreateKeyExW`) and read (validating `type == REG_SZ`).
- **`RegisterClsid(REFCLSID clsid, LPCWSTR friendlyName, LPCWSTR dllPath)`**: Creates `HKCR\CLSID\{guid}` (friendly name), `InprocServer32` (DLL path + `ThreadingModel = Apartment`), and adds `{guid}` to `HKLM\...\Shell Extensions\Approved`.
- **`UnregisterClsid(REFCLSID clsid)`**: Deletes `HKCR\CLSID\{guid}` tree and removes `{guid}` from `Shell Extensions\Approved`.
- **`DllRegisterServer()`**: Checks `GetModuleFileNameW` truncation (`0 < pathLen < MAX_PATH`), registers all four CLSIDs, checks every `SetRegString` return value (returning `E_FAIL` on failure), writes both `ShellIconOverlayIdentifiers` entries (with 3 leading spaces), registers `Drive\shellex\ContextMenuHandlers\SentryOne`, backs up any existing non-`SentryOneOpen` `Drive\shell` default value to `HKLM\SOFTWARE\SentryOne\PreviousDriveDefaultVerb`, creates `Drive\shell\SentryOneOpen` with `ProgrammaticAccessOnly = ""` and `DelegateExecute`, ensures `HKLM\SOFTWARE\SentryOne\VolumeStates` exists, and calls `SHChangeNotify(SHCNE_ASSOCCHANGED, ...)`.
- **`DllUnregisterServer()`**: Deletes both overlay keys, the context menu key, and `Drive\shell\SentryOneOpen`. Restores `PreviousDriveDefaultVerb` if present (otherwise deletes `Drive\shell`'s default value), **deletes `PreviousDriveDefaultVerb`** from `HKLM\SOFTWARE\SentryOne`, unregisters all four CLSIDs, and notifies the shell.

---

## In-Depth Function Reference — Shared Client (`DriverClient.cpp`)

Compiled into **both** `SentryShell.dll` and `SentryGui.exe`. Has zero UI or DirectX dependencies.

- **`NormalizeDriveColon(LPCWSTR input, WCHAR outColon[3])`**: Accepts `X`, `X:`, `X:\`, or `X:/` (ASCII letters, case-insensitive) and outputs uppercase `X:`.
- **`NormalizeDriveRoot(LPCWSTR input, WCHAR outRoot[4])`**: Calls `NormalizeDriveColon` and appends `\`, outputting `X:\`.
- **`IsSystemDrive(LPCWSTR mountPoint)`**: Returns `true` if the normalized drive letter matches `GetSystemWindowsDirectoryW` or `%SystemDrive%` (used to block protecting/locking the OS boot volume).
- **`BuildVolumeWin32Path(const SENTRYONE_VOLUME_INFO& vol)`**: Returns `\\.\X:` for drive-letter mounts, or `\\?\GLOBALROOT<DeviceName>` (prepending `\Device\` if absent) for unmounted volumes.
- **`OpenControlDevice(DWORD desiredAccess)`**: Opens `\\.\SentryOneControl` via `CreateFileW` (`OPEN_EXISTING`, `FILE_SHARE_READ | FILE_SHARE_WRITE`).
- **`QueryVolumes(SENTRYONE_QUERY_RESPONSE& outResp, DWORD* outError)`**: Opens control device with `GENERIC_READ` (retrying `GENERIC_READ | GENERIC_WRITE` on failure), sends `IOCTL_SENTRYONE_QUERY_VOLUMES`, verifies `bytesReturned >= sizeof(outResp)`, clamps `outResp.Count` to `SENTRYONE_MAX_VOLUMES`, closes handle, and returns Win32 error if requested.
- **`MatchMountPoint(LPCWSTR volMountPoint, LPCWSTR target)`**: Static matcher comparing normalized drive colons if both are drive letters, or case-insensitive string compare (`_wcsicmp`) for folder mount paths.
- **`FindVolumeByDriveRoot(LPCWSTR driveRoot, SENTRYONE_VOLUME_INFO& outInfo, DWORD* outError)`**: Queries volumes and matches `MountPoint` against `driveRoot`; returns `ERROR_NOT_FOUND` if missing.
- **`FindVolumeByArg(LPCWSTR arg, SENTRYONE_VOLUME_INFO& outInfo, DWORD* outError)`**: Queries volumes; if `arg` is all ASCII digits, matches `VolumeId` first; otherwise matches `MountPoint` or `DeviceName`.
- **`SendPassphraseIoctl(DWORD ioctlCode, ULONG volumeId, const char* passphraseUtf8, size_t passphraseLen, DWORD* outError)`**: Static helper used by `ProtectVolume` and `UnlockVolume`.
  1. Validates `1 <= passphraseLen <= SENTRYONE_MAX_PASSPHRASE_LEN`.
  2. Opens control device with `GENERIC_READ | GENERIC_WRITE`.
  3. Calls `VirtualLock` on stack `nonceResp` and `keyReq` and records whether each lock succeeded.
  4. Issues `IOCTL_SENTRYONE_GET_SESSION_NONCE` and verifies `bytesReturned >= sizeof(nonceResp)` and `nonceResp.SessionId != 0`.
  5. XOR-masks passphrase with `nonceResp.Nonce` into `keyReq.MaskedPassphrase`, then immediately scrubs `nonceResp`.
  6. Sends `ioctlCode` (`PROTECT` or `UNLOCK`) over the same handle (matching the kernel's per-handle `CONTROL_HANDLE_CONTEXT`).
  7. In `Cleanup`, wipes both structs with `SecureZeroMemory`, calls `VirtualUnlock` only for buffers that locked successfully, and closes the handle.
- **`ProtectVolume` / `UnlockVolume`**: Thin wrappers over `SendPassphraseIoctl`.
- **`SendSimpleOp(DWORD ioctlCode, ULONG volumeId, DWORD* outError)`**: Sends `SENTRYONE_VOLUME_OP_REQUEST` for `LockVolume` / `UnprotectVolume`.
- **`LockVolume` / `UnprotectVolume`**: Thin wrappers over `SendSimpleOp`.
- **`LockAndDismountVolume(const SENTRYONE_VOLUME_INFO& vol, HANDLE* outLockedHandle, DWORD* outError)`**: Opens volume handle via `BuildVolumeWin32Path` (`GENERIC_READ | GENERIC_WRITE`), acquires an exclusive lock (`FSCTL_LOCK_VOLUME`), and calls `FSCTL_DISMOUNT_VOLUME` (unlocking and failing cleanly if either step fails). If `outLockedHandle` is provided, returns the locked handle so the caller holds exclusive access across header/lock transitions; otherwise unlocks and closes immediately.
- **`DismountVolume(const SENTRYONE_VOLUME_INFO& vol, DWORD* outError)`**: Thin wrapper calling `LockAndDismountVolume(vol, nullptr, outError)`.
- **`GetVolumeSizeBytes(const SENTRYONE_VOLUME_INFO& vol, ULONGLONG& outBytes, DWORD* outError)`**: Opens volume read-only and sends `IOCTL_DISK_GET_LENGTH_INFO`. (When protected, returns the `-4096` adjusted size reported by `SentryDrv`.)
- **`GetVolumeLabelAndFs(LPCWSTR mountPoint, std::wstring& outLabel, std::wstring& outFs)`**: Calls `GetVolumeInformationW` on the normalized drive root.
- **`NotifyShellDriveChanged(LPCWSTR mountPoint)`**: Posts `SHCNE_UPDATEITEM` and `SHCNE_UPDATEDIR` for the drive root (if valid) plus `SHCNE_ASSOCCHANGED` (`SHCNF_FLUSHNOWAIT`) so Explorer refreshes icons and overlays.
- **`OpenDriveInExplorer(LPCWSTR mountPoint)`**: Launches `explorer.exe "X:\"` via `ShellExecuteW`.
- **`StateToLabel(SENTRYONE_VOLUME_STATE state)`**: Maps enum values to `"Unprotected"`, `"Protected (Unlocked)"`, `"Protected (Locked)"`, or `"Unknown"`.
- **`FormatWin32Error(DWORD err)`**: Friendly messages for driver-missing (`ERROR_FILE_NOT_FOUND`/`PATH_NOT_FOUND`), elevation (`ERROR_ACCESS_DENIED`), and bad password (`ERROR_INVALID_PASSWORD`/`ERROR_WRONG_PASSWORD`); falls back to `FormatMessageA`.

---

## In-Depth Function Reference — Migration UI (`VolumeProgress.cpp`)

- **`ProgressDialogGuard`**: RAII wrapper around COM `IProgressDialog` (`CLSID_ProgressDialog`).
  - Constructor calls `CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)`.
  - `Start`: creates `IProgressDialog`, sets title/initial lines/cancel message, and launches with `PROGDLG_NORMAL | PROGDLG_AUTOTIME | PROGDLG_NOMINIMIZE`.
  - `Update`: updates lines 1 & 2 (compact-path on line 2) and calls `SetProgress64`.
  - `Cancelled`: polls `HasUserCancelled()`.
  - `Close` / Destructor: calls `StopProgressDialog()`, releases the interface, and balances `CoUninitialize()`.
- **`NormalizeMountRoot(LPCWSTR mountPoint, std::wstring& outRoot)`**: Normalizes both drive-letter mounts (`E:\`) and folder-mounted volumes (`C:\Mount\Vol\`) so staging works for both.
- **`ToLongPath(const std::wstring& path)`**: Adds the `\\?\` (or `\\?\UNC\`) prefix when `path.size() >= 240` to support paths longer than `MAX_PATH`.
- **`IsSystemExcludedFolder(LPCWSTR name)`**: Excludes top-level `System Volume Information`, `$RECYCLE.BIN`, `Recovery`, and `Config.Msi` from staging.
- **`CollectFilesRecursive(...)`**: Walks the mount root depth-first using `FindFirstFileW(ToLongPath(...))`, recording both files (`outFiles`) and directories (`outDirs`, preserving empty directories), skipping `.` / `..`, top-level system folders, and directory reparse points. Empty-directory errors (`ERROR_FILE_NOT_FOUND` / `ERROR_NO_MORE_FILES`) return `true`; **any real error (e.g., `ERROR_ACCESS_DENIED`) aborts cleanly** and reports `outError` so files are never silently skipped.
- **`EnsureParentDirectories(const std::wstring& filePath)`**: Calls `SHCreateDirectoryExW` for the destination parent directory.
- **`RemoveDirectoryTree(const std::wstring& dirPath)`**: Recursively clears file attributes (`FILE_ATTRIBUTE_NORMAL`), deletes files, and removes directories for staging cleanup.
- **`CopyFileWithProgress(...)`**: Copies a single file via `ToLongPath` in **1 MB** chunks, polling `dlg.Cancelled()` on every chunk and updating `bytesDone`. Captures source attributes & timestamps (`GetFileAttributesW` / `GetFileTime`) and restores them on success (`SetFileTime` / `SetFileAttributesW`). Returns `ERROR_WRITE_FAULT` on short writes (`writtenBytes != readBytes`), and clears attributes before deleting partial destination files on failure or cancellation.
- **`CreateStagingDir(LPCWSTR targetRoot, ULONGLONG requiredBytes, std::wstring& outStagingDir, std::string& outErr)`**: Uses `GetTempPathW`, rejects staging on the same drive letter as `targetRoot`, checks `requiredBytes > MAXULONGLONG - marginBytes` overflow, checks free space via `GetDiskFreeSpaceExW` with a 16 MB margin, and creates `SentryOne_Stage_<pid>_<tick>`.
- **`NarrowUtf8(const std::wstring& ws)`**: Converts wide strings (backup path) to UTF-8 for status messages.
- **`RunMigrationWithProgress(HWND hwndParent, const SENTRYONE_VOLUME_INFO& vol, bool isProtect, const char* passphraseUtf8, size_t passphraseLen)`**:
  1. Blocks protecting the Windows system drive (`SentryClient::IsSystemDrive`).
  2. Opens `IProgressDialog` and scans files + directories via `NormalizeMountRoot` (progress denominator = `totalBytes * 2` for stage-out + restore-in).
  3. **Phase 1 (Backup / Stage)**: If files exist, creates a staging folder and copies every file off the volume. Cancel or failure deletes staging and leaves the volume untouched.
  4. **State Transition**: Calls `LockAndDismountVolume` (aborting cleanly and removing staging if the lock/dismount fails), holds the exclusive handle across `ProtectVolume` or `UnprotectVolume`, dismounts again, unlocks/closes the handle, and notifies Explorer.
  5. **Phase 2 (Restore)**: Checks `GetFileAttributesW(mountRoot)`. If inaccessible (typically because the 4KB header shift caused Windows to see the volume as RAW) and files were staged, returns `Success = true` with **`BackupPreserved = true`** and step-by-step format/restore instructions showing the staging folder path (if no files existed, returns a clean message prompting format). Otherwise recreates `dirs` (preserving empty folders) and copies all files back; if interrupted or cancelled mid-restore, preserves the backup folder and reports its path. On full success, deletes the staging folder and notifies Explorer.
- **`ProtectVolumeWithProgress` / `UnprotectVolumeWithProgress`**: Public entry points calling `RunMigrationWithProgress`.

---

## In-Depth Function Reference — Manager & Prompt UI (`SentryGui.cpp`)

### Utility & Driver Interaction

- **`AddLog(const std::string& msg)`**: Appends diagnostic lines to `g_App.DebugLogs` (capped at 200 entries).
- **`WideToUtf8(const std::wstring& ws)`**: UTF-16 to UTF-8 conversion helper.
- **`FormatBytes(ULONGLONG bytes)`**: Formats byte counts with `B`–`TB` units (1 decimal place).
- **`ScrubPasswords()`**: Calls `SecureZeroMemory` on both `g_App.Password` and `g_App.ConfirmPassword`.
- **`PublishVolumeStatesToRegistry(const std::vector<SENTRYONE_VOLUME_INFO>& vols)`**: Opens `HKLM\SOFTWARE\SentryOne\VolumeStates` with `KEY_WRITE`, updates each active drive letter's `REG_DWORD` value in place, and deletes only drive letters that are no longer mounted (eliminating the previous all-clear overlay flicker).
- **`RefreshTargetMetadata()`**: Fetches target volume label, filesystem name, and size bytes.
- **`RefreshVolumes()`**: Calls `QueryVolumes`, updates `g_App.DriverConnected` / `g_App.Volumes`, calls `PublishVolumeStatesToRegistry`, and matches `g_App.TargetArg` directly against the fetched `g_App.Volumes` vector (no redundant second `QueryVolumes` call).
- **`RegisterShellExtension(bool install)`**: Locates `SentryShell.dll` next to `SentryGui.exe`, invokes elevated `regsvr32.exe` (`/s` or `/u /s`), waits up to 10 seconds, and updates status/logs based on exit code.
- **`ExecuteLockVolume(const SENTRYONE_VOLUME_INFO& vol)`**: Blocks locking the Windows system drive (`SentryClient::IsSystemDrive`), calls `LockAndDismountVolume` (aborting on failure), holds the locked handle across `SentryClient::LockVolume`, unlocks/closes it, refreshes volumes (updating registry), and notifies Explorer.

### Async Migration

- **`StartProtectMigration(const SENTRYONE_VOLUME_INFO& vol, std::string passphrase)`**: Joins any prior thread, marks `MigrationRunning = true`, and spawns `std::thread` running `SentryProgress::ProtectVolumeWithProgress`. Scrubs `pw` after completion and stores `MigrationResult` under `MigrationMutex`.
- **`StartUnprotectMigration(const SENTRYONE_VOLUME_INFO& vol)`**: Same pattern for `UnprotectVolumeWithProgress`.
- **`PollMigrationCompletion()`**: Called each frame from `RenderSentryWindow`. When `MigrationDone` flips true, joins the worker thread, copies `MigrationResult`, updates status colors/logs, calls `RefreshVolumes()`, notifies Explorer, and switches `g_App.Mode` back to `AppMode::Manager` when `res.Success && !res.BackupPreserved`.

### UI Rendering

- **`PushAccentButtonColors` / `PushDangerButtonColors` / `PushSecondaryButtonColors` / `PushInputStyle` / `PopInputStyle`**: Reusable ImGui styling helpers for primary, destructive, secondary buttons and password inputs.
- **`VolumeDisplayName(const SENTRYONE_VOLUME_INFO& vol)`**: Returns `X:\` if mounted, else `DeviceName`.
- **`RenderVolumeSubtitle()`**: Displays label (if any), NT device path, and formatted size.
- **`RenderStatusLine()`**: Displays colored error/success/progress message or default hint.
- **`SwitchToVolumeMode(AppMode mode, const SENTRYONE_VOLUME_INFO& vol)`**: Scrubs password buffers, switches card mode, resets confirmation & status, and refreshes target metadata.
- **`RenderManagerCard(float cardWidth, float cardHeight)`**: Lists all attached volumes with color-coded state labels, context-appropriate buttons (**Protect**, **Unlock**, **Lock**, **Unprotect** — disabling **Protect**/**Lock** on the Windows system drive and labeling unprotected system drives `"System"`), **Refresh**, **Install Explorer Extension**, and **Uninstall Extension**.
- **`RenderActionCard(float cardWidth, float cardHeight)`**: Renders single-volume workflows (`Unlock` with show/hide & Enter-to-submit + optional Explorer open, `Protect` with confirm-password check & >= 4 chars, `Unprotect` with explicit confirmation checkbox, `Lock`).
- **`RenderSentryWindow()`**: Polls migration completion, renders active card centered on window background, plus toggleable **Debug Log** pane (with **Clear Log** and color-coded `[AUTH]` / `[WARN]` / `[ERR]` lines).

### Entry Point, CLI & Win32/DirectX 11 Boilerplate

- **`ParseCommandLine(PWSTR cmdLine, int& outExitCode)`**: Parses `GetCommandLineW()` via `CommandLineToArgvW` and handles `--install-shell`, `--uninstall-shell`, `--unlock`, `--open-after`, `--protect`, `--unprotect`, `--lock`, and `--open`. Returns `false` when handled headlessly so `wWinMain` exits without creating a window.
- **`wWinMain`**: Enables DPI awareness, runs `ParseCommandLine`, fetches initial volumes, creates a fixed-size Win32 window with dark DWM title bar colors (`DWMWA_CAPTION_COLOR` / `DWMWA_TEXT_COLOR`), initializes D3D11 + ImGui (`seguisb.ttf` 17px), runs the message/render loop until `WM_QUIT` or `ShouldQuit`, joins any running migration thread, scrubs passwords, and cleans up D3D11/ImGui/window.
- **`CreateDeviceD3D` / `CleanupDeviceD3D` / `CreateRenderTarget` / `CleanupRenderTarget`**: Standard DirectX 11 swap-chain and render-target lifecycle helpers.
- **`WndProc`**: Forwards input to `ImGui_ImplWin32_WndProcHandler`, records pending swap-chain resize dimensions on `WM_SIZE`, suppresses Alt menu beep (`SC_KEYMENU`), intercepts `WM_CLOSE` while `MigrationRunning` is true with a warning `MessageBoxW` instead of hanging on `join()`, and posts quit on `WM_DESTROY`.

---

## Build, Registration & Usage

1. Build `SentryGui` and `SentryShell` in `x64` (`Debug` or `Release`) from `SentryOne/SentryOne.slnx`. Both output into `SentryOne/x64/<Config>/` so `SentryGui.exe` and `SentryShell.dll` sit side by side (required by both `RegisterShellExtension` and `LaunchSentryGui`). `SentryGui.vcxproj` embeds `<UACExecutionLevel>RequireAdministrator</UACExecutionLevel>` so direct launches elevate cleanly.
2. Register the shell extension via **Install Explorer Extension** in `SentryGui.exe`, or from an elevated prompt:
   ```cmd
   regsvr32 SentryShell.dll
   ```
   To uninstall (and restore the previous `Drive\shell` default verb):
   ```cmd
   regsvr32 /u SentryShell.dll
   ```
3. Run `SentryGui.exe` elevated once after boot/driver load so `HKLM\SOFTWARE\SentryOne\VolumeStates` mirrors current volume states for unelevated Explorer. Restart `explorer.exe` if padlock overlays do not appear immediately.

---

## Known Limitations & Design Notes

The earlier code-review bugs (trailing-backslash `CommandLineToArgvW` escaping, `HIWORD` on x64, `CMINVOKECOMMANDINFOEX` Unicode check, `SetSelection` self-assignment, mandatory `FSCTL_LOCK_VOLUME` + `FSCTL_DISMOUNT_VOLUME`, system-drive protection, `FindFirstFileW` error handling, folder-mount staging, `QueryVolumes`/`GET_SESSION_NONCE` bounds checks, `VirtualLock` error tracking, `Registration.cpp` return values / `ProgrammaticAccessOnly` / backup cleanup, `idCmdLast` check, single-handle registry read, `GetModuleFileNameW` truncation, stray `WIN32` x64 define, `RequireAdministrator` manifest, post-migration mode reset, `WM_CLOSE` guard, flicker-free registry publish, redundant `QueryVolumes` removal, `\\?\` long paths, attributes/timestamps/empty-directory preservation, staging overflow check, and `WriteFile` short-write error) have been fixed on `master` (`fix/critical-bugs` and `fix/gui-and-shell`).

Remaining design limitations / future work:

1. **New Explorer window on drive open**: `OpenDriveNormally` launches `explorer.exe "X:\"` rather than navigating inside the current Explorer window.
2. **Broken drive open if `SentryShell.dll` is moved/deleted**: Because `Drive\shell` delegates default Open to `CLSID_SentryOpenCommand`, unregister (`regsvr32 /u SentryShell.dll`) before relocating or deleting the DLL.
3. **Windows 15-overlay cap**: Other sync tools (OneDrive, Dropbox, TortoiseGit) may still compete for Explorer's 15 global icon overlay slots despite the leading-space key priority.
4. **4KB offset shift UX**: Protecting or unprotecting a populated drive still shifts raw volume offsets by 4096 bytes and may require formatting in Windows before restoring from the preserved staging folder.
5. **Not yet compile/runtime verified in this environment**: Build `SentryGui` and `SentryShell` in Visual Studio (`x64`) and verify shell registration, overlays, context menus, double-click unlock, and migration end-to-end.
