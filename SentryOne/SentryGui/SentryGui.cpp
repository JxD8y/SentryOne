#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>
#include <setupapi.h>
#include <dwmapi.h>
#include <tchar.h>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#include "DriverClient.h"
#include "VolumeProgress.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")

#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif

// DirectX 11 globals
static ID3D11Device*           g_pd3dDevice = nullptr;
static ID3D11DeviceContext*    g_pd3dDeviceContext = nullptr;
static IDXGISwapChain*         g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static UINT g_ResizeWidth = 0, g_ResizeHeight = 0;

static UINT g_WinWidth = 680;
static UINT g_WinHeight = 500;
static HWND g_MainHwnd = nullptr;

enum class AppMode
{
    Manager,
    Unlock,
    Protect,
    Lock,
    Unprotect
};

enum class DriverInstallStatus
{
    Unknown,
    Connected,
    InstalledNeedsReboot,
    NotInstalled
};

struct AppState
{
    AppMode Mode = AppMode::Manager;
    DriverInstallStatus DriverStatus = DriverInstallStatus::Unknown;
    bool    LaunchedFromCli = false;
    bool    OpenAfterUnlock = false;
    bool    ShouldQuit = false;
    bool    ShowDebugPane = false;
    bool    ShowPassword = false;
    bool    UnprotectConfirmed = false;
    bool    EncryptAllNonZero = true;
    bool    DriverConnected = false;
    DWORD   LastDriverError = ERROR_SUCCESS;

    std::wstring TargetArg;
    SENTRYONE_VOLUME_INFO TargetVolume = {};
    bool    HasTargetVolume = false;
    std::wstring TargetLabel;
    std::wstring TargetFs;
    ULONGLONG TargetSizeBytes = 0;

    std::vector<SENTRYONE_VOLUME_INFO> Volumes;

    char Password[SENTRYONE_MAX_PASSPHRASE_LEN + 1] = {};
    char ConfirmPassword[SENTRYONE_MAX_PASSPHRASE_LEN + 1] = {};

    std::string StatusMessage;
    bool        StatusIsError = false;
    bool        StatusIsSuccess = false;
    std::vector<std::string> DebugLogs;

    // Async migration state (Protect / Unprotect with native Explorer IProgressDialog)
    std::atomic<bool> MigrationRunning{ false };
    std::atomic<bool> MigrationDone{ false };
    std::thread       MigrationThread;
    std::mutex        MigrationMutex;
    SentryProgress::VolumeMigrationResult MigrationResult;
};

static AppState g_App;

static void AddLog(const std::string& msg)
{
    g_App.DebugLogs.push_back(msg);
    if (g_App.DebugLogs.size() > 200)
        g_App.DebugLogs.erase(g_App.DebugLogs.begin());
}

static std::string WideToUtf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), s.data(), len, nullptr, nullptr);
    return s;
}

static std::string FormatBytes(ULONGLONG bytes)
{
    const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    double val = (double)bytes;
    int idx = 0;
    while (val >= 1024.0 && idx < 4)
    {
        val /= 1024.0;
        idx++;
    }
    char buf[64];
    sprintf_s(buf, "%.1f %s", val, units[idx]);
    return buf;
}

static void ScrubPasswords()
{
    SecureZeroMemory(g_App.Password, sizeof(g_App.Password));
    SecureZeroMemory(g_App.ConfirmPassword, sizeof(g_App.ConfirmPassword));
}

// Publishes volume states to HKLM so unelevated Explorer (SentryShell.dll)
// can render lock/unlocked overlays & context menus without a background service.
static void PublishVolumeStatesToRegistry(const std::vector<SENTRYONE_VOLUME_INFO>& vols)
{
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne\\VolumeStates",
        0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
    {
        return;
    }

    bool present[26] = {};
    for (const auto& v : vols)
    {
        WCHAR colon[3];
        if (SentryClient::NormalizeDriveColon(v.MountPoint, colon))
        {
            int idx = colon[0] - L'A';
            if (idx >= 0 && idx < 26)
            {
                present[idx] = true;
                WCHAR name[2] = { colon[0], L'\0' };
                DWORD stateVal = (DWORD)v.State;
                RegSetValueExW(hKey, name, 0, REG_DWORD, (const BYTE*)&stateVal, sizeof(stateVal));
            }
        }
    }

    // Remove only drive letters that are no longer mounted (avoids overlay flicker)
    for (int i = 0; i < 26; i++)
    {
        if (!present[i])
        {
            WCHAR name[2] = { (WCHAR)(L'A' + i), L'\0' };
            RegDeleteValueW(hKey, name);
        }
    }

    RegCloseKey(hKey);
}

static void RefreshTargetMetadata()
{
    g_App.TargetLabel.clear();
    g_App.TargetFs.clear();
    g_App.TargetSizeBytes = 0;

    if (!g_App.HasTargetVolume) return;
    SentryClient::GetVolumeLabelAndFs(g_App.TargetVolume.MountPoint, g_App.TargetLabel, g_App.TargetFs);
    SentryClient::GetVolumeSizeBytes(g_App.TargetVolume, g_App.TargetSizeBytes, nullptr);
}

static bool IsDriverServiceInstalled()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm)
        return false;

    SC_HANDLE svc = OpenServiceW(scm, L"SentryDrv", SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
    bool exists = (svc != nullptr);
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return exists;
}

static bool IsDriverInVolumeUpperFilters()
{
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{71a27cdd-812a-11d0-bec7-08002be2092f}",
        0,
        KEY_READ,
        &hKey) != ERROR_SUCCESS)
    {
        return false;
    }

    DWORD type = 0;
    DWORD bytes = 0;
    LONG res = RegQueryValueExW(hKey, L"UpperFilters", nullptr, &type, nullptr, &bytes);
    if (res != ERROR_SUCCESS || type != REG_MULTI_SZ || bytes < sizeof(WCHAR))
    {
        RegCloseKey(hKey);
        return false;
    }

    std::vector<WCHAR> buf((bytes / sizeof(WCHAR)) + 2, L'\0');
    res = RegQueryValueExW(hKey, L"UpperFilters", nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &bytes);
    RegCloseKey(hKey);
    if (res != ERROR_SUCCESS)
        return false;

    for (const WCHAR* p = buf.data(); *p != L'\0'; p += wcslen(p) + 1)
    {
        if (_wcsicmp(p, L"SentryDrv") == 0)
            return true;
    }
    return false;
}

