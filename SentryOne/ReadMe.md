<!-- Icon Placeholder: replace src with your icon/logo path (e.g. SentryGui/sn.ico or a PNG) -->
<p align="center">
  <img src="path/to/sentryone-icon.png" alt="SentryOne Icon" width="96" height="96" />
</p>

<h1 align="center">SentryOne</h1>

<p align="center">
  A small learning project exploring Windows kernel-mode volume encryption (WDM), CNG cryptography, and Explorer COM shell extensions.
</p>

---

## What Is SentryOne?

SentryOne is a hobby project built to understand how transparent, volume-level disk encryption actually works under the hood on Windows. It pairs a WDM Volume class upper filter driver (`SentryDrv.sys`) using **AES-256-XTS** with a lightweight user-mode UI (`SentryGui.exe`) and a Windows Explorer COM extension (`SentryShell.dll`) — without a custom background service.

### How It Compares to BitLocker & Similar Tools

To be completely honest, **I am not trying to reinvent the wheel here.** Mature tools like **BitLocker**, **VeraCrypt**, and similar disk encryption software are far more secure, thoroughly audited, battle-tested, and feature-complete (TPM integration, pre-boot OS encryption, crash resilience, hardware signing, enterprise recovery, and more). SentryOne is simply a stripped-down, readable experiment to learn how those pieces interact inside Windows — **never a replacement for them.**

---

## Driver Stack & User-Mode Relationship

`SentryDrv.sys` sits directly between the Windows filesystem drivers and the volume manager (`volmgr.sys`), intercepting reads and writes transparently while `SentryGui.exe` and `SentryShell.dll` handle user interaction in user mode:

```mermaid
flowchart TB
    subgraph UM ["User Mode"]
        EXP["explorer.exe"] --> SHELL["SentryShell.dll\n(COM Overlays, Menu, Double-Click)"]
        SHELL -- "elevated runas" --> GUI["SentryGui.exe\n(ImGui + DX11 UI)"]
    end

    subgraph KM ["Kernel Mode (Storage Stack)"]
        FS["Filesystem Driver\n(NTFS / FAT32 / exFAT)"]
        DRV["SentryDrv.sys\n(Volume Class Upper Filter)"]
        CDO["Control Device\n(\\Device\\SentryOneControl)"]
        VOL["Lower Volume Driver\n(volmgr.sys)"]
        DISK["Physical Disk / Storage Stack"]
    end

    GUI -- "IOCTLs (Admin / SYSTEM)" --> CDO
    CDO --> DRV
    FS -- "IRP_MJ_READ / WRITE / PnP" --> DRV
    DRV -- "Encrypted I/O & clamped size" --> VOL
    VOL --> DISK
```

---

## Disclaimer

> **This project cannot be used for real data or production environments. It is strictly for learning purposes.**
>
> Modern 64-bit Windows enforces kernel-mode driver signature verification, so `SentryDrv.sys` will not load normally without a valid commercial/Microsoft-signed certificate (it requires test-signing mode inside a disposable VM). In addition, it has not been audited for security or power-loss recovery — do **not** run it on drives containing data you care about.

---

## Build Instructions

### Toolchain & Versions

| Component | Version / Configuration |
| --- | --- |
| **Visual Studio** | Project format `VCProjectVersion 18.0` (MSVC toolset `v145`, C++20) |
| **Windows SDK** | `10.0.26100.0` / `10.0.28000.0` (`WindowsTargetPlatformVersion = 10.0`) |
| **Windows Driver Kit (WDK)** | `10.0.28000.0` (`WindowsKernelModeDriver10.0`, `DriverType = WDM`, `TargetVersion = Windows10`) |
| **Platforms** | `x64` (`Debug` / `Release`); `SentryDrv` also defines `ARM64` |

### Building

1. Open [`SentryOne.slnx`](SentryOne.slnx) in Visual Studio with the matching Windows SDK and WDK installed.
2. Select `x64` (`Debug` or `Release`) and build the solution:
   - `SentryDrv/SentryDrv.vcxproj` → `SentryDrv.sys` (links `wdmsec.lib`, `cng.lib`)
   - `SentryGui/SentryGui.vcxproj` → `SentryGui.exe` (`RequireAdministrator`)
   - `SentryGui/SentryShell/SentryShell.vcxproj` → `SentryShell.dll`
3. *(Optional, disposable test VM with test-signing enabled only)* Install the driver and register the shell extension from an elevated prompt, then reboot:
   ```cmd
   rundll32.exe setupapi.dll,InstallHinfSection DefaultInstall.NTamd64 132 SentryDrv.inf
   regsvr32.exe SentryShell.dll
   ```

*(See [`SentryDrv/ReadMe.md`](SentryDrv/ReadMe.md) and [`SentryGui/SentryShell/ReadMe.md`](SentryGui/SentryShell/ReadMe.md) for uninstall/unregister commands.)*

---

## UI Screenshots

---

## Detailed Guides & Modules

If you are also exploring Windows kernel drivers or COM shell extensions, this repository includes detailed step-by-step guides inside the two core modules:

- **[`SentryDrv/ReadMe.md`](SentryDrv/ReadMe.md)** — Covers the WDM Volume upper filter driver (`SentryDrv.sys`): dual Control/Filter device roles, PnP lifecycle & `IO_REMOVE_LOCK`, kernel-mode CNG (`AES-256-XTS` + `PBKDF2-HMAC-SHA256`), dual 4 KB tail headers with v4 VMK key slots (passphrase + recovery key + instant passphrase reset), shadow MDLs, sparse in-place transformation, and session nonce masking.
- **[`SentryGui/SentryShell/ReadMe.md`](SentryGui/SentryShell/ReadMe.md)** — Includes a concise COM & Shell Extension recap alongside the full `SentryShell.dll` walkthrough: `IClassFactory` & exports, Registry registration (overlay priority, `DelegateExecute`, BitLocker verb quirk), unelevated state caching with `ACCESS_DENIED` fallback, locked/unlocked icon overlays, right-click context menus, and out-of-process `SentryGui.exe` launching.
- **`SentryGui/`** *(user-mode app)* — Out-of-process ImGui + DirectX 11 interface (`SentryGui.cpp`), shared IOCTL client (`DriverClient`), and in-place volume transformation progress helper (`VolumeProgress`).
- **[`shared.h`](shared.h)** — Shared IOCTL codes, structs, and constants used across kernel and user mode.

---

## Contact

Questions, feedback, or suggestions are always welcome — feel free to reach out:

- **GitHub:** [JxD8y/SentryOne](https://github.com/JxD8y/SentryOne)
- **Email:** jxvzd@proton.me
