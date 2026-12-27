# SentryShell — Engineering Guide

`SentryShell.dll` is an in-process Windows **COM Shell Extension DLL** loaded directly by `explorer.exe` to add **lock/unlock icon overlays**, **right-click context menu actions**, and **double-click unlock interception** to mounted drives — while keeping all UI and elevated driver operations out-of-process inside `SentryGui.exe`.

---

## Table of Contents

1. [COM & Shell Extension Essentials](#com--shell-extension-essentials)
2. [Architecture & Module Map](#architecture--module-map)
3. [DLL Entry, Exports & Class Factory](#1-dll-entry-exports--class-factory)
4. [Registry Registration & Explorer Integration](#2-registry-registration--explorer-integration)
5. [Unelevated State Cache & Fallback Detection](#3-unelevated-state-cache--fallback-detection)
6. [Drive Icon Overlays](#4-drive-icon-overlays)
7. [Right-Click Context Menu](#5-right-click-context-menu)
8. [Double-Click Open Intercept (`DelegateExecute`)](#6-double-click-open-intercept-delegateexecute)
9. [Out-of-Process Launching & Build/Registration](#7-out-of-process-launching--buildregistration)
10. [Known Limitations & Design Trade-offs](#known-limitations--design-trade-offs)

---

## COM & Shell Extension Essentials

Windows Explorer is extended through **Component Object Model (COM)** plugins — plain DLLs that Explorer loads directly into its own process (`explorer.exe`) and talks to through binary interface contracts rather than exported C++ classes.

1. **GUIDs identify classes and interfaces:** A **CLSID** uniquely identifies a concrete class you provide (e.g. `CLSID_SentryLockedOverlay` = `{A7E3C1D0-4F2B-4A8E-9C1D-100000000001}`), while an **IID** identifies an interface contract (e.g. `IID_IContextMenu`).
2. **Every COM object starts with `IUnknown`:** It defines three methods that every class in `SentryShell` implements:
   - `QueryInterface(riid, ppv)` — asks the object *"do you support interface `riid`?"*. If yes, it writes the matching interface pointer, calls `AddRef()`, and returns `S_OK`; otherwise it sets `*ppv = nullptr` and returns `E_NOINTERFACE`.
   - `AddRef()` — atomically increments the object's reference count (`InterlockedIncrement`).
   - `Release()` — atomically decrements the reference count (`InterlockedDecrement`) and runs `delete this` when it hits `0`.
3. **Every `AddRef` must be balanced by a `Release`:** Because `explorer.exe` and your DLL share pointers across calls, COM uses reference counting instead of manual `delete`. Every class here also calls `DllAddRef()` in its constructor and `DllRelease()` in its destructor so Explorer knows when it is safe to unload `SentryShell.dll`.
4. **Factories construct objects:** Explorer never calls `new` on your C++ types. Instead, it calls your DLL's exported `DllGetClassObject(clsid, IID_IClassFactory, &factory)`, then calls `factory->CreateInstance(nullptr, desiredIid, &obj)`.
5. **The Registry tells Explorer what exists:** Each CLSID is registered under `HKEY_CLASSES_ROOT\CLSID\{GUID}\InprocServer32` pointing to the full path of `SentryShell.dll`, with `ThreadingModel = "Apartment"` (meaning COM guarantees calls arrive on a single-threaded apartment, avoiding arbitrary cross-thread UI races on a single object instance).
6. **`HRESULT` encodes outcomes:** `S_OK` (`0`) means success (or *"yes"* for `IsMemberOf`), `S_FALSE` (`1`) means *"no / not a member"* (still a non-error `SUCCEEDED` code!), and negative values like `E_NOINTERFACE`, `E_INVALIDARG`, `E_FAIL`, or `E_OUTOFMEMORY` indicate errors.
7. **In-process means high stakes:** Because `SentryShell.dll` runs inside `explorer.exe` (and usually **unelevated** as the normal user), it must never crash, never block Explorer with slow I/O, never assume Admin access to the kernel driver, and never pull heavy UI/Direct3D stacks (`ImGui`, `D3D11`) into `explorer.exe`.

---

## Architecture & Module Map

```mermaid
flowchart LR
    EXP["explorer.exe\n(Unelevated Shell)"]
    REG["Windows Registry\n(CLSID, Overlays, Drive\\shell,\nHKLM\\SOFTWARE\\SentryOne\\VolumeStates)"]
    DLL["SentryShell.dll\n(4 COM Classes)"]
    DRV["SentryDrv Control Device\n(Admin Only)"]
    GUI["SentryGui.exe\n(Out-of-Process, Elevated)"]

    REG -. "Discovery & cached state" .-> EXP
    EXP -- "DllGetClassObject\nOverlay / Menu / Execute" --> DLL
    DLL -- "State lookup\n(registry / ACCESS_DENIED fallback)" --> REG
    DLL -. "First probe only\n(returns ACCESS_DENIED if unelevated)" .-> DRV
    DLL -- "ShellExecuteExW (runas)\n--protect / --unlock / --lock / --unprotect" --> GUI
```

| File | Responsibility |
| --- | --- |
| [SentryShell.h](SentryShell.h) | CLSID declarations, resource icon IDs, `DllAddRef`/`DllRelease`, shared helper and factory prototypes |
| [SentryShell.def](SentryShell.def) | Exports the 4 standard COM DLL entry points (`DllCanUnloadNow`, `DllGetClassObject`, `DllRegisterServer`, `DllUnregisterServer`) |
| [dllmain.cpp](dllmain.cpp) | CLSID definitions, `DllMain`, `CClassFactory` (`IClassFactory`), `DllGetClassObject`, and `DllCanUnloadNow` |
| [Registration.cpp](Registration.cpp) | `DllRegisterServer` / `DllUnregisterServer` writing and restoring CLSIDs, Approved list, overlays, context menu, and `DelegateExecute` verb |
| [StateCache.cpp](StateCache.cpp) | Thread-safe TTL cache, Admin vs. unelevated fallback (`ACCESS_DENIED` latch + registry cache + `GetFileAttributesW` probe), `LaunchSentryGui`, `OpenDriveNormally` |
| [OverlayHandlers.cpp](OverlayHandlers.cpp) | `CSentryOverlayHandler` (`IShellIconOverlayIdentifier`) for locked and unlocked drive badges |
| [ContextMenu.cpp](ContextMenu.cpp) | `CSentryContextMenu` (`IShellExtInit` + `IContextMenu`) for right-click drive actions with premultiplied alpha icon bitmap |
| [ExecuteCommand.cpp](ExecuteCommand.cpp) | `CSentryExecuteCommand` (`IExecuteCommand` + `IObjectWithSelection` + `IInitializeCommand` + `IObjectWithSite`) for double-click open interception |
| [SentryShell.rc](SentryShell.rc) | Embeds `res\locked.ico` (101), `res\unlocked.ico` (102), `..\sn.ico` (103), and DLL version metadata |
| [SentryShell.vcxproj](SentryShell.vcxproj) | C++20 `DynamicLibrary` (`Debug\|x64`, `Release\|x64`), compiling `..\DriverClient.cpp` and linking `shell32`, `ole32`, `advapi32`, `shlwapi`, `uuid` |

### Registered COM Classes

| CLSID | Friendly Name | Implements | Explorer Hook |
| --- | --- | --- | --- |
| `{A7E3C1D0-4F2B-4A8E-9C1D-100000000001}` | SentryOne Locked Volume Overlay | `IShellIconOverlayIdentifier` | `ShellIconOverlayIdentifiers\   SentryOneLocked` |
| `{A7E3C1D0-4F2B-4A8E-9C1D-100000000002}` | SentryOne Unlocked Volume Overlay | `IShellIconOverlayIdentifier` | `ShellIconOverlayIdentifiers\   SentryOneUnlocked` |
| `{A7E3C1D0-4F2B-4A8E-9C1D-100000000003}` | SentryOne Drive Context Menu | `IShellExtInit`, `IContextMenu` | `Drive\shellex\ContextMenuHandlers\SentryOne` |
| `{A7E3C1D0-4F2B-4A8E-9C1D-100000000004}` | SentryOne Drive Open Handler | `IExecuteCommand`, `IObjectWithSelection`, `IInitializeCommand`, `IObjectWithSite` | `Drive\shell\SentryOneOpen\command\DelegateExecute` |

---

## 1. DLL Entry, Exports & Class Factory

Explorer needs a standard COM entry point to create any of the four shell handlers on demand and know when the DLL has zero live objects left so it can unload safely.

1. [SentryShell.def](SentryShell.def) exports the four required COM functions as `PRIVATE` symbols: `DllCanUnloadNow`, `DllGetClassObject`, `DllRegisterServer`, and `DllUnregisterServer`.
2. [`DllMain`](dllmain.cpp#L98-L107) saves the DLL module handle in `g_hModule` on `DLL_PROCESS_ATTACH` and calls `DisableThreadLibraryCalls(hModule)` to skip unnecessary per-thread notifications inside `explorer.exe`.
3. When Explorer wants a handler, it calls [`DllGetClassObject`](dllmain.cpp#L114-L137) with a `REFCLSID` and `REFIID`.
4. `DllGetClassObject` maps the CLSID to a `HandlerKind` enum (`LockedOverlay`, `UnlockedOverlay`, `ContextMenu`, `OpenCommand`) or returns `CLASS_E_CLASSNOTAVAILABLE`.
5. It allocates a [`CClassFactory`](dllmain.cpp#L31-L96) with `new (std::nothrow)` (which starts at `m_RefCount = 1` and calls `DllAddRef()`), queries the requested interface (typically `IID_IClassFactory`), releases its own creation reference, and returns the `HRESULT`.
6. Explorer calls [`CClassFactory::CreateInstance`](dllmain.cpp#L72-L84), which rejects COM aggregation (`pUnkOuter != nullptr` → `CLASS_E_NOAGGREGATION`) and delegates to `CreateOverlayHandler`, `CreateContextMenuHandler`, or `CreateExecuteCommandHandler`.
7. [`CClassFactory::LockServer`](dllmain.cpp#L86-L91) calls `DllAddRef()` / `DllRelease()` so a host can pin the DLL in memory even without live instances.
8. [`DllCanUnloadNow`](dllmain.cpp#L109-L112) returns `S_OK` only when `g_DllRefCount == 0`, otherwise `S_FALSE`.

---

## 2. Registry Registration & Explorer Integration

To make Windows Explorer discover all four COM classes, prioritize our icon overlays, attach our right-click menu to drives, and cleanly intercept drive double-clicks (and undo all of it without breaking Windows' previous default drive verb), [`Registration.cpp`](Registration.cpp) handles both installation and clean rollback.

1. [`DllRegisterServer`](Registration.cpp#L76-L150) retrieves the full DLL path with `GetModuleFileNameW(g_hModule, ...)`.
2. It calls [`RegisterClsid`](Registration.cpp#L31-L55) for all four CLSIDs, writing:
   - `HKCR\CLSID\{GUID}` = friendly name
   - `HKCR\CLSID\{GUID}\InprocServer32` = full path to `SentryShell.dll`
   - `HKCR\CLSID\{GUID}\InprocServer32\ThreadingModel` = `"Apartment"`
   - `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Shell Extensions\Approved\{GUID}` = friendly name
3. **Icon overlays:** It registers `   SentryOneLocked` and `   SentryOneUnlocked` under `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\ShellIconOverlayIdentifiers\`. The **three leading spaces** are intentional — Windows only loads the first 15 overlay handlers sorted alphabetically, so leading spaces push SentryOne ahead of lower-priority handlers.
4. **Context menu:** It writes `CLSID_SentryContextMenu` under `HKCR\Drive\shellex\ContextMenuHandlers\SentryOne`.
5. **Double-click open intercept:** Before overwriting `HKCR\Drive\shell`'s default value with `"SentryOneOpen"`, it reads the existing verb via [`ReadRegString`](Registration.cpp#L17-L29) and backs it up to `HKLM\SOFTWARE\SentryOne\PreviousDriveDefaultVerb` (unless it is already `"SentryOneOpen"`).
6. It deletes any leftover `ProgrammaticAccessOnly` value on `HKCR\Drive\shell\SentryOneOpen` — Explorer skips `ProgrammaticAccessOnly` verbs on interactive double-click and would fall through to BitLocker (`Drive\shell\encrypt-bde`).
7. It sets `SentryOneOpen` (`Position = "Top"`, `MultiSelectModel = "Single"`), creates its `command` subkey with an empty default value and `DelegateExecute = CLSID_SentryOpenCommand`, and switches `HKCR\Drive\shell` default value to `"SentryOneOpen"`.
8. It ensures `HKLM\SOFTWARE\SentryOne\VolumeStates` exists (populated by elevated `SentryGui.exe` so unelevated Explorer can read volume states).
9. It calls `SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr)` so Explorer refreshes its shell associations.
10. [`DllUnregisterServer`](Registration.cpp#L152-L192) deletes the overlay, context menu, and `SentryOneOpen` keys, restores `PreviousDriveDefaultVerb` (or deletes the default value if none was saved), removes `PreviousDriveDefaultVerb`, unregisters all four CLSIDs and Approved entries via [`UnregisterClsid`](Registration.cpp#L57-L74), and fires `SHChangeNotify`.

---

## 3. Unelevated State Cache & Fallback Detection

Explorer normally runs **unelevated**, while `SentryDrv`'s control device requires Administrator privileges — so calling the driver directly on every icon paint or click would both fail and waste syscalls. [`StateCache.cpp`](StateCache.cpp) solves this with a fast reader/writer-locked cache, an `ACCESS_DENIED` latch, a registry mirror, and a live attribute probe for locked volumes.

1. State is stored in `g_DriveStates[26]` (indexed `0..25` for `A..Z`) guarded by an `SRWLOCK` (`g_CacheLock`) so many concurrent read lookups never block each other.
2. [`RefreshCacheIfNeeded`](StateCache.cpp#L58-L110) checks a TTL under a shared lock (`1000 ms` when the driver is live, `2500 ms` otherwise). If stale or `forceRefresh == true`, it upgrades to an exclusive lock, resets `g_DriveStates` to `Unprotected`, and attempts `SentryClient::QueryVolumes(resp, &err)` only if `g_DriverAccessDenied` is still `false`.
3. If the driver returns `ERROR_ACCESS_DENIED`, it **latches `g_DriverAccessDenied = true`** so unelevated Explorer stops issuing doomed `CreateFileW` calls forever; on any failure, it falls back to [`LoadRegistryDriveStates`](StateCache.cpp#L36-L56), which reads `REG_DWORD` values `A`..`Z` from `HKLM\SOFTWARE\SentryOne\VolumeStates`.
4. [`IsDriveRootPath`](StateCache.cpp#L112-L122) accepts only 2- or 3-character paths normalized by `SentryClient::NormalizeDriveRoot` (e.g. `D:` or `D:\`), letting callers reject files/folders immediately.
5. [`GetCachedDriveState`](StateCache.cpp#L137-L158) (used by icon overlays) checks `IsDriveRootPath` and `SentryClient::IsMountedBlockDrive`, refreshes the cache if expired, and returns `g_DriveStates[idx]`.
6. [`ResolveDriveStateForAction`](StateCache.cpp#L160-L193) (used when building the right-click menu) forces a refresh. If `!driverLive`, the cached state isn't already `ProtectedLocked`, and the drive isn't the system drive, it runs [`ProbeVolumeAccessDenied`](StateCache.cpp#L124-L135) — calling `GetFileAttributesW(root)` and treating `INVALID_FILE_ATTRIBUTES` + `ERROR_ACCESS_DENIED` as `ProtectedLocked`. That catches locked volumes right after reboot even before `SentryGui.exe` has updated the registry cache.
7. [`ResolveDriveStateFast`](StateCache.cpp#L195-L243) (used on double-click) avoids full cache rebuilds: once `g_DriverAccessDenied` is latched, it performs a single registry read via [`ReadSingleRegistryDriveState`](StateCache.cpp#L11-L34) with zero driver syscalls, then falls back to `ProbeVolumeAccessDenied` if needed.

---

## 4. Drive Icon Overlays

To badge protected drives in Explorer with either a locked or unlocked icon without slowing down folder browsing across millions of regular files, [`OverlayHandlers.cpp`](OverlayHandlers.cpp) implements `IShellIconOverlayIdentifier` using a single class (`CSentryOverlayHandler`) parameterized by `m_ForLocked`.

1. Explorer registers and instantiates two instances: `forLocked = true` (`CLSID_SentryLockedOverlay`) and `forLocked = false` (`CLSID_SentryUnlockedOverlay`), created via [`CreateOverlayHandler`](OverlayHandlers.cpp#L92-L103).
2. At startup, Explorer calls [`GetOverlayInfo`](OverlayHandlers.cpp#L65-L78), which returns the full path to `SentryShell.dll`, sets `*pdwFlags = ISIOI_ICONFILE | ISIOI_ICONINDEX`, and sets `*pIndex` to a **negative** resource ID (`-IDI_SENTRY_LOCKED` or `-IDI_SENTRY_UNLOCKED`). A negative index tells Explorer to look up the icon by resource ID rather than positional icon index.
3. Explorer calls [`GetPriority`](OverlayHandlers.cpp#L80-L85), which returns `0` (highest priority in Windows' `0..100` range).
4. Whenever Explorer renders an item, it calls [`IsMemberOf`](OverlayHandlers.cpp#L45-L63). The very first check calls `IsDriveRootPath(pwszPath, root)` so every regular file, folder, and virtual item is rejected immediately with `S_FALSE`.
5. For drive roots, it calls `GetCachedDriveState(root, state)` and returns `S_OK` when `m_ForLocked` matches `SentryOneStateProtectedLocked` or `!m_ForLocked` matches `SentryOneStateProtectedUnlocked`; otherwise it returns `S_FALSE`.

---

## 5. Right-Click Context Menu

To show state-aware SentryOne commands when right-clicking a single non-system drive (and display a crisp transparent app icon alongside them) without loading ImGui/D3D inside Explorer, [`ContextMenu.cpp`](ContextMenu.cpp) implements `IShellExtInit` (to inspect what was clicked) and `IContextMenu` (to populate, describe, and execute menu items).

1. Explorer calls [`Initialize`](ContextMenu.cpp#L70-L136) with an `IDataObject*` representing the selection.
2. It first asks for `CF_HDROP` via `pdtobj->GetData` and checks `DragQueryFileW` for **exactly 1** item.
3. If `CF_HDROP` is unavailable (common in certain Explorer views), it falls back to `SHCreateShellItemArrayFromDataObject`, verifies `GetCount() == 1`, and reads the path using `SIGDN_FILESYSPATH` (or `SIGDN_DESKTOPABSOLUTEPARSING` as fallback), freeing with `CoTaskMemFree`.
4. It succeeds (`S_OK`) only if the single path is a drive root, is not the system drive (`!SentryClient::IsSystemDrive`), and `ResolveDriveStateForAction` succeeds; otherwise it returns `E_FAIL` so Explorer hides the extension.
5. Explorer then calls [`QueryContextMenu`](ContextMenu.cpp#L138-L190). It returns `0` added items if `!m_HasDrive`, if `CMF_DEFAULTONLY` is set (double-click default probing), or if Explorer's command-ID range (`idCmdFirst..idCmdLast`) cannot fit the needed items (`2` for unlocked, `1` otherwise).
6. Between two separators, it inserts state-specific items and records their offsets in `m_CmdMap`:
   - **Locked:** `"Unlock Drive with SentryOne..."` (`CmdUnlock`)
   - **Unlocked:** `"Lock Drive (SentryOne)"` (`CmdLock`) and `"Turn Off SentryOne Protection..."` (`CmdUnprotect`)
   - **Unprotected:** `"Protect Drive with SentryOne..."` (`CmdProtect`)
7. [`EnsureMenuBitmap`](ContextMenu.cpp#L256-L319) lazily renders `IDI_SENTRY_APP` into a 32-bit top-down DIB (`CreateDIBSection` + `DrawIconEx`) and **premultiplies RGB by alpha** because Windows `MIIM_BITMAP` menu items expect premultiplied BGRA pixels. The bitmap is freed in `~CSentryContextMenu`.
8. `QueryContextMenu` returns `MAKE_HRESULT(SEVERITY_SUCCESS, 0, (USHORT)nextOffset)` — telling Explorer how many command ID offsets it reserved.
9. When the user hovers over an item, [`GetCommandString`](ContextMenu.cpp#L234-L254) provides Unicode help text for `GCS_HELPTEXTW`.
10. When the user clicks an item, [`InvokeCommand`](ContextMenu.cpp#L192-L232) validates that `pici->lpVerb` is an integer offset (not a string verb), maps it through `m_CmdMap`, formats `--protect`, `--unlock`, `--lock`, or `--unprotect` with the drive root, and calls `LaunchSentryGui(args, true)`.

---

## 6. Double-Click Open Intercept (`DelegateExecute`)

When a user double-clicks a locked drive in Explorer, it should prompt to unlock via `SentryGui.exe` (and open the drive automatically afterward) instead of showing a raw "Access Denied" error — while unlocked or system drives should open seamlessly inside the *same* Explorer window (or a new one on `Ctrl`+click). [`ExecuteCommand.cpp`](ExecuteCommand.cpp) achieves this using the modern `DelegateExecute` COM pipeline.

1. [`CSentryExecuteCommand`](ExecuteCommand.cpp#L6-L219) implements four interfaces so Explorer can fully wire it up:
   - `IInitializeCommand` — accepts verb initialization (returns `S_OK`).
   - `IObjectWithSite` — stores Explorer's site pointer (`m_Site`) so we can navigate the active browser window in place.
   - `IObjectWithSelection` — stores the clicked `IShellItemArray*` (`m_Selection`).
   - `IExecuteCommand` — stores `m_KeyState` (to detect `MK_CONTROL`) and executes the open action.
2. When [`Execute`](ExecuteCommand.cpp#L123-L176) runs, it iterates through `m_Selection`, reads each item's path via `SIGDN_FILESYSPATH` (falling back to `SIGDN_DESKTOPABSOLUTEPARSING`), and frees the string with `CoTaskMemFree`.
3. Non-drive items are passed straight to `ShellExecuteW(nullptr, L"open", path, ...)`.
4. System drives bypass SentryOne lookup and open directly via `OpenDriveInPlaceOrFallback`.
5. Other drives call [`ResolveDriveStateFast`](StateCache.cpp#L195-L243): if `SentryOneStateProtectedLocked`, it runs `LaunchSentryGui(L"--unlock X:\ --open-after", true)`; otherwise it calls `OpenDriveInPlaceOrFallback`.
6. [`BrowseInCurrentExplorerWindow`](ExecuteCommand.cpp#L179-L209) queries `IServiceProvider` from `m_Site`, calls `QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&pBrowser))`, converts the `IShellItem` to a `PIDLIST_ABSOLUTE` via `SHGetIDListFromObject`, and calls `pBrowser->BrowseObject(pidl, flags)` using `SBSP_NEWBROWSER` when `MK_CONTROL` is held or `SBSP_SAMEBROWSER` otherwise.
7. If no site/browser is available (e.g. launched from outside an Explorer folder view), [`OpenDriveNormally`](StateCache.cpp#L271-L279) falls back to `ShellExecuteW(nullptr, L"open", L"explorer.exe", L"\"X:\"", ...)`.

---

## 7. Out-of-Process Launching & Build/Registration

Keeping UI and kernel control completely outside `explorer.exe` prevents crashes, UAC mismatch errors, and Direct3D/ImGui bloat in the shell, while standard `regsvr32` handles installing and removing the extension.

1. [`LaunchSentryGui`](StateCache.cpp#L245-L269) locates `SentryShell.dll` via `GetModuleFileNameW(g_hModule, ...)`, strips the filename, appends `SentryGui.exe` from the **same directory**, and calls `ShellExecuteExW` with `lpVerb = elevate ? L"runas" : L"open"` and the formatted CLI flags.
2. Build [SentryShell.vcxproj](SentryShell.vcxproj) (`Debug|x64` or `Release|x64`, C++20, Unicode, `DynamicLibrary`); it also compiles `..\DriverClient.cpp` and embeds icons/version info from [SentryShell.rc](SentryShell.rc).
3. Keep `SentryShell.dll` in the same folder as `SentryGui.exe`, then register or unregister from an **elevated** prompt:
   ```cmd
   :: Register shell extension
   regsvr32.exe SentryShell.dll

   :: Unregister and restore previous Drive default verb
   regsvr32.exe /u SentryShell.dll
   ```
4. If overlays or verb changes do not appear immediately in already-open Explorer windows, restart `explorer.exe`.

---

## Known Limitations & Design Trade-offs

These constraints are directly visible in the current `SentryShell` implementation:

- **Windows 15-overlay slot limit:** Explorer enforces a global limit of 15 icon overlay handlers sorted alphabetically; `SentryShell` uses 3 leading spaces (`"   SentryOneLocked"` / `"   SentryOneUnlocked"`) to stay near the front, though another extension with more leading spaces could still bump them out.
- **Registry cache staleness when unelevated:** Because unelevated Explorer latches `g_DriverAccessDenied = true`, unlocked/unprotected state changes rely on `HKLM\SOFTWARE\SentryOne\VolumeStates` being updated by elevated `SentryGui.exe`; locked drives are still caught via the `GetFileAttributesW` `ACCESS_DENIED` fallback.
- **x64 build configurations only:** [SentryShell.vcxproj](SentryShell.vcxproj) defines `Debug|x64` and `Release|x64` (no `ARM64` target yet).
- **Classic `IContextMenu` & `Drive\shell` integration:** Uses classic COM shell extension hooks (no Windows 11 sparse-package `IExplorerCommand` modern menu package).
- **Same-directory `SentryGui.exe` assumption:** [`LaunchSentryGui`](StateCache.cpp#L245-L269) expects `SentryGui.exe` to sit directly next to `SentryShell.dll`.
- **Single-drive context menu:** [`Initialize`](ContextMenu.cpp#L70-L136) intentionally shows context menu items only when exactly one non-system drive root is selected.
- **Resource icon coupling:** [SentryShell.rc](SentryShell.rc) references `..\sn.ico` for `IDI_SENTRY_APP` (103), so building expects that parent icon file to exist.