static void UpdateDriverInstallStatus()
{
    if (g_App.DriverConnected)
    {
        g_App.DriverStatus = DriverInstallStatus::Connected;
        return;
    }

    if (IsDriverServiceInstalled() && IsDriverInVolumeUpperFilters())
        g_App.DriverStatus = DriverInstallStatus::InstalledNeedsReboot;
    else
        g_App.DriverStatus = DriverInstallStatus::NotInstalled;
}

static bool GetExeDirectory(std::wstring& outDir)
{
    outDir.clear();
    WCHAR exePath[MAX_PATH + 1] = {};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return false;

    WCHAR* slash = wcsrchr(exePath, L'\\');
    if (!slash)
        return false;
    *(slash + 1) = L'\0';
    outDir = exePath;
    return true;
}

static bool FindSentryDrvInfPath(std::wstring& outInfPath)
{
    outInfPath.clear();
    std::wstring baseDir;
    if (!GetExeDirectory(baseDir))
        return false;

    const std::wstring candidates[] = {
        baseDir + L"SentryDrv.inf",
        baseDir + L"SentryDrv\\SentryDrv.inf",
        baseDir + L"..\\..\\SentryDrv\\SentryDrv.inf"
    };

    for (const auto& c : candidates)
    {
        WCHAR fullBuf[MAX_PATH + 1] = {};
        DWORD fullLen = GetFullPathNameW(c.c_str(), MAX_PATH, fullBuf, nullptr);
        if (fullLen > 0 && fullLen < MAX_PATH)
        {
            DWORD attrs = GetFileAttributesW(fullBuf);
            if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            {
                outInfPath = fullBuf;
                return true;
            }
        }
    }
    return false;
}

static bool FindSentryDrvSysPath(const std::wstring& infDir, std::wstring& outSysPath)
{
    outSysPath.clear();
    std::wstring exeDir;
    if (GetExeDirectory(exeDir))
    {
        std::wstring besideExe = exeDir + L"SentryDrv.sys";
        DWORD attrs = GetFileAttributesW(besideExe.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        {
            outSysPath = besideExe;
            return true;
        }
    }

    std::wstring besideInf = infDir + L"\\SentryDrv.sys";
    DWORD attrs = GetFileAttributesW(besideInf.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        outSysPath = besideInf;
        return true;
    }
    return false;
}

static bool ReplaceDriverBinary(const std::wstring& srcSysPath, std::string& outError)
{
    outError.clear();
    WCHAR sysDir[MAX_PATH + 1] = {};
    DWORD len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
    {
        outError = "Failed to query System32 directory: " + SentryClient::FormatWin32Error(GetLastError());
        return false;
    }

    std::wstring driversDir = sysDir;
    if (driversDir.back() != L'\\')
        driversDir += L'\\';
    driversDir += L"drivers\\";

    std::wstring dstSysPath = driversDir + L"SentryDrv.sys";
    if (CopyFileW(srcSysPath.c_str(), dstSysPath.c_str(), FALSE))
        return true;

    DWORD copyErr = GetLastError();
    if (copyErr != ERROR_SHARING_VIOLATION &&
        copyErr != ERROR_ACCESS_DENIED &&
        copyErr != ERROR_USER_MAPPED_FILE)
    {
        outError = "Failed to copy SentryDrv.sys: " + SentryClient::FormatWin32Error(copyErr);
        return false;
    }

    // Driver is currently loaded: rename aside, copy new binary, and delete old on reboot.
    std::wstring oldSysPath = driversDir + L"SentryDrv.sys.old";
    if (MoveFileExW(dstSysPath.c_str(), oldSysPath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        if (CopyFileW(srcSysPath.c_str(), dstSysPath.c_str(), FALSE))
        {
            MoveFileExW(oldSysPath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            return true;
        }
        DWORD retryErr = GetLastError();
        // Roll back so System32\drivers\SentryDrv.sys is never left missing
        MoveFileExW(oldSysPath.c_str(), dstSysPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        outError = "Failed to replace SentryDrv.sys: " + SentryClient::FormatWin32Error(retryErr);
        return false;
    }

    // Final fallback: stage beside target and schedule replacement on next boot
    std::wstring pendingSysPath = driversDir + L"SentryDrv.sys.pending";
    if (!CopyFileW(srcSysPath.c_str(), pendingSysPath.c_str(), FALSE))
    {
        outError = "Failed to stage new SentryDrv.sys: " + SentryClient::FormatWin32Error(GetLastError());
        return false;
    }
    if (!MoveFileExW(pendingSysPath.c_str(), dstSysPath.c_str(), MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING))
    {
        DWORD schedErr = GetLastError();
        DeleteFileW(pendingSysPath.c_str());
        outError = "Failed to schedule SentryDrv.sys replacement on reboot: " + SentryClient::FormatWin32Error(schedErr);
        return false;
    }
    return true;
}

static bool PromptRestartNowOrLater(HWND hwndParent, bool isReinstall)
{
    LPCWSTR text = isReinstall
        ? L"SentryDrv has been reinstalled.\n\nA Windows restart is required to load the new driver.\n\nRestart now? (Yes = Restart Now, No = Restart Later)"
        : L"SentryDrv has been installed.\n\nA Windows restart is required to load the driver.\n\nRestart now? (Yes = Restart Now, No = Restart Later)";

    if (MessageBoxW(hwndParent, text, L"SentryOne - Restart Required", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return false;

    HANDLE hToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
    {
        TOKEN_PRIVILEGES tp = {};
        if (LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid))
        {
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(hToken, FALSE, &tp, 0, nullptr, nullptr);
        }
        CloseHandle(hToken);
    }

    if (!ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_SOFTWARE | SHTDN_REASON_MINOR_INSTALLATION))
    {
        g_App.StatusMessage = "Could not restart automatically: " + SentryClient::FormatWin32Error(GetLastError()) +
                              " Please restart Windows manually.";
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    g_App.ShouldQuit = true;
    return true;
}

static bool InstallDriverViaInf(HWND hwndParent, bool forceReinstall = false)
{
    std::wstring infPath;
    if (!FindSentryDrvInfPath(infPath))
    {
        g_App.StatusMessage = "SentryDrv.inf not found next to SentryGui.exe (or in SentryDrv\\).";
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    size_t sep = infPath.find_last_of(L"\\/");
    std::wstring infDir = (sep != std::wstring::npos) ? infPath.substr(0, sep) : L"";
    std::wstring sysPath;
    if (!FindSentryDrvSysPath(infDir, sysPath))
    {
        g_App.StatusMessage = "SentryDrv.sys not found beside SentryGui.exe or SentryDrv.inf - aborting to protect boot configuration.";
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    if (infDir.size() > 3 && infDir.back() == L'\\')
        infDir.pop_back();

    UINT errLine = 0;
    HINF hInf = SetupOpenInfFileW(infPath.c_str(), nullptr, INF_STYLE_WIN4, &errLine);
    if (hInf == INVALID_HANDLE_VALUE)
    {
        DWORD err = GetLastError();
        g_App.StatusMessage = "Failed to open SentryDrv.inf (line " + std::to_string(errLine) + "): " +
                              SentryClient::FormatWin32Error(err);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

#if defined(_M_ARM64)
    LPCWSTR installSection = L"DefaultInstall.NTarm64";
    LPCWSTR servicesSection = L"DefaultInstall.NTarm64.Services";
#else
    LPCWSTR installSection = L"DefaultInstall.NTamd64";
    LPCWSTR servicesSection = L"DefaultInstall.NTamd64.Services";
#endif

    // Install safely in order: Files -> Service -> UpperFilters registry entry
    // so a failure cannot leave Volume UpperFilters referencing a missing driver.
    // Force-replace directly from the located SentryDrv.sys (preferring beside SentryGui.exe)
    // so reinstalls never get skipped by SP_COPY_NEWER on matching versions/timestamps.
    std::string copyErr;
    if (!ReplaceDriverBinary(sysPath, copyErr))
    {
        SetupCloseInfFile(hInf);
        g_App.StatusMessage = copyErr;
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    if (!SetupInstallServicesFromInfSectionW(hInf, servicesSection, 0))
    {
        DWORD svcErr = GetLastError();
        SetupCloseInfFile(hInf);
        g_App.StatusMessage = "Failed to register SentryDrv service: " + SentryClient::FormatWin32Error(svcErr);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    if (!SetupInstallFromInfSectionW(
        hwndParent,
        hInf,
        installSection,
        SPINST_REGISTRY,
        nullptr,
        nullptr,
        0,
        nullptr,
        nullptr,
        nullptr,
        nullptr))
    {
        DWORD regErr = GetLastError();
        SetupCloseInfFile(hInf);
        g_App.StatusMessage = "Failed to update Volume UpperFilters: " + SentryClient::FormatWin32Error(regErr);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    SetupCloseInfFile(hInf);
    UpdateDriverInstallStatus();

    g_App.StatusMessage = forceReinstall
        ? "SentryDrv reinstalled from " + WideToUtf8(sysPath) + ". Reboot Windows to load it."
        : "SentryDrv installed via SentryDrv.inf. Reboot Windows to load the driver.";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = true;
    AddLog("[DRV] " + g_App.StatusMessage);

    PromptRestartNowOrLater(hwndParent, forceReinstall);
    return true;
}

static void RefreshVolumes()
{
    g_App.Volumes.clear();
    SENTRYONE_QUERY_RESPONSE resp = {};
    DWORD err = ERROR_SUCCESS;
    if (!SentryClient::QueryVolumes(resp, &err))
    {
        g_App.DriverConnected = false;
        g_App.LastDriverError = err;
        UpdateDriverInstallStatus();
        AddLog("[ERR] QueryVolumes failed: " + SentryClient::FormatWin32Error(err));
        return;
    }

    g_App.DriverConnected = true;
    g_App.DriverStatus = DriverInstallStatus::Connected;
    g_App.LastDriverError = ERROR_SUCCESS;
    for (ULONG i = 0; i < resp.Count; i++)
    {
        if (SentryClient::IsMountedBlockDrive(resp.Volumes[i].MountPoint))
            g_App.Volumes.push_back(resp.Volumes[i]);
    }

    PublishVolumeStatesToRegistry(g_App.Volumes);
    AddLog("[DRV] Loaded " + std::to_string(g_App.Volumes.size()) + " mounted block volume(s) from SentryDrv.");

    if (!g_App.TargetArg.empty())
    {
        bool matched = false;
        bool allDigits = true;
        for (wchar_t ch : g_App.TargetArg)
        {
            if (ch < L'0' || ch > L'9') { allDigits = false; break; }
        }
        if (allDigits)
        {
            ULONG id = wcstoul(g_App.TargetArg.c_str(), nullptr, 10);
            for (const auto& v : g_App.Volumes)
            {
                if (v.VolumeId == id)
                {
                    g_App.TargetVolume = v;
                    g_App.HasTargetVolume = true;
                    RefreshTargetMetadata();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
        {
            WCHAR targetColon[3] = {};
            bool targetIsDrive = SentryClient::NormalizeDriveColon(g_App.TargetArg.c_str(), targetColon);
            for (const auto& v : g_App.Volumes)
            {
                WCHAR volColon[3] = {};
                bool match = false;
                if (targetIsDrive && SentryClient::NormalizeDriveColon(v.MountPoint, volColon))
                    match = (volColon[0] == targetColon[0]);
                else
                    match = (_wcsicmp(v.MountPoint, g_App.TargetArg.c_str()) == 0 ||
                             _wcsicmp(v.DeviceName, g_App.TargetArg.c_str()) == 0);
                if (match)
                {
                    g_App.TargetVolume = v;
                    g_App.HasTargetVolume = true;
                    RefreshTargetMetadata();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
        {
            g_App.HasTargetVolume = false;
            g_App.StatusMessage = "Volume not found: " + WideToUtf8(g_App.TargetArg);
            g_App.StatusIsError = true;
            AddLog("[WARN] " + g_App.StatusMessage);
        }
    }
}

static bool RegisterShellExtension(bool install)
{
    WCHAR exePath[MAX_PATH + 1] = {};
    if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH))
        return false;

    WCHAR* slash = wcsrchr(exePath, L'\\');
    if (!slash) return false;
    *(slash + 1) = L'\0';

    std::wstring dllPath = exePath;
    dllPath += L"SentryShell.dll";

    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        g_App.StatusMessage = "SentryShell.dll not found next to SentryGui.exe.";
        g_App.StatusIsError = true;
        AddLog("[ERR] Missing " + WideToUtf8(dllPath));
        return false;
    }

    std::wstring args = install ? L"/s \"" : L"/u /s \"";
    args += dllPath + L"\"";

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"regsvr32.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei))
    {
        g_App.StatusMessage = "Failed to invoke regsvr32: " + SentryClient::FormatWin32Error(GetLastError());
        g_App.StatusIsError = true;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    DWORD exitCode = 1;
    if (sei.hProcess)
    {
        WaitForSingleObject(sei.hProcess, 10000);
        GetExitCodeProcess(sei.hProcess, &exitCode);
        CloseHandle(sei.hProcess);
    }

    if (exitCode == 0)
    {
        g_App.StatusMessage = install
            ? "Explorer shell extension registered. Restart Explorer if overlays do not appear immediately."
            : "Explorer shell extension unregistered.";
        g_App.StatusIsError = false;
        g_App.StatusIsSuccess = true;
        AddLog(std::string("[SHELL] ") + g_App.StatusMessage);
        return true;
    }

    g_App.StatusMessage = "regsvr32 failed (exit code " + std::to_string(exitCode) + "). Ensure Admin privileges.";
    g_App.StatusIsError = true;
    AddLog("[ERR] " + g_App.StatusMessage);
    return false;
}

static bool ExecuteLockVolume(const SENTRYONE_VOLUME_INFO& vol)
{
    if (SentryClient::IsSystemDrive(vol.MountPoint))
    {
        g_App.StatusMessage = "Locking the Windows system drive is blocked.";
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    DWORD err = ERROR_SUCCESS;
    HANDLE hLockedVol = INVALID_HANDLE_VALUE;
    AddLog("[DRV] Locking and dismounting " + WideToUtf8(vol.MountPoint[0] ? vol.MountPoint : vol.DeviceName) + "...");
    if (!SentryClient::LockAndDismountVolume(vol, &hLockedVol, &err))
    {
        g_App.StatusMessage = "Could not lock and dismount volume (close open files/windows on this drive): " + SentryClient::FormatWin32Error(err);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    bool ok = SentryClient::LockVolume(vol.VolumeId, &err);
    if (hLockedVol != INVALID_HANDLE_VALUE)
    {
        DWORD br = 0;
        DeviceIoControl(hLockedVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
        CloseHandle(hLockedVol);
    }

    if (!ok)
    {
        g_App.StatusMessage = "Lock failed: " + SentryClient::FormatWin32Error(err);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    RefreshVolumes();
    SentryClient::NotifyShellDriveChanged(vol.MountPoint);

    g_App.StatusMessage = "Volume locked and key scrubbed from kernel RAM.";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = true;
    AddLog("[AUTH] Volume " + std::to_string(vol.VolumeId) + " locked.");
    return true;
}

static void StartProtectMigration(const SENTRYONE_VOLUME_INFO& vol, std::string passphrase, bool encryptAllNonZero)
{
    if (g_App.MigrationRunning.load())
        return;

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    g_App.MigrationRunning.store(true);
    g_App.MigrationDone.store(false);
    g_App.StatusMessage = "Protecting volume - see Explorer progress dialog...";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    AddLog(encryptAllNonZero
        ? "[AUTH] Starting AES-256-XTS protection (all non-zero sectors)..."
        : "[AUTH] Starting AES-256-XTS protection (used space only)...");

    HWND hwnd = g_MainHwnd;
    g_App.MigrationThread = std::thread([hwnd, vol, encryptAllNonZero, pw = std::move(passphrase)]() mutable {
        auto res = SentryProgress::ProtectVolumeWithProgress(hwnd, vol, pw.data(), pw.size(), encryptAllNonZero);
        if (!pw.empty())
            SecureZeroMemory(pw.data(), pw.size());

        {
            std::lock_guard<std::mutex> lock(g_App.MigrationMutex);
            g_App.MigrationResult = std::move(res);
        }
        g_App.MigrationRunning.store(false);
        g_App.MigrationDone.store(true);
    });
}

static void StartUnprotectMigration(const SENTRYONE_VOLUME_INFO& vol)
{
    if (g_App.MigrationRunning.load())
        return;

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    g_App.MigrationRunning.store(true);
    g_App.MigrationDone.store(false);
    g_App.StatusMessage = "Removing protection - see Explorer progress dialog...";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    AddLog("[AUTH] Starting unprotect migration with Explorer progress dialog...");

    HWND hwnd = g_MainHwnd;
    g_App.MigrationThread = std::thread([hwnd, vol]() {
        auto res = SentryProgress::UnprotectVolumeWithProgress(hwnd, vol);
        {
            std::lock_guard<std::mutex> lock(g_App.MigrationMutex);
            g_App.MigrationResult = std::move(res);
        }
        g_App.MigrationRunning.store(false);
        g_App.MigrationDone.store(true);
    });
}

static void PollMigrationCompletion()
{
    if (!g_App.MigrationDone.exchange(false))
        return;

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    SentryProgress::VolumeMigrationResult res;
    {
        std::lock_guard<std::mutex> lock(g_App.MigrationMutex);
        res = std::move(g_App.MigrationResult);
    }

    g_App.StatusMessage = res.Message;
    g_App.StatusIsSuccess = res.Success;
    g_App.StatusIsError = !res.Success && !res.Cancelled;
    AddLog((res.Success ? "[AUTH] " : (res.Cancelled ? "[WARN] " : "[ERR] ")) + res.Message);

    RefreshVolumes();
    if (g_App.HasTargetVolume)
        SentryClient::NotifyShellDriveChanged(g_App.TargetVolume.MountPoint);

    if (res.Success && !res.BackupPreserved &&
        (g_App.Mode == AppMode::Protect || g_App.Mode == AppMode::Unprotect))
    {
        g_App.Mode = AppMode::Manager;
    }
}

static void PushAccentButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.23f, 0.51f, 0.96f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.31f, 0.58f, 0.98f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.18f, 0.43f, 0.85f, 1.00f));
}

static void PushDangerButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76f, 0.24f, 0.24f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.86f, 0.31f, 0.31f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.64f, 0.19f, 0.19f, 1.00f));
}

static void PushSecondaryButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.18f, 0.22f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.25f, 0.30f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.16f, 0.20f, 1.00f));
}

static void PushInputStyle()
{
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.067f, 0.075f, 0.094f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.085f, 0.095f, 0.120f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.095f, 0.105f, 0.135f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 9.0f));
}

static void PopInputStyle()
{
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
}

static std::string VolumeDisplayName(const SENTRYONE_VOLUME_INFO& vol)
{
    std::string name = WideToUtf8(vol.MountPoint);
    if (!name.empty() && name.back() != '\\' && name.back() != '/')
        name += "\\";
    return name;
}

static void RenderVolumeSubtitle()
{
    std::string meta = "Mount: " + VolumeDisplayName(g_App.TargetVolume);
    if (!g_App.TargetLabel.empty())
        meta = WideToUtf8(g_App.TargetLabel) + "  |  " + meta;
    if (!g_App.TargetFs.empty())
        meta += "  [" + WideToUtf8(g_App.TargetFs) + "]";
    if (g_App.TargetSizeBytes > 0)
        meta += "  (" + FormatBytes(g_App.TargetSizeBytes) + ")";
    ImGui::TextColored(ImVec4(0.58f, 0.63f, 0.72f, 1.00f), "%s", meta.c_str());
}

static void RenderStatusLine()
{
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    if (!g_App.StatusMessage.empty())
    {
        ImVec4 col = g_App.StatusIsError
            ? ImVec4(0.96f, 0.38f, 0.38f, 1.00f)
            : (g_App.StatusIsSuccess ? ImVec4(0.30f, 0.82f, 0.55f, 1.00f) : ImVec4(0.95f, 0.75f, 0.30f, 1.00f));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(col, "%s", g_App.StatusMessage.c_str());
        ImGui::PopTextWrapPos();
    }
    else
    {
        ImGui::TextDisabled("Direct kernel CNG AES-256-XTS encryption active.");
    }
}

static void SwitchToVolumeMode(AppMode mode, const SENTRYONE_VOLUME_INFO& vol)
{
    ScrubPasswords();
    g_App.Mode = mode;
    g_App.TargetVolume = vol;
    g_App.TargetArg = vol.MountPoint[0] ? vol.MountPoint : vol.DeviceName;
    g_App.HasTargetVolume = true;
    g_App.UnprotectConfirmed = false;
    g_App.StatusMessage.clear();
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    RefreshTargetMetadata();
}

static void RenderManagerCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.110f, 0.122f, 0.149f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.200f, 0.224f, 0.275f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));

    if (ImGui::BeginChild("##ManagerCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders))
    {
        ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "SentryOne");
        ImGui::SameLine();
        ImGui::TextDisabled("|  XTS-AES-256 Volume Manager");

        ImGui::SameLine(cardWidth - 110.0f);
        PushSecondaryButtonColors();
        if (ImGui::SmallButton("Refresh"))
            RefreshVolumes();
        ImGui::PopStyleColor(3);

        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        if (!g_App.DriverConnected)
        {
            if (g_App.DriverStatus == DriverInstallStatus::InstalledNeedsReboot)
            {
                ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.22f, 1.00f),
                    "SentryDrv is installed, but not active yet. Reboot Windows to load it.");
            }
            else
            {
                ImGui::TextColored(ImVec4(0.96f, 0.38f, 0.38f, 1.00f), "%s",
                    SentryClient::FormatWin32Error(g_App.LastDriverError).c_str());
                ImGui::Dummy(ImVec2(0.0f, 8.0f));
                PushAccentButtonColors();
                if (ImGui::Button("Install SentryDrv (INF)"))
                    InstallDriverViaInf(g_MainHwnd);
                ImGui::PopStyleColor(3);
            }
        }
        else if (g_App.Volumes.empty())
        {
            ImGui::TextDisabled("No volumes reported by SentryDrv.");
        }
        else
        {
            ImGui::BeginChild("##VolumeListScroll", ImVec2(0.0f, cardHeight - 170.0f), ImGuiChildFlags_None);
            for (const auto& vol : g_App.Volumes)
            {
                ImGui::PushID((int)vol.VolumeId);
                std::string title = VolumeDisplayName(vol);
                ImVec4 stateCol = ImVec4(0.60f, 0.65f, 0.72f, 1.00f);
                if (vol.State == SentryOneStateProtectedLocked)
                    stateCol = ImVec4(0.96f, 0.72f, 0.22f, 1.00f);
                else if (vol.State == SentryOneStateProtectedUnlocked)
                    stateCol = ImVec4(0.30f, 0.82f, 0.55f, 1.00f);

                ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, 1.00f), "%s", title.c_str());
                ImGui::SameLine(130.0f);
                ImGui::TextColored(stateCol, "%s", SentryClient::StateToLabel(vol.State));

                float btnX = cardWidth - 210.0f;
                ImGui::SameLine(btnX);
                bool isSysDrive = SentryClient::IsSystemDrive(vol.MountPoint);
                if (vol.State == SentryOneStateUnprotected)
                {
                    ImGui::BeginDisabled(isSysDrive);
                    PushAccentButtonColors();
                    if (ImGui::SmallButton(isSysDrive ? "System" : "Protect"))
                        SwitchToVolumeMode(AppMode::Protect, vol);
                    ImGui::PopStyleColor(3);
                    ImGui::EndDisabled();
                }
                else if (vol.State == SentryOneStateProtectedLocked)
                {
                    PushAccentButtonColors();
                    if (ImGui::SmallButton("Unlock"))
                        SwitchToVolumeMode(AppMode::Unlock, vol);
                    ImGui::PopStyleColor(3);
                }
                else
                {
                    ImGui::BeginDisabled(isSysDrive);
                    PushSecondaryButtonColors();
                    if (ImGui::SmallButton("Lock"))
                        ExecuteLockVolume(vol);
                    ImGui::PopStyleColor(3);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    PushDangerButtonColors();
                    if (ImGui::SmallButton("Unprotect"))
                        SwitchToVolumeMode(AppMode::Unprotect, vol);
                    ImGui::PopStyleColor(3);
                }

                ImGui::Separator();
                ImGui::PopID();
            }
            ImGui::EndChild();
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        PushSecondaryButtonColors();
        if (ImGui::Button("Install Explorer Extension"))
            RegisterShellExtension(true);
        ImGui::SameLine();
        if (ImGui::Button("Uninstall Extension"))
            RegisterShellExtension(false);
        ImGui::PopStyleColor(3);

        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        PushSecondaryButtonColors();
        if (ImGui::Button("Reinstall Driver"))
            InstallDriverViaInf(g_MainHwnd, true);
        ImGui::PopStyleColor(3);

        RenderStatusLine();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderActionCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.110f, 0.122f, 0.149f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.200f, 0.224f, 0.275f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28.0f, 24.0f));

    if (ImGui::BeginChild("##AuthCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
    {
        ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "SentryOne");
        ImGui::SameLine();
        ImGui::TextDisabled("|  XTS-AES-256");

        ImGui::SameLine(cardWidth - 88.0f);
        PushSecondaryButtonColors();
        if (ImGui::SmallButton("Volumes") && !g_App.MigrationRunning.load())
        {
            ScrubPasswords();
            g_App.Mode = AppMode::Manager;
            g_App.StatusMessage.clear();
            RefreshVolumes();
        }
        ImGui::PopStyleColor(3);

        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        if (!g_App.HasTargetVolume)
        {
            ImGui::TextColored(ImVec4(0.96f, 0.38f, 0.38f, 1.00f), "Target volume not found.");
            RenderStatusLine();
        }
        else
        {
            std::string volTitle = VolumeDisplayName(g_App.TargetVolume);
            float contentWidth = ImGui::GetContentRegionAvail().x;
            float toggleWidth = 58.0f;
            float spacing = 8.0f;

            if (g_App.Mode == AppMode::Unlock)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Unlock Encrypted Volume %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 14.0f));

                PushInputStyle();
                ImGui::SetNextItemWidth(contentWidth - toggleWidth - spacing);
                ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue;
                if (!g_App.ShowPassword) flags |= ImGuiInputTextFlags_Password;
                bool submitted = ImGui::InputTextWithHint("##PassInput", "Enter volume passphrase...",
                    g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                ImGui::SameLine(0.0f, spacing);
                PushSecondaryButtonColors();
                if (ImGui::Button(g_App.ShowPassword ? "Hide" : "Show", ImVec2(toggleWidth, 0.0f)))
                    g_App.ShowPassword = !g_App.ShowPassword;
                ImGui::PopStyleColor(3);

                ImGui::Dummy(ImVec2(0.0f, 12.0f));
                PushAccentButtonColors();
                if (ImGui::Button("Unlock Drive", ImVec2(contentWidth, 36.0f)) || submitted)
                {
                    size_t len = std::strlen(g_App.Password);
                    if (len == 0)
                    {
                        g_App.StatusMessage = "Passphrase cannot be empty.";
                        g_App.StatusIsError = true;
                        AddLog("[WARN] Empty passphrase rejected.");
                    }
                    else
                    {
                        DWORD err = ERROR_SUCCESS;
                        AddLog("[AUTH] Deriving PBKDF2-HMAC-SHA256 key inside SentryDrv...");
                        bool ok = SentryClient::UnlockVolume(g_App.TargetVolume.VolumeId, g_App.Password, len, &err);
                        ScrubPasswords();

                        if (ok)
                        {
                            SENTRYONE_VOLUME_INFO unlockedVol = g_App.TargetVolume;
                            SentryClient::DismountVolume(unlockedVol, nullptr);
                            g_App.TargetArg.clear();
                            g_App.HasTargetVolume = false;
                            g_App.ShowPassword = false;
                            RefreshVolumes();
                            SentryClient::NotifyShellDriveChanged(unlockedVol.MountPoint);
                            g_App.StatusMessage = "Volume unlocked successfully.";
                            g_App.StatusIsError = false;
                            g_App.StatusIsSuccess = true;
                            AddLog("[AUTH] Volume unlocked.");

                            if (g_App.OpenAfterUnlock)
                            {
                                SentryClient::OpenDriveInExplorer(unlockedVol.MountPoint);
                                g_App.ShouldQuit = true;
                            }
                            else if (g_App.LaunchedFromCli)
                            {
                                g_App.ShouldQuit = true;
                            }
                            else
                            {
                                g_App.Mode = AppMode::Manager;
                            }
                        }
                        else
                        {
                            g_App.StatusMessage = SentryClient::FormatWin32Error(err);
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                            AddLog("[ERR] Unlock failed: " + g_App.StatusMessage);
                        }
                    }
                }
                ImGui::PopStyleColor(3);
                PopInputStyle();
            }
            else if (g_App.Mode == AppMode::Protect)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Protect Volume %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                bool busy = g_App.MigrationRunning.load();
                ImGui::BeginDisabled(busy);
                PushInputStyle();
                ImGui::SetNextItemWidth(contentWidth - toggleWidth - spacing);
                ImGuiInputTextFlags flags = g_App.ShowPassword ? 0 : ImGuiInputTextFlags_Password;
                ImGui::InputTextWithHint("##ProtectPass", "Choose a strong passphrase...",
                    g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                ImGui::SameLine(0.0f, spacing);
                PushSecondaryButtonColors();
                if (ImGui::Button(g_App.ShowPassword ? "Hide" : "Show", ImVec2(toggleWidth, 0.0f)))
                    g_App.ShowPassword = !g_App.ShowPassword;
                ImGui::PopStyleColor(3);

                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                ImGui::SetNextItemWidth(contentWidth);
                ImGui::InputTextWithHint("##ProtectConfirm", "Confirm passphrase...",
                    g_App.ConfirmPassword, IM_ARRAYSIZE(g_App.ConfirmPassword), flags);

                ImGui::Dummy(ImVec2(0.0f, 8.0f));
                if (ImGui::RadioButton("Encrypt all non-zero data (safe after quick format)", g_App.EncryptAllNonZero))
                    g_App.EncryptAllNonZero = true;
                if (ImGui::RadioButton("Encrypt used space only (faster for empty drives)", !g_App.EncryptAllNonZero))
                    g_App.EncryptAllNonZero = false;

                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                PushAccentButtonColors();
                if (ImGui::Button(busy ? "Encrypting..." : "Encrypt & Protect Drive", ImVec2(contentWidth, 36.0f)))
                {
                    size_t len = std::strlen(g_App.Password);
                    if (len < 4)
                    {
                        g_App.StatusMessage = "Passphrase must be at least 4 characters.";
                        g_App.StatusIsError = true;
                    }
                    else if (std::strcmp(g_App.Password, g_App.ConfirmPassword) != 0)
                    {
                        g_App.StatusMessage = "Passphrases do not match.";
                        g_App.StatusIsError = true;
                    }
                    else
                    {
                        std::string pw(g_App.Password, len);
                        ScrubPasswords();
                        StartProtectMigration(g_App.TargetVolume, std::move(pw), g_App.EncryptAllNonZero);
                    }
                }
                ImGui::PopStyleColor(3);
                PopInputStyle();
                ImGui::EndDisabled();
            }
            else if (g_App.Mode == AppMode::Unprotect)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Turn Off Protection on %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 12.0f));

                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.22f, 1.00f),
                    "This decrypts the volume in-place, removes the dual AES-256-XTS tail headers, and restores plaintext access.");
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                bool busy = g_App.MigrationRunning.load();
                ImGui::BeginDisabled(busy);
                ImGui::Checkbox("I confirm I want to remove SentryOne encryption", &g_App.UnprotectConfirmed);
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                ImGui::BeginDisabled(!g_App.UnprotectConfirmed);
                PushDangerButtonColors();
                if (ImGui::Button(busy ? "Decrypting..." : "Confirm & Remove Protection", ImVec2(contentWidth, 36.0f)))
                {
                    StartUnprotectMigration(g_App.TargetVolume);
                }
                ImGui::PopStyleColor(3);
                ImGui::EndDisabled();
                ImGui::EndDisabled();
            }
            else if (g_App.Mode == AppMode::Lock)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Lock Volume %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 14.0f));

                PushAccentButtonColors();
                if (ImGui::Button("Lock Drive Now", ImVec2(contentWidth, 36.0f)))
                {
                    ExecuteLockVolume(g_App.TargetVolume);
                }
                ImGui::PopStyleColor(3);
            }

            RenderStatusLine();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderSentryWindow()
{
    PollMigrationCompletion();

    const float winW = (float)g_WinWidth;
    const float winH = (float)g_WinHeight;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(winW, winH));

    ImGuiWindowFlags bgFlags = ImGuiWindowFlags_NoTitleBar
        | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoMove
        | ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_NoBringToFrontOnFocus
        | ImGuiWindowFlags_NoScrollbar;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.075f, 0.082f, 0.102f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    if (ImGui::Begin("##MainBackground", nullptr, bgFlags))
    {
        float debugHeight = g_App.ShowDebugPane ? 150.0f : 0.0f;
        float availHeight = winH - debugHeight;

        float cardWidth = (g_App.Mode == AppMode::Manager)
            ? 590.0f
            : (g_App.Mode == AppMode::Protect ? 500.0f : 460.0f);
        float cardHeight = (g_App.Mode == AppMode::Manager)
            ? 385.0f
            : (g_App.Mode == AppMode::Protect ? 375.0f : 315.0f);
        ImVec2 cardPos((winW - cardWidth) * 0.5f, (availHeight - cardHeight) * 0.5f - 10.0f);
        if (cardPos.y < 16.0f) cardPos.y = 16.0f;
        ImGui::SetCursorPos(cardPos);

        if (g_App.Mode == AppMode::Manager)
            RenderManagerCard(cardWidth, cardHeight);
        else
            RenderActionCard(cardWidth, cardHeight);

        // Debug log toggle button
        float toggleW = 115.0f;
        float toggleH = 26.0f;
        float margin = 12.0f;
        ImGui::SetCursorPos(ImVec2(winW - toggleW - margin, winH - toggleH - margin - debugHeight));

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.14f, 0.18f, 0.95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.19f, 0.21f, 0.26f, 1.00f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
        if (ImGui::Button(g_App.ShowDebugPane ? "Hide Debug" : "Debug Log", ImVec2(toggleW, toggleH)))
            g_App.ShowDebugPane = !g_App.ShowDebugPane;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);

        if (g_App.ShowDebugPane)
        {
            ImGui::SetCursorPos(ImVec2(0.0f, winH - debugHeight));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.050f, 0.055f, 0.070f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.180f, 0.200f, 0.250f, 1.00f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));

            if (ImGui::BeginChild("##DebugPane", ImVec2(winW, debugHeight), ImGuiChildFlags_Borders))
            {
                ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "DIAGNOSTICS & CRYPTO LOG");
                ImGui::SameLine(winW - 92.0f);
                if (ImGui::SmallButton("Clear Log"))
                    g_App.DebugLogs.clear();

                ImGui::Separator();
                ImGui::BeginChild("##LogScrollRegion", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                for (const auto& entry : g_App.DebugLogs)
                {
                    if (entry.find("[WARN]") != std::string::npos || entry.find("[ERR]") != std::string::npos)
                        ImGui::TextColored(ImVec4(0.96f, 0.55f, 0.35f, 1.00f), "%s", entry.c_str());
                    else if (entry.find("[AUTH]") != std::string::npos)
                        ImGui::TextColored(ImVec4(0.35f, 0.82f, 0.58f, 1.00f), "%s", entry.c_str());
                    else
                        ImGui::TextColored(ImVec4(0.68f, 0.72f, 0.80f, 1.00f), "%s", entry.c_str());
                }
                if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
                    ImGui::SetScrollHereY(1.0f);
                ImGui::EndChild();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

// Parse CLI arguments. Returns false if the process already handled the request headlessly and should exit.
static bool ParseCommandLine(PWSTR cmdLine, int& outExitCode)
{
    outExitCode = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return true;

    UNREFERENCED_PARAMETER(cmdLine);

    if (argc >= 2)
    {
        std::wstring cmd = argv[1];
        if (_wcsicmp(cmd.c_str(), L"--install-shell") == 0)
        {
            outExitCode = RegisterShellExtension(true) ? 0 : 1;
            LocalFree(argv);
            return false;
        }
        if (_wcsicmp(cmd.c_str(), L"--uninstall-shell") == 0)
        {
            outExitCode = RegisterShellExtension(false) ? 0 : 1;
            LocalFree(argv);
            return false;
        }
        if (_wcsicmp(cmd.c_str(), L"--unlock") == 0 && argc >= 3)
        {
            g_App.LaunchedFromCli = true;
            g_App.Mode = AppMode::Unlock;
            g_App.TargetArg = argv[2];
            for (int i = 3; i < argc; i++)
            {
                if (_wcsicmp(argv[i], L"--open-after") == 0)
                    g_App.OpenAfterUnlock = true;
            }
        }
        else if (_wcsicmp(cmd.c_str(), L"--protect") == 0 && argc >= 3)
        {
            g_App.LaunchedFromCli = true;
            g_App.Mode = AppMode::Protect;
            g_App.TargetArg = argv[2];
        }
        else if (_wcsicmp(cmd.c_str(), L"--unprotect") == 0 && argc >= 3)
        {
            g_App.LaunchedFromCli = true;
            g_App.Mode = AppMode::Unprotect;
            g_App.TargetArg = argv[2];
        }
        else if (_wcsicmp(cmd.c_str(), L"--lock") == 0 && argc >= 3)
        {
            g_App.LaunchedFromCli = true;
            g_App.Mode = AppMode::Lock;
            g_App.TargetArg = argv[2];
            RefreshVolumes();
            if (g_App.HasTargetVolume && ExecuteLockVolume(g_App.TargetVolume))
            {
                LocalFree(argv);
                return false;
            }
        }
        else if (_wcsicmp(cmd.c_str(), L"--open") == 0 && argc >= 3)
        {
            g_App.LaunchedFromCli = true;
            g_App.TargetArg = argv[2];
            RefreshVolumes();
            if (g_App.HasTargetVolume && g_App.TargetVolume.State == SentryOneStateProtectedLocked)
            {
                g_App.Mode = AppMode::Unlock;
                g_App.OpenAfterUnlock = true;
            }
            else
            {
                SentryClient::OpenDriveInExplorer(argv[2]);
                LocalFree(argv);
                return false;
            }
        }
    }

    LocalFree(argv);
    return true;
}

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nShowCmd)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    ImGui_ImplWin32_EnableDpiAwareness();

    AddLog("[INIT] SentryOne UI initialized.");

    int earlyExit = 0;
    if (!ParseCommandLine(lpCmdLine, earlyExit))
        return earlyExit;

    if (g_App.Volumes.empty())
        RefreshVolumes();

    if (g_App.DriverStatus == DriverInstallStatus::NotInstalled)
    {
        std::wstring infPath;
        if (FindSentryDrvInfPath(infPath))
        {
            std::wstring prompt = L"SentryDrv is not installed on this system.\n\nInstall it now using:\n" +
                                  infPath +
                                  L"\n\n(A Windows reboot will be required afterward.)";
            if (MessageBoxW(nullptr, prompt.c_str(), L"SentryOne - Driver Not Installed", MB_YESNO | MB_ICONQUESTION) == IDYES)
            {
                InstallDriverViaInf(nullptr, false);
                if (g_App.ShouldQuit)
                    return 0;
            }
        }
    }

    WNDCLASSEXW wc = {
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
        hInstance, nullptr, nullptr, nullptr, nullptr,
        L"SentryOneGuiClass", nullptr
    };
    ::RegisterClassExW(&wc);

    RECT rc = { 0, 0, (LONG)g_WinWidth, (LONG)g_WinHeight };
    DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    g_MainHwnd = ::CreateWindowW(
        wc.lpszClassName, L"SentryOne",
        style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, wc.hInstance, nullptr
    );

    COLORREF captionColor = RGB(30, 30, 30);
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));
    COLORREF textColor = RGB(255, 255, 255);
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_TEXT_COLOR, &textColor, sizeof(textColor));

    if (!CreateDeviceD3D(g_MainHwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ::ShowWindow(g_MainHwnd, nShowCmd);
    ::UpdateWindow(g_MainHwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFont* font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", std::floor(17.0f));
    if (!font) io.Fonts->AddFontDefault();

    ImGui::StyleColorsDark();
    ImGui_ImplWin32_Init(g_MainHwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    float clearColor[4] = { 0.075f, 0.082f, 0.102f, 1.00f };

    bool done = false;
    while (!done && !g_App.ShouldQuit)
    {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done) break;

        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        RenderSentryWindow();

        ImGui::Render();
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);
    }

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    ScrubPasswords();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(g_MainHwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        featureLevels, 2, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext
    );
    if (res != S_OK) return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget()
{
    ID3D11Texture2D* pBackBuffer = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    if (pBackBuffer)
    {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget()
{
    if (g_mainRenderTargetView)
    {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam);
        g_ResizeHeight = (UINT)HIWORD(lParam);
        g_WinWidth = g_ResizeWidth;
        g_WinHeight = g_ResizeHeight;
        return 0;

    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;

    case WM_CLOSE:
        if (g_App.MigrationRunning.load())
        {
            MessageBoxW(
                hWnd,
                L"A volume migration is currently running.\nPlease wait for it to finish or click Cancel on the Explorer progress dialog.",
                L"SentryOne",
                MB_OK | MB_ICONINFORMATION
            );
            return 0;
        }
        break;

    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
