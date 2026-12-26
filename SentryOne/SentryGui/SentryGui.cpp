#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>
#include <setupapi.h>
#include <dwmapi.h>
#include <bcrypt.h>
#include <commdlg.h>
#include <tchar.h>
#include <array>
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
#include "resource.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comdlg32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif

// Fonts & app icon texture loaded during initialization
static ImFont* g_FontBody = nullptr;
static ImFont* g_FontTitle = nullptr;
static ImFont* g_FontSmall = nullptr;
static ImFont* g_FontMono = nullptr;
static ID3D11ShaderResourceView* g_AppIconSrv = nullptr;

// DirectX 11 globals
static ID3D11Device*           g_pd3dDevice = nullptr;
static ID3D11DeviceContext*    g_pd3dDeviceContext = nullptr;
static IDXGISwapChain*         g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static UINT g_ResizeWidth = 0, g_ResizeHeight = 0;

static UINT g_WinWidth = 720;
static UINT g_WinHeight = 520;
static HWND g_MainHwnd = nullptr;

enum class AppMode
{
    Manager,
    Advanced,
    Unlock,
    Protect,
    Lock,
    Unprotect,
    ChangePassword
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
    struct VolumeMeta
    {
        std::wstring Label;
        std::wstring Fs;
        ULONGLONG    SizeBytes = 0;
        ID3D11ShaderResourceView* IconSrv = nullptr;
        bool         IconAttempted = false;
    };
    std::vector<VolumeMeta> VolumeMetas;

    char Password[SENTRYONE_MAX_PASSPHRASE_LEN + 1] = {};
    char ConfirmPassword[SENTRYONE_MAX_PASSPHRASE_LEN + 1] = {};

    // Recovery Key state (Protect + Unlock/Reset flows)
    bool  EnableRecoveryKey = true;
    bool  HasGeneratedRecoveryKey = false;
    bool  RecoveryKeySaved = false;
    bool  RecoveryKeyCopied = false;
    UCHAR RecoveryKeyRaw[SENTRYONE_RECOVERY_KEY_SIZE] = {};
    char  RecoveryKeyFormatted[128] = {};
    bool  UseRecoveryUnlock = false;
    char  RecoveryKeyInput[256] = {};
    bool  PromptPassphraseReset = false;
    SENTRYONE_VOLUME_INFO RecoveredVolume = {};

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

static void ScrubRecoveryKey()
{
    SecureZeroMemory(g_App.RecoveryKeyRaw, sizeof(g_App.RecoveryKeyRaw));
    SecureZeroMemory(g_App.RecoveryKeyFormatted, sizeof(g_App.RecoveryKeyFormatted));
    SecureZeroMemory(g_App.RecoveryKeyInput, sizeof(g_App.RecoveryKeyInput));
    g_App.HasGeneratedRecoveryKey = false;
    g_App.RecoveryKeySaved = false;
    g_App.RecoveryKeyCopied = false;
}

static void FormatRecoveryKey(const UCHAR raw[SENTRYONE_RECOVERY_KEY_SIZE], char outBuf[128])
{
    static const char kHex[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (size_t i = 0; i < SENTRYONE_RECOVERY_KEY_SIZE; i++)
    {
        if (i > 0)
        {
            if ((i % 8) == 0)
                outBuf[pos++] = '\n';
            else if ((i % 2) == 0)
                outBuf[pos++] = '-';
        }
        outBuf[pos++] = kHex[(raw[i] >> 4) & 0x0F];
        outBuf[pos++] = kHex[raw[i] & 0x0F];
    }
    outBuf[pos] = '\0';
}

static bool GenerateRecoveryKey()
{
    UCHAR buf[SENTRYONE_RECOVERY_KEY_SIZE] = {};
    NTSTATUS status = BCryptGenRandom(
        nullptr,
        buf,
        SENTRYONE_RECOVERY_KEY_SIZE,
        BCRYPT_USE_SYSTEM_PREFERRED_RNG
    );
    if (status != 0)
    {
        SecureZeroMemory(buf, sizeof(buf));
        return false;
    }

    memcpy(g_App.RecoveryKeyRaw, buf, SENTRYONE_RECOVERY_KEY_SIZE);
    SecureZeroMemory(buf, sizeof(buf));
    FormatRecoveryKey(g_App.RecoveryKeyRaw, g_App.RecoveryKeyFormatted);
    g_App.HasGeneratedRecoveryKey = true;
    g_App.RecoveryKeySaved = false;
    g_App.RecoveryKeyCopied = false;
    return true;
}

static bool ParseRecoveryKeyHex(const char* input, UCHAR outRaw[SENTRYONE_RECOVERY_KEY_SIZE])
{
    ZeroMemory(outRaw, SENTRYONE_RECOVERY_KEY_SIZE);
    if (!input)
        return false;

    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };

    size_t nibbleCount = 0;
    int highNibble = -1;
    for (const char* p = input; *p != '\0'; p++)
    {
        char c = *p;
        if (c == '-' || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '_')
            continue;
        int v = hexVal(c);
        if (v < 0)
        {
            SecureZeroMemory(outRaw, SENTRYONE_RECOVERY_KEY_SIZE);
            return false;
        }
        if (nibbleCount >= SENTRYONE_RECOVERY_KEY_SIZE * 2)
        {
            SecureZeroMemory(outRaw, SENTRYONE_RECOVERY_KEY_SIZE);
            return false;
        }
        if ((nibbleCount & 1) == 0)
        {
            highNibble = v;
        }
        else
        {
            outRaw[nibbleCount >> 1] = (UCHAR)((highNibble << 4) | v);
        }
        nibbleCount++;
    }

    if (nibbleCount != SENTRYONE_RECOVERY_KEY_SIZE * 2)
    {
        SecureZeroMemory(outRaw, SENTRYONE_RECOVERY_KEY_SIZE);
        return false;
    }
    return true;
}

static bool CopyTextToClipboard(HWND hwnd, const char* text)
{
    if (!text || !text[0])
        return false;
    size_t len = std::strlen(text) + 1;
    if (!OpenClipboard(hwnd))
        return false;
    EmptyClipboard();
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!hMem)
    {
        CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(hMem);
    if (dst)
    {
        memcpy(dst, text, len);
        GlobalUnlock(hMem);
        SetClipboardData(CF_TEXT, hMem);
        CloseClipboard();
        return true;
    }
    GlobalFree(hMem);
    CloseClipboard();
    return false;
}

static bool IsPathOnTargetVolume(LPCWSTR filePath, const SENTRYONE_VOLUME_INFO& vol)
{
    if (!filePath || !filePath[0])
        return false;

    WCHAR fileRoot[MAX_PATH + 1] = {};
    if (!GetVolumePathNameW(filePath, fileRoot, MAX_PATH))
        return false;

    WCHAR fileColon[3] = {};
    WCHAR targetColon[3] = {};
    if (SentryClient::NormalizeDriveColon(fileRoot, fileColon) &&
        SentryClient::NormalizeDriveColon(vol.MountPoint, targetColon))
    {
        return fileColon[0] == targetColon[0];
    }

    std::wstring mp = vol.MountPoint;
    if (!mp.empty() && mp.back() != L'\\' && mp.back() != L'/')
        mp += L'\\';
    return !mp.empty() && _wcsicmp(fileRoot, mp.c_str()) == 0;
}

static bool SaveRecoveryKeyToFile(HWND hwndParent, const SENTRYONE_VOLUME_INFO& vol, const char* formattedKey, std::string& outError)
{
    outError.clear();
    WCHAR defaultName[MAX_PATH] = L"SentryOne-Recovery-Key.txt";
    WCHAR colon[3] = {};
    if (SentryClient::NormalizeDriveColon(vol.MountPoint, colon))
    {
        swprintf_s(defaultName, L"SentryOne-Recovery-Key-%c.txt", colon[0]);
    }

    WCHAR filePath[MAX_PATH] = {};
    wcscpy_s(filePath, defaultName);

    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwndParent;
    ofn.lpstrFilter = L"Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"txt";
    ofn.lpstrTitle = L"Save SentryOne Recovery Key";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&ofn))
        return false;

    if (IsPathOnTargetVolume(filePath, vol))
    {
        outError = "Cannot save the recovery key onto the drive you are encrypting. Choose a different location (e.g., another drive or USB).";
        return false;
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char headerBuf[512] = {};
    std::string driveName = WideToUtf8(vol.MountPoint[0] ? vol.MountPoint : vol.DeviceName);
    sprintf_s(headerBuf,
        "SentryOne Recovery Key\r\n"
        "======================\r\n"
        "Drive:   %s\r\n"
        "Created: %04u-%02u-%02u %02u:%02u:%02u\r\n"
        "\r\n"
        "Keep this file in a safe place (NOT on the protected drive).\r\n"
        "If you forget your passphrase, enter this key to unlock the drive:\r\n"
        "\r\n",
        driveName.c_str(),
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond
    );

    // Convert LF to CRLF for Notepad compatibility
    std::string content = headerBuf;
    for (const char* p = formattedKey; *p != '\0'; p++)
    {
        if (*p == '\n')
            content += "\r\n";
        else
            content += *p;
    }
    content += "\r\n";

    HANDLE hFile = CreateFileW(
        filePath,
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE)
    {
        outError = "Failed to save recovery key file: " + SentryClient::FormatWin32Error(GetLastError());
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hFile, content.data(), (DWORD)content.size(), &written, nullptr);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(hFile);
    SecureZeroMemory(content.data(), content.size());

    if (!ok || written != (DWORD)content.size())
    {
        outError = "Failed to write recovery key file: " + SentryClient::FormatWin32Error(err);
        return false;
    }
    return true;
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

static void ClearVolumeIcons()
{
    for (auto& meta : g_App.VolumeMetas)
    {
        if (meta.IconSrv)
        {
            meta.IconSrv->Release();
            meta.IconSrv = nullptr;
        }
        meta.IconAttempted = false;
    }
}

static ID3D11ShaderResourceView* CreateTextureFromHIcon(HICON hIcon)
{
    if (!hIcon || !g_pd3dDevice)
        return nullptr;

    ICONINFO ii = {};
    if (!GetIconInfo(hIcon, &ii))
        return nullptr;

    int width = 32;
    int height = 32;
    BITMAP bm = {};
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) == sizeof(bm) && bm.bmWidth > 0 && bm.bmHeight > 0)
    {
        width = bm.bmWidth;
        height = bm.bmHeight;
    }
    if (width > 64) width = 64;
    if (height > 64) height = 64;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC hdcScreen = GetDC(nullptr);
    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    void* bits = nullptr;
    HBITMAP hDib = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ID3D11ShaderResourceView* srv = nullptr;

    if (hDib && bits)
    {
        const size_t pixelCount = (size_t)width * (size_t)height;
        ZeroMemory(bits, pixelCount * 4);
        HGDIOBJ oldObj = SelectObject(hdcMem, hDib);
        DrawIconEx(hdcMem, 0, 0, hIcon, width, height, 0, nullptr, DI_NORMAL);
        SelectObject(hdcMem, oldObj);

        std::vector<BYTE> rgba(pixelCount * 4);
        const BYTE* bgra = static_cast<const BYTE*>(bits);
        bool anyAlpha = false;
        for (size_t i = 0; i < pixelCount; i++)
        {
            if (bgra[i * 4 + 3] != 0)
            {
                anyAlpha = true;
                break;
            }
        }

        // If the icon has no embedded alpha channel, extract transparency from hbmMask
        std::vector<BYTE> maskBits;
        if (!anyAlpha && ii.hbmMask)
        {
            maskBits.resize(pixelCount * 4, 0);
            BITMAPINFO maskBmi = bmi;
            GetDIBits(hdcMem, ii.hbmMask, 0, (UINT)height, maskBits.data(), &maskBmi, DIB_RGB_COLORS);
        }

        for (size_t i = 0; i < pixelCount; i++)
        {
            BYTE b = bgra[i * 4 + 0];
            BYTE g = bgra[i * 4 + 1];
            BYTE r = bgra[i * 4 + 2];
            BYTE a = bgra[i * 4 + 3];
            if (!anyAlpha)
            {
                if (!maskBits.empty())
                    a = (maskBits[i * 4] == 0) ? 255 : 0;
                else
                    a = (r | g | b) ? 255 : 0;
            }
            rgba[i * 4 + 0] = r;
            rgba[i * 4 + 1] = g;
            rgba[i * 4 + 2] = b;
            rgba[i * 4 + 3] = a;
        }

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = (UINT)width;
        desc.Height = (UINT)height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA initData = {};
        initData.pSysMem = rgba.data();
        initData.SysMemPitch = (UINT)(width * 4);

        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(g_pd3dDevice->CreateTexture2D(&desc, &initData, &tex)) && tex)
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = desc.Format;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            g_pd3dDevice->CreateShaderResourceView(tex, &srvDesc, &srv);
            tex->Release();
        }
    }

    if (hDib) DeleteObject(hDib);
    if (hdcMem) DeleteDC(hdcMem);
    if (hdcScreen) ReleaseDC(nullptr, hdcScreen);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return srv;
}

static ID3D11ShaderResourceView* LoadVolumeShellIcon(const SENTRYONE_VOLUME_INFO& vol)
{
    if (!g_pd3dDevice)
        return nullptr;

    WCHAR root[4] = {};
    HICON hIcon = nullptr;
    if (SentryClient::NormalizeDriveRoot(vol.MountPoint, root))
    {
        if (vol.State != SentryOneStateProtectedLocked)
        {
            SHFILEINFOW sfi = {};
            if (SHGetFileInfoW(root, 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon)
                hIcon = sfi.hIcon;
        }

        if (!hIcon)
        {
            SHSTOCKICONID siid = (GetDriveTypeW(root) == DRIVE_REMOVABLE)
                ? SIID_DRIVEREMOVE
                : SIID_DRIVEFIXED;
            SHSTOCKICONINFO sii = {};
            sii.cbSize = sizeof(sii);
            if (SUCCEEDED(SHGetStockIconInfo(siid, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon)
                hIcon = sii.hIcon;
        }
    }
    else
    {
        SHSTOCKICONINFO sii = {};
        sii.cbSize = sizeof(sii);
        if (SUCCEEDED(SHGetStockIconInfo(SIID_DRIVEFIXED, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon)
            hIcon = sii.hIcon;
    }

    if (!hIcon)
        return nullptr;

    ID3D11ShaderResourceView* srv = CreateTextureFromHIcon(hIcon);
    DestroyIcon(hIcon);
    return srv;
}

static void EnsureVolumeIconsLoaded()
{
    if (!g_pd3dDevice)
        return;

    for (size_t i = 0; i < g_App.Volumes.size() && i < g_App.VolumeMetas.size(); i++)
    {
        if (!g_App.VolumeMetas[i].IconAttempted)
        {
            g_App.VolumeMetas[i].IconAttempted = true;
            g_App.VolumeMetas[i].IconSrv = LoadVolumeShellIcon(g_App.Volumes[i]);
        }
    }
}

static ID3D11ShaderResourceView* FindVolumeIcon(const SENTRYONE_VOLUME_INFO& vol)
{
    EnsureVolumeIconsLoaded();
    for (size_t i = 0; i < g_App.Volumes.size() && i < g_App.VolumeMetas.size(); i++)
    {
        if (g_App.Volumes[i].VolumeId == vol.VolumeId)
            return g_App.VolumeMetas[i].IconSrv;
    }
    return nullptr;
}

static void LoadAppIconTexture(HINSTANCE hInstance)
{
    if (g_AppIconSrv || !g_pd3dDevice)
        return;

    HICON hIcon = (HICON)LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_SENTRY_APP),
        IMAGE_ICON,
        64,
        64,
        0);
    if (!hIcon)
        return;

    g_AppIconSrv = CreateTextureFromHIcon(hIcon);
    DestroyIcon(hIcon);
}

static void ClearAppIconTexture()
{
    if (g_AppIconSrv)
    {
        g_AppIconSrv->Release();
        g_AppIconSrv = nullptr;
    }
}

static void RefreshVolumes()
{
    ClearVolumeIcons();
    g_App.Volumes.clear();
    g_App.VolumeMetas.clear();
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
        {
            g_App.Volumes.push_back(resp.Volumes[i]);
            AppState::VolumeMeta meta;
            SentryClient::GetVolumeLabelAndFs(resp.Volumes[i].MountPoint, meta.Label, meta.Fs);
            SentryClient::GetVolumeSizeBytes(resp.Volumes[i], meta.SizeBytes, nullptr);
            g_App.VolumeMetas.push_back(std::move(meta));
        }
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

static void StartProtectMigration(
    const SENTRYONE_VOLUME_INFO& vol,
    std::string passphrase,
    bool encryptAllNonZero,
    bool useRecoveryKey,
    std::array<UCHAR, SENTRYONE_RECOVERY_KEY_SIZE> recoveryKey)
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
    if (useRecoveryKey)
        AddLog("[AUTH] Recovery key slot enabled (VMK v4 header).");

    HWND hwnd = g_MainHwnd;
    g_App.MigrationThread = std::thread([hwnd, vol, encryptAllNonZero, useRecoveryKey, recoveryKey, pw = std::move(passphrase)]() mutable {
        auto res = SentryProgress::ProtectVolumeWithProgress(
            hwnd,
            vol,
            pw.data(),
            pw.size(),
            encryptAllNonZero,
            useRecoveryKey ? recoveryKey.data() : nullptr
        );
        if (!pw.empty())
            SecureZeroMemory(pw.data(), pw.size());
        SecureZeroMemory(recoveryKey.data(), recoveryKey.size());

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
        ScrubRecoveryKey();
        g_App.Mode = AppMode::Manager;
    }
}

// ============================================================================
// Modern Dark Slate Theme & Reusable UI Components
// ============================================================================

namespace Theme
{
    static const ImVec4 BgApp         = ImVec4(0.055f, 0.067f, 0.090f, 1.00f); // #0E1117
    static const ImVec4 BgCard        = ImVec4(0.086f, 0.106f, 0.133f, 1.00f); // #161B22
    static const ImVec4 BgSurface     = ImVec4(0.110f, 0.133f, 0.169f, 1.00f); // #1C222B
    static const ImVec4 BgInput       = ImVec4(0.047f, 0.059f, 0.078f, 1.00f); // #0C0F14
    static const ImVec4 BgLog         = ImVec4(0.039f, 0.047f, 0.063f, 1.00f); // #0A0C10

    static const ImVec4 Border        = ImVec4(0.157f, 0.188f, 0.243f, 1.00f); // #28303E
    static const ImVec4 BorderSubtle  = ImVec4(0.169f, 0.204f, 0.259f, 1.00f); // #2B3442
    static const ImVec4 BorderInput   = ImVec4(0.200f, 0.235f, 0.294f, 1.00f); // #333C4B

    static const ImVec4 TextPrimary   = ImVec4(0.941f, 0.965f, 0.988f, 1.00f); // #F0F6FC
    static const ImVec4 TextSecondary = ImVec4(0.616f, 0.655f, 0.702f, 1.00f); // #9DA7B3
    static const ImVec4 TextMuted     = ImVec4(0.451f, 0.494f, 0.557f, 1.00f); // #737E8E

    static const ImVec4 Accent        = ImVec4(0.184f, 0.506f, 0.969f, 1.00f); // #2F81F7
    static const ImVec4 AccentHover   = ImVec4(0.267f, 0.576f, 0.973f, 1.00f); // #4493F8
    static const ImVec4 AccentActive  = ImVec4(0.141f, 0.424f, 0.878f, 1.00f); // #246CE0

    static const ImVec4 Success       = ImVec4(0.247f, 0.725f, 0.314f, 1.00f); // #3FB950
    static const ImVec4 Warning       = ImVec4(0.890f, 0.702f, 0.255f, 1.00f); // #E3B341
    static const ImVec4 Danger        = ImVec4(0.855f, 0.212f, 0.200f, 1.00f); // #DA3633
    static const ImVec4 DangerHover   = ImVec4(0.898f, 0.325f, 0.294f, 1.00f); // #E5534B
    static const ImVec4 DangerActive  = ImVec4(0.714f, 0.137f, 0.141f, 1.00f); // #B62324
    static const ImVec4 Neutral       = ImVec4(0.553f, 0.596f, 0.659f, 1.00f); // #8D98A8
}

enum class ButtonVariant
{
    Primary,
    Secondary,
    Ghost,
    Danger,
    DangerOutline
};

static void ApplySentryTheme()
{
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();

    s.WindowRounding    = 0.0f;
    s.ChildRounding     = 10.0f;
    s.FrameRounding     = 7.0f;
    s.PopupRounding     = 8.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding      = 6.0f;
    s.TabRounding       = 7.0f;

    s.WindowBorderSize  = 0.0f;
    s.ChildBorderSize   = 1.0f;
    s.PopupBorderSize   = 1.0f;
    s.FrameBorderSize   = 1.0f;

    s.WindowPadding     = ImVec2(0.0f, 0.0f);
    s.FramePadding      = ImVec2(12.0f, 7.0f);
    s.ItemSpacing       = ImVec2(8.0f, 8.0f);
    s.ItemInnerSpacing  = ImVec2(8.0f, 6.0f);
    s.ScrollbarSize     = 9.0f;
    s.DisabledAlpha     = 0.45f;

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]             = Theme::BgApp;
    c[ImGuiCol_ChildBg]              = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_PopupBg]              = Theme::BgSurface;
    c[ImGuiCol_Border]               = Theme::Border;
    c[ImGuiCol_BorderShadow]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

    c[ImGuiCol_Text]                 = Theme::TextPrimary;
    c[ImGuiCol_TextDisabled]         = Theme::TextMuted;

    c[ImGuiCol_FrameBg]              = Theme::BgInput;
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.095f, 0.114f, 0.145f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.110f, 0.133f, 0.169f, 1.00f);

    c[ImGuiCol_CheckMark]            = Theme::AccentHover;
    c[ImGuiCol_Separator]            = ImVec4(0.169f, 0.204f, 0.259f, 0.85f);
    c[ImGuiCol_SeparatorHovered]     = Theme::BorderInput;
    c[ImGuiCol_SeparatorActive]      = Theme::Accent;

    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.220f, 0.255f, 0.314f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.290f, 0.333f, 0.408f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.360f, 0.412f, 0.498f, 1.00f);

    c[ImGuiCol_Header]               = ImVec4(0.184f, 0.506f, 0.969f, 0.22f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.184f, 0.506f, 0.969f, 0.32f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.184f, 0.506f, 0.969f, 0.42f);

    c[ImGuiCol_Button]               = ImVec4(0.141f, 0.169f, 0.212f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.188f, 0.224f, 0.278f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.118f, 0.141f, 0.176f, 1.00f);
    c[ImGuiCol_NavHighlight]         = Theme::Accent;
    c[ImGuiCol_TextSelectedBg]       = ImVec4(0.184f, 0.506f, 0.969f, 0.35f);
}

static bool StyledButton(
    const char* label,
    ButtonVariant variant,
    const ImVec2& size = ImVec2(0.0f, 34.0f),
    float rounding = 7.0f)
{
    ImVec4 bg, bgHover, bgActive, text, border;
    switch (variant)
    {
    case ButtonVariant::Primary:
        bg       = Theme::Accent;
        bgHover  = Theme::AccentHover;
        bgActive = Theme::AccentActive;
        text     = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        border   = ImVec4(0.32f, 0.62f, 0.99f, 0.45f);
        break;
    case ButtonVariant::Danger:
        bg       = Theme::Danger;
        bgHover  = Theme::DangerHover;
        bgActive = Theme::DangerActive;
        text     = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        border   = ImVec4(0.95f, 0.40f, 0.38f, 0.40f);
        break;
    case ButtonVariant::DangerOutline:
        bg       = ImVec4(0.855f, 0.212f, 0.200f, 0.10f);
        bgHover  = ImVec4(0.855f, 0.212f, 0.200f, 0.24f);
        bgActive = ImVec4(0.855f, 0.212f, 0.200f, 0.34f);
        text     = ImVec4(0.980f, 0.478f, 0.455f, 1.00f);
        border   = ImVec4(0.855f, 0.212f, 0.200f, 0.42f);
        break;
    case ButtonVariant::Ghost:
        bg       = ImVec4(1.0f, 1.0f, 1.0f, 0.035f);
        bgHover  = ImVec4(1.0f, 1.0f, 1.0f, 0.085f);
        bgActive = ImVec4(1.0f, 1.0f, 1.0f, 0.120f);
        text     = Theme::TextSecondary;
        border   = ImVec4(1.0f, 1.0f, 1.0f, 0.085f);
        break;
    case ButtonVariant::Secondary:
    default:
        bg       = ImVec4(0.141f, 0.169f, 0.212f, 1.00f);
        bgHover  = ImVec4(0.192f, 0.227f, 0.282f, 1.00f);
        bgActive = ImVec4(0.118f, 0.141f, 0.180f, 1.00f);
        text     = Theme::TextPrimary;
        border   = ImVec4(0.243f, 0.282f, 0.349f, 0.90f);
        break;
    }

    ImGui::PushStyleColor(ImGuiCol_Button, bg);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bgHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, bgActive);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    ImGui::PushStyleColor(ImGuiCol_Border, border);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.0f, 0.0f));

    bool pressed = ImGui::Button(label, size);
    if (ImGui::IsItemHovered())
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(5);
    return pressed;
}

static void PushInputStyle()
{
    ImGui::PushStyleColor(ImGuiCol_FrameBg, Theme::BgInput);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.075f, 0.090f, 0.118f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.086f, 0.106f, 0.137f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Border, Theme::BorderInput);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 9.0f));
}

static void PopInputStyle()
{
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(4);
}

static ImU32 ToU32(const ImVec4& col, float alphaScale = 1.0f)
{
    return ImGui::ColorConvertFloat4ToU32(ImVec4(col.x, col.y, col.z, col.w * alphaScale));
}

static void DrawShieldLogo(const ImVec2& origin, float size)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cx = origin.x + size * 0.5f;
    const float top = origin.y + size * 0.08f;
    const float bottom = origin.y + size * 0.94f;
    const float hw = size * 0.40f;

    ImVec2 pts[6] = {
        ImVec2(cx, top),
        ImVec2(cx + hw, origin.y + size * 0.24f),
        ImVec2(cx + hw * 0.92f, origin.y + size * 0.58f),
        ImVec2(cx, bottom),
        ImVec2(cx - hw * 0.92f, origin.y + size * 0.58f),
        ImVec2(cx - hw, origin.y + size * 0.24f),
    };

    dl->AddConvexPolyFilled(pts, 6, ToU32(Theme::Accent, 0.22f));
    dl->AddPolyline(pts, 6, ToU32(Theme::AccentHover, 0.95f), ImDrawFlags_Closed, 1.8f);

    // Subtle keyhole / lock center dot
    dl->AddCircleFilled(ImVec2(cx, origin.y + size * 0.45f), size * 0.095f, ToU32(Theme::TextPrimary, 0.95f));
    dl->AddRectFilled(
        ImVec2(cx - size * 0.048f, origin.y + size * 0.47f),
        ImVec2(cx + size * 0.048f, origin.y + size * 0.65f),
        ToU32(Theme::TextPrimary, 0.95f),
        2.0f);
}

static void DrawStatusPill(ImDrawList* dl, const ImVec2& pos, const char* text, const ImVec4& accent, float height = 22.0f)
{
    ImFont* font = g_FontSmall ? g_FontSmall : ImGui::GetFont();
    float fontSize = font ? font->LegacySize : ImGui::GetFontSize();
    ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);

    const float padX = 10.0f;
    const float dotR = 3.2f;
    const float dotGap = 6.0f;
    const float width = padX + dotR * 2.0f + dotGap + textSize.x + padX;
    const float rounding = height * 0.5f;

    ImVec2 pMax(pos.x + width, pos.y + height);
    dl->AddRectFilled(pos, pMax, ToU32(accent, 0.14f), rounding);
    dl->AddRect(pos, pMax, ToU32(accent, 0.38f), rounding, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(pos.x + padX + dotR, pos.y + height * 0.5f), dotR, ToU32(accent, 1.0f));
    dl->AddText(font, fontSize, ImVec2(pos.x + padX + dotR * 2.0f + dotGap, pos.y + (height - textSize.y) * 0.5f), ToU32(accent, 1.0f), text);
}

static std::string VolumeDisplayName(const SENTRYONE_VOLUME_INFO& vol)
{
    std::string name = WideToUtf8(vol.MountPoint);
    if (!name.empty() && name.back() != '\\' && name.back() != '/')
        name += "\\";
    return name;
}

static std::string VolumeShortLetter(const SENTRYONE_VOLUME_INFO& vol)
{
    WCHAR colon[3] = {};
    if (SentryClient::NormalizeDriveColon(vol.MountPoint, colon))
        return WideToUtf8(colon);
    return "VOL";
}

static void RenderBrandHeader(const char* subtitle, bool showDriverPill)
{
    ImVec2 cursor = ImGui::GetCursorScreenPos();
    const float logoSize = 30.0f;
    if (g_AppIconSrv)
    {
        ImGui::GetWindowDrawList()->AddImage(
            (ImTextureID)(intptr_t)g_AppIconSrv,
            ImVec2(cursor.x, cursor.y + 5.0f),
            ImVec2(cursor.x + logoSize, cursor.y + 5.0f + logoSize));
    }
    else
    {
        DrawShieldLogo(ImVec2(cursor.x, cursor.y + 4.0f), logoSize);
    }

    ImGui::SetCursorScreenPos(ImVec2(cursor.x + logoSize + 10.0f, cursor.y));
    if (g_FontTitle) ImGui::PushFont(g_FontTitle);
    ImGui::TextColored(Theme::TextPrimary, "SentryOne");
    if (g_FontTitle) ImGui::PopFont();

    if (showDriverPill)
    {
        ImGui::SameLine(0.0f, 10.0f);
        ImVec2 pillPos = ImGui::GetCursorScreenPos();
        pillPos.y += 2.0f;
        const char* pillText = "Offline";
        ImVec4 pillCol = Theme::Danger;
        if (g_App.DriverStatus == DriverInstallStatus::Connected)
        {
            pillText = "Driver Active";
            pillCol = Theme::Success;
        }
        else if (g_App.DriverStatus == DriverInstallStatus::InstalledNeedsReboot)
        {
            pillText = "Reboot Required";
            pillCol = Theme::Warning;
        }
        DrawStatusPill(ImGui::GetWindowDrawList(), pillPos, pillText, pillCol, 22.0f);
    }

    ImGui::SetCursorScreenPos(ImVec2(cursor.x + logoSize + 10.0f, cursor.y + 23.0f));
    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
    ImGui::TextColored(Theme::TextMuted, "%s", subtitle);
    if (g_FontSmall) ImGui::PopFont();
}

static void RenderVolumeSubtitle()
{
    std::string meta = VolumeDisplayName(g_App.TargetVolume);
    if (!g_App.TargetLabel.empty())
        meta = WideToUtf8(g_App.TargetLabel) + "  \xE2\x80\xA2  " + meta;
    if (!g_App.TargetFs.empty())
        meta += "  \xE2\x80\xA2  " + WideToUtf8(g_App.TargetFs);
    if (g_App.TargetSizeBytes > 0)
        meta += "  \xE2\x80\xA2  " + FormatBytes(g_App.TargetSizeBytes);

    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
    ImGui::TextColored(Theme::TextSecondary, "%s", meta.c_str());
    if (g_FontSmall) ImGui::PopFont();
}

static void RenderStatusLine(float width)
{
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    ImVec4 accent = Theme::Neutral;
    const char* msg = "Hardware-backed CNG AES-256-XTS kernel encryption";
    bool isBanner = !g_App.StatusMessage.empty();
    if (isBanner)
    {
        msg = g_App.StatusMessage.c_str();
        accent = g_App.StatusIsError
            ? Theme::Danger
            : (g_App.StatusIsSuccess ? Theme::Success : Theme::Warning);
    }

    ImFont* font = g_FontSmall ? g_FontSmall : ImGui::GetFont();
    float fontSize = font ? font->LegacySize : ImGui::GetFontSize();
    float wrapW = width - (isBanner ? 26.0f : 0.0f);
    ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, wrapW, msg);
    float barH = (isBanner ? textSize.y + 14.0f : textSize.y + 4.0f);
    if (isBanner && barH < 30.0f) barH = 30.0f;

    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (isBanner)
    {
        dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + barH), ToU32(accent, 0.11f), 7.0f);
        dl->AddRect(pos, ImVec2(pos.x + width, pos.y + barH), ToU32(accent, 0.30f), 7.0f, 0, 1.0f);
        dl->AddRectFilled(ImVec2(pos.x + 1.0f, pos.y + 5.0f), ImVec2(pos.x + 4.0f, pos.y + barH - 5.0f), ToU32(accent, 0.95f), 2.0f);
        dl->AddText(font, fontSize, ImVec2(pos.x + 14.0f, pos.y + (barH - textSize.y) * 0.5f), ToU32(accent, 1.0f), msg, nullptr, wrapW);
    }
    else
    {
        dl->AddText(font, fontSize, ImVec2(pos.x, pos.y + 2.0f), ToU32(Theme::TextMuted, 1.0f), msg);
    }
    ImGui::Dummy(ImVec2(width, barH));
}

static void SwitchToVolumeMode(AppMode mode, const SENTRYONE_VOLUME_INFO& vol)
{
    ScrubPasswords();
    ScrubRecoveryKey();
    g_App.Mode = mode;
    g_App.TargetVolume = vol;
    g_App.TargetArg = vol.MountPoint[0] ? vol.MountPoint : vol.DeviceName;
    g_App.HasTargetVolume = true;
    g_App.UnprotectConfirmed = false;
    g_App.UseRecoveryUnlock = false;
    g_App.PromptPassphraseReset = false;
    ZeroMemory(&g_App.RecoveredVolume, sizeof(g_App.RecoveredVolume));
    g_App.ShowPassword = false;
    g_App.StatusMessage.clear();
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    if (mode == AppMode::Protect)
    {
        g_App.EnableRecoveryKey = true;
        if (!GenerateRecoveryKey())
        {
            g_App.StatusMessage = "Failed to generate a random recovery key via CNG.";
            g_App.StatusIsError = true;
            g_App.EnableRecoveryKey = false;
        }
    }
    RefreshTargetMetadata();
}

static bool RenderVolumeRow(const SENTRYONE_VOLUME_INFO& vol, const AppState::VolumeMeta& volMeta, float rowWidth)
{
    bool listMutated = false;
    const float rowHeight = 64.0f;
    ImGui::PushID((int)vol.VolumeId);

    bool isSysDrive = SentryClient::IsSystemDrive(vol.MountPoint);
    ImVec4 stateCol = Theme::Neutral;
    const char* stateLabel = "Unprotected";
    if (isSysDrive && vol.State == SentryOneStateUnprotected)
    {
        stateCol = Theme::Neutral;
        stateLabel = "System";
    }
    else if (vol.State == SentryOneStateProtectedLocked)
    {
        stateCol = Theme::Warning;
        stateLabel = "Locked";
    }
    else if (vol.State == SentryOneStateProtectedUnlocked)
    {
        stateCol = Theme::Success;
        stateLabel = "Unlocked";
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgSurface);
    ImGui::PushStyleColor(ImGuiCol_Border, Theme::BorderSubtle);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 9.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));

    if (ImGui::BeginChild("##VolRow", ImVec2(rowWidth, rowHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 rowStart = ImGui::GetCursorScreenPos();
        float innerW = ImGui::GetContentRegionAvail().x;
        float innerH = ImGui::GetContentRegionAvail().y;

        const float rightAreaW = (vol.State == SentryOneStateProtectedUnlocked)
            ? (vol.SupportsPassphraseReset ? 270.0f : 188.0f)
            : 108.0f;

        // Volume icon tile (Windows Shell icon with subtle state badge dot)
        const float tileSize = 44.0f;
        ImVec2 tilePos(rowStart.x, rowStart.y + (innerH - tileSize) * 0.5f);
        ImVec2 tileMax(tilePos.x + tileSize, tilePos.y + tileSize);
        dl->AddRectFilled(tilePos, tileMax, ToU32(stateCol, 0.10f), 8.0f);
        dl->AddRect(tilePos, tileMax, ToU32(stateCol, 0.30f), 8.0f, 0, 1.0f);

        if (volMeta.IconSrv)
        {
            const float iconSize = 32.0f;
            ImVec2 iMin(tilePos.x + (tileSize - iconSize) * 0.5f, tilePos.y + (tileSize - iconSize) * 0.5f);
            ImVec2 iMax(iMin.x + iconSize, iMin.y + iconSize);
            dl->AddImage((ImTextureID)(intptr_t)volMeta.IconSrv, iMin, iMax);

            if (vol.State == SentryOneStateProtectedLocked || vol.State == SentryOneStateProtectedUnlocked)
            {
                ImVec2 badgeCenter(tileMax.x - 5.0f, tileMax.y - 5.0f);
                dl->AddCircleFilled(badgeCenter, 6.2f, ToU32(Theme::BgSurface, 1.0f));
                dl->AddCircleFilled(badgeCenter, 4.4f, ToU32(stateCol, 1.0f));
            }
        }
        else
        {
            std::string shortLetter = VolumeShortLetter(vol);
            ImFont* titleFont = g_FontBody ? g_FontBody : ImGui::GetFont();
            float titleFontSize = titleFont ? titleFont->LegacySize : ImGui::GetFontSize();
            ImVec2 lSize = titleFont->CalcTextSizeA(titleFontSize, FLT_MAX, 0.0f, shortLetter.c_str());
            dl->AddText(
                titleFont, titleFontSize,
                ImVec2(tilePos.x + (tileSize - lSize.x) * 0.5f, tilePos.y + (tileSize - lSize.y) * 0.5f),
                ToU32(Theme::TextPrimary, 1.0f), shortLetter.c_str());
        }

        ImFont* titleFont = g_FontBody ? g_FontBody : ImGui::GetFont();
        float titleFontSize = titleFont ? titleFont->LegacySize : ImGui::GetFontSize();

        // Primary title + status pill (clipped before right-aligned action buttons)
        float textX = tileMax.x + 14.0f;
        float textClipRight = rowStart.x + innerW - rightAreaW;
        std::string displayTitle = volMeta.Label.empty()
            ? ("Local Volume (" + VolumeDisplayName(vol) + ")")
            : (WideToUtf8(volMeta.Label) + "  (" + VolumeDisplayName(vol) + ")");

        ImFont* smallFont = g_FontSmall ? g_FontSmall : ImGui::GetFont();
        float smallFontSize = smallFont ? smallFont->LegacySize : ImGui::GetFontSize();
        float pillW = 20.0f + 6.4f + 6.0f + smallFont->CalcTextSizeA(smallFontSize, FLT_MAX, 0.0f, stateLabel).x;
        float maxTitleW = (textClipRight - textX) - pillW - 14.0f;
        if (maxTitleW < 60.0f) maxTitleW = 60.0f;

        ImVec2 titleSz = titleFont->CalcTextSizeA(titleFontSize, FLT_MAX, 0.0f, displayTitle.c_str());
        if (titleSz.x > maxTitleW)
        {
            displayTitle = VolumeDisplayName(vol);
            titleSz = titleFont->CalcTextSizeA(titleFontSize, FLT_MAX, 0.0f, displayTitle.c_str());
        }

        dl->PushClipRect(ImVec2(textX, rowStart.y - 2.0f), ImVec2(textClipRight, rowStart.y + innerH + 2.0f), true);
        dl->AddText(titleFont, titleFontSize, ImVec2(textX, rowStart.y + 1.0f), ToU32(Theme::TextPrimary, 1.0f), displayTitle.c_str());
        DrawStatusPill(dl, ImVec2(textX + titleSz.x + 10.0f, rowStart.y + 0.0f), stateLabel, stateCol, 20.0f);

        // Metadata line
        std::string meta;
        if (!volMeta.Fs.empty())
            meta += WideToUtf8(volMeta.Fs);
        if (volMeta.SizeBytes > 0)
        {
            if (!meta.empty()) meta += "  \xE2\x80\xA2  ";
            meta += FormatBytes(volMeta.SizeBytes);
        }
        if (meta.empty())
            meta = (vol.State == SentryOneStateProtectedLocked) ? "Encrypted volume - unlock to access" : "Block volume";

        dl->AddText(smallFont, smallFontSize, ImVec2(textX, rowStart.y + 24.0f), ToU32(Theme::TextMuted, 1.0f), meta.c_str());
        dl->PopClipRect();

        // Right-aligned uniform buttons
        const float btnH = 30.0f;
        const float btnY = (innerH - btnH) * 0.5f;
        if (vol.State == SentryOneStateUnprotected)
        {
            const float btnW = 92.0f;
            ImGui::SetCursorPos(ImVec2(14.0f + innerW - btnW, 10.0f + btnY));
            ImGui::BeginDisabled(isSysDrive);
            if (StyledButton(isSysDrive ? "System" : "Protect", isSysDrive ? ButtonVariant::Ghost : ButtonVariant::Primary, ImVec2(btnW, btnH)))
                SwitchToVolumeMode(AppMode::Protect, vol);
            ImGui::EndDisabled();
        }
        else if (vol.State == SentryOneStateProtectedLocked)
        {
            const float btnW = 92.0f;
            ImGui::SetCursorPos(ImVec2(14.0f + innerW - btnW, 10.0f + btnY));
            if (StyledButton("Unlock", ButtonVariant::Primary, ImVec2(btnW, btnH)))
                SwitchToVolumeMode(AppMode::Unlock, vol);
        }
        else
        {
            const float gap = 8.0f;
            if (vol.SupportsPassphraseReset)
            {
                const float passW = 86.0f;
                const float lockW = 64.0f;
                const float unprotW = 92.0f;
                ImGui::SetCursorPos(ImVec2(14.0f + innerW - (passW + gap + lockW + gap + unprotW), 10.0f + btnY));
                if (StyledButton("Password", ButtonVariant::Ghost, ImVec2(passW, btnH)))
                    SwitchToVolumeMode(AppMode::ChangePassword, vol);
                ImGui::SameLine(0.0f, gap);
                ImGui::BeginDisabled(isSysDrive);
                if (StyledButton("Lock", ButtonVariant::Secondary, ImVec2(lockW, btnH)))
                {
                    ExecuteLockVolume(vol);
                    listMutated = true;
                }
                ImGui::EndDisabled();
                ImGui::SameLine(0.0f, gap);
                if (StyledButton("Unprotect", ButtonVariant::DangerOutline, ImVec2(unprotW, btnH)))
                    SwitchToVolumeMode(AppMode::Unprotect, vol);
            }
            else
            {
                const float lockW = 72.0f;
                const float unprotW = 96.0f;
                ImGui::SetCursorPos(ImVec2(14.0f + innerW - (lockW + gap + unprotW), 10.0f + btnY));
                ImGui::BeginDisabled(isSysDrive);
                if (StyledButton("Lock", ButtonVariant::Secondary, ImVec2(lockW, btnH)))
                {
                    ExecuteLockVolume(vol);
                    listMutated = true;
                }
                ImGui::EndDisabled();
                ImGui::SameLine(0.0f, gap);
                if (StyledButton("Unprotect", ButtonVariant::DangerOutline, ImVec2(unprotW, btnH)))
                    SwitchToVolumeMode(AppMode::Unprotect, vol);
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    ImGui::PopID();
    return listMutated;
}

static void RenderManagerCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgCard);
    ImGui::PushStyleColor(ImGuiCol_Border, Theme::Border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));

    if (ImGui::BeginChild("##ManagerCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
    {
        float contentW = ImGui::GetContentRegionAvail().x;
        ImVec2 topPos = ImGui::GetCursorPos();

        RenderBrandHeader("AES-256-XTS Volume Encryption", true);

        // Top-right header actions: Refresh + Advanced
        const float refreshW = 84.0f;
        const float advW = 96.0f;
        const float btnGap = 8.0f;
        const float btnH = 30.0f;
        ImGui::SetCursorPos(ImVec2(topPos.x + contentW - (refreshW + btnGap + advW), topPos.y + 5.0f));
        if (StyledButton("Refresh", ButtonVariant::Ghost, ImVec2(refreshW, btnH)))
            RefreshVolumes();
        ImGui::SameLine(0.0f, btnGap);
        if (StyledButton("Advanced", ButtonVariant::Secondary, ImVec2(advW, btnH)))
        {
            g_App.Mode = AppMode::Advanced;
            g_App.StatusMessage.clear();
        }

        ImGui::SetCursorPos(ImVec2(topPos.x, topPos.y + 50.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 8.0f));

        // Reserve bottom space for status bar
        float listHeight = ImGui::GetContentRegionAvail().y - 44.0f;
        if (listHeight < 120.0f) listHeight = 120.0f;

        if (!g_App.DriverConnected)
        {
            ImGui::BeginChild("##DriverNoticeArea", ImVec2(contentW, listHeight), ImGuiChildFlags_None);
            ImVec4 noticeAccent = (g_App.DriverStatus == DriverInstallStatus::InstalledNeedsReboot)
                ? Theme::Warning
                : Theme::Danger;

            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(noticeAccent.x, noticeAccent.y, noticeAccent.z, 0.08f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(noticeAccent.x, noticeAccent.y, noticeAccent.z, 0.30f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 9.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));

            if (ImGui::BeginChild("##DriverBanner", ImVec2(contentW, 130.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
            {
                if (g_App.DriverStatus == DriverInstallStatus::InstalledNeedsReboot)
                {
                    ImGui::TextColored(Theme::Warning, "Restart Required to Activate SentryDrv");
                    ImGui::Dummy(ImVec2(0.0f, 4.0f));
                    ImGui::PushTextWrapPos(0.0f);
                    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                    ImGui::TextColored(Theme::TextSecondary,
                        "SentryDrv is installed and registered in Volume UpperFilters, but Windows must be restarted before volumes can be managed.");
                    if (g_FontSmall) ImGui::PopFont();
                    ImGui::PopTextWrapPos();
                }
                else
                {
                    ImGui::TextColored(Theme::Danger, "SentryDrv Kernel Driver Not Active");
                    ImGui::Dummy(ImVec2(0.0f, 4.0f));
                    ImGui::PushTextWrapPos(0.0f);
                    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                    ImGui::TextColored(Theme::TextSecondary, "%s",
                        SentryClient::FormatWin32Error(g_App.LastDriverError).c_str());
                    if (g_FontSmall) ImGui::PopFont();
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0.0f, 10.0f));
                    if (StyledButton("Install SentryDrv (INF)", ButtonVariant::Primary, ImVec2(190.0f, 34.0f)))
                        InstallDriverViaInf(g_MainHwnd, false);
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            ImGui::EndChild();
        }
        else if (g_App.Volumes.empty())
        {
            ImGui::BeginChild("##EmptyVolumes", ImVec2(contentW, listHeight), ImGuiChildFlags_None);
            ImGui::Dummy(ImVec2(0.0f, 60.0f));
            ImGui::TextColored(Theme::TextSecondary, "No mounted volumes reported by SentryDrv.");
            ImGui::EndChild();
        }
        else
        {
            if (g_FontSmall) ImGui::PushFont(g_FontSmall);
            ImGui::TextColored(Theme::TextMuted, "VOLUMES (%zu)", g_App.Volumes.size());
            if (g_FontSmall) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0.0f, 2.0f));

            float scrollH = listHeight - 24.0f;
            EnsureVolumeIconsLoaded();
            ImGui::BeginChild("##VolumeListScroll", ImVec2(contentW, scrollH), ImGuiChildFlags_None);
            float rowW = ImGui::GetContentRegionAvail().x;
            for (size_t i = 0; i < g_App.Volumes.size(); i++)
            {
                static const AppState::VolumeMeta kEmptyMeta;
                const auto& volMeta = (i < g_App.VolumeMetas.size()) ? g_App.VolumeMetas[i] : kEmptyMeta;
                if (RenderVolumeRow(g_App.Volumes[i], volMeta, rowW))
                    break;
            }
            ImGui::EndChild();
        }

        RenderStatusLine(contentW);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderAdvancedCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgCard);
    ImGui::PushStyleColor(ImGuiCol_Border, Theme::Border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));

    if (ImGui::BeginChild("##AdvancedCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
    {
        float contentW = ImGui::GetContentRegionAvail().x;
        ImVec2 topPos = ImGui::GetCursorPos();

        RenderBrandHeader("Advanced Settings & Diagnostics", false);

        // Top-right back button
        const float backW = 104.0f;
        ImGui::SetCursorPos(ImVec2(topPos.x + contentW - backW, topPos.y + 5.0f));
        if (StyledButton("Volumes", ButtonVariant::Secondary, ImVec2(backW, 30.0f)))
        {
            g_App.Mode = AppMode::Manager;
            g_App.StatusMessage.clear();
            RefreshVolumes();
        }

        ImGui::SetCursorPos(ImVec2(topPos.x, topPos.y + 50.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 8.0f));

        float bodyH = ImGui::GetContentRegionAvail().y - 44.0f;
        if (bodyH < 140.0f) bodyH = 140.0f;

        ImGui::BeginChild("##AdvancedScroll", ImVec2(contentW, bodyH), ImGuiChildFlags_None);
        float innerW = ImGui::GetContentRegionAvail().x;

        // Section 1: Kernel Driver
        ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgSurface);
        ImGui::PushStyleColor(ImGuiCol_Border, Theme::BorderSubtle);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 9.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));

        if (ImGui::BeginChild("##AdvDriverSection", ImVec2(innerW, 80.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        {
            float secW = ImGui::GetContentRegionAvail().x;
            ImVec2 secTop = ImGui::GetCursorPos();

            ImGui::TextColored(Theme::TextPrimary, "Kernel Driver (SentryDrv)");
            ImGui::SetCursorPos(ImVec2(secTop.x, secTop.y + 24.0f));
            if (g_FontSmall) ImGui::PushFont(g_FontSmall);
            const char* drvDesc = "Status: Not installed";
            ImVec4 drvCol = Theme::Danger;
            if (g_App.DriverStatus == DriverInstallStatus::Connected)
            {
                drvDesc = "Status: Active and connected";
                drvCol = Theme::Success;
            }
            else if (g_App.DriverStatus == DriverInstallStatus::InstalledNeedsReboot)
            {
                drvDesc = "Status: Installed (restart Windows to load)";
                drvCol = Theme::Warning;
            }
            ImGui::TextColored(drvCol, "%s", drvDesc);
            if (g_FontSmall) ImGui::PopFont();

            const float btnW = 148.0f;
            const float btnH = 32.0f;
            ImGui::SetCursorPos(ImVec2(secTop.x + secW - btnW, secTop.y + 10.0f));
            if (g_App.DriverStatus == DriverInstallStatus::NotInstalled)
            {
                if (StyledButton("Install Driver", ButtonVariant::Primary, ImVec2(btnW, btnH)))
                    InstallDriverViaInf(g_MainHwnd, false);
            }
            else
            {
                if (StyledButton("Reinstall Driver", ButtonVariant::Secondary, ImVec2(btnW, btnH)))
                    InstallDriverViaInf(g_MainHwnd, true);
            }
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0.0f, 8.0f));

        // Section 2: Windows Explorer Integration
        if (ImGui::BeginChild("##AdvShellSection", ImVec2(innerW, 128.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        {
            ImGui::TextColored(Theme::TextPrimary, "File Explorer Integration");
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            ImGui::PushTextWrapPos(0.0f);
            if (g_FontSmall) ImGui::PushFont(g_FontSmall);
            ImGui::TextColored(Theme::TextMuted,
                "Context menu actions, padlock icon overlays, and double-click unlock.");
            if (g_FontSmall) ImGui::PopFont();
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0.0f, 10.0f));

            if (StyledButton("Install Explorer Integration", ButtonVariant::Primary, ImVec2(224.0f, 34.0f)))
                RegisterShellExtension(true);
            ImGui::SameLine(0.0f, 10.0f);
            if (StyledButton("Uninstall Integration", ButtonVariant::DangerOutline, ImVec2(184.0f, 34.0f)))
                RegisterShellExtension(false);
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0.0f, 8.0f));

        // Section 3: Diagnostics & Crypto Log
        float logCardH = g_App.ShowDebugPane ? 198.0f : 74.0f;
        if (ImGui::BeginChild("##AdvLogSection", ImVec2(innerW, logCardH), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        {
            float secW = ImGui::GetContentRegionAvail().x;
            ImVec2 secTop = ImGui::GetCursorPos();

            ImGui::TextColored(Theme::TextPrimary, "Diagnostics & Crypto Log");
            if (g_FontSmall) ImGui::PushFont(g_FontSmall);
            ImGui::TextColored(Theme::TextMuted, "%zu log event(s) captured this session", g_App.DebugLogs.size());
            if (g_FontSmall) ImGui::PopFont();

            const float toggleW = 98.0f;
            const float clearW = 82.0f;
            const float gap = 8.0f;
            if (g_App.ShowDebugPane)
            {
                ImGui::SetCursorPos(ImVec2(secTop.x + secW - (clearW + gap + toggleW), secTop.y + 6.0f));
                if (StyledButton("Clear", ButtonVariant::Ghost, ImVec2(clearW, 30.0f)))
                    g_App.DebugLogs.clear();
                ImGui::SameLine(0.0f, gap);
                if (StyledButton("Hide Log", ButtonVariant::Secondary, ImVec2(toggleW, 30.0f)))
                    g_App.ShowDebugPane = false;
            }
            else
            {
                ImGui::SetCursorPos(ImVec2(secTop.x + secW - toggleW, secTop.y + 6.0f));
                if (StyledButton("Show Log", ButtonVariant::Secondary, ImVec2(toggleW, 30.0f)))
                    g_App.ShowDebugPane = true;
            }

            if (g_App.ShowDebugPane)
            {
                ImGui::SetCursorPos(ImVec2(secTop.x, secTop.y + 46.0f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgLog);
                ImGui::PushStyleColor(ImGuiCol_Border, Theme::BorderInput);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));

                if (ImGui::BeginChild("##LogScrollRegion", ImVec2(secW, 126.0f), ImGuiChildFlags_Borders))
                {
                    if (g_FontMono) ImGui::PushFont(g_FontMono);
                    for (const auto& entry : g_App.DebugLogs)
                    {
                        if (entry.find("[WARN]") != std::string::npos || entry.find("[ERR]") != std::string::npos)
                            ImGui::TextColored(ImVec4(0.96f, 0.55f, 0.35f, 1.00f), "%s", entry.c_str());
                        else if (entry.find("[AUTH]") != std::string::npos)
                            ImGui::TextColored(Theme::Success, "%s", entry.c_str());
                        else if (entry.find("[DRV]") != std::string::npos || entry.find("[SHELL]") != std::string::npos)
                            ImGui::TextColored(ImVec4(0.46f, 0.72f, 0.98f, 1.00f), "%s", entry.c_str());
                        else
                            ImGui::TextColored(Theme::TextSecondary, "%s", entry.c_str());
                    }
                    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
                        ImGui::SetScrollHereY(1.0f);
                    if (g_FontMono) ImGui::PopFont();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);
            }
        }
        ImGui::EndChild();

        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
        ImGui::EndChild();

        RenderStatusLine(contentW);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderActionCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgCard);
    ImGui::PushStyleColor(ImGuiCol_Border, Theme::Border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28.0f, 22.0f));

    if (ImGui::BeginChild("##AuthCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
    {
        float contentW = ImGui::GetContentRegionAvail().x;
        ImVec2 topPos = ImGui::GetCursorPos();

        RenderBrandHeader("AES-256-XTS Volume Operation", false);

        // Top-right button to open full Manager
        const float volsW = 94.0f;
        ImGui::SetCursorPos(ImVec2(topPos.x + contentW - volsW, topPos.y + 5.0f));
        ImGui::BeginDisabled(g_App.MigrationRunning.load());
        if (StyledButton("Volumes", ButtonVariant::Ghost, ImVec2(volsW, 30.0f)))
        {
            ScrubPasswords();
            ScrubRecoveryKey();
            g_App.Mode = AppMode::Manager;
            g_App.StatusMessage.clear();
            RefreshVolumes();
        }
        ImGui::EndDisabled();

        ImGui::SetCursorPos(ImVec2(topPos.x, topPos.y + 50.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 10.0f));

        if (!g_App.HasTargetVolume)
        {
            ImGui::TextColored(Theme::Danger, "Target volume not found.");
            if (g_FontSmall) ImGui::PushFont(g_FontSmall);
            ImGui::TextColored(Theme::TextSecondary, "Check that the drive is attached and SentryDrv is active.");
            if (g_FontSmall) ImGui::PopFont();
            ImGui::Dummy(ImVec2(0.0f, 12.0f));
            if (StyledButton("Open Volume Manager", ButtonVariant::Secondary, ImVec2(contentW, 38.0f)))
            {
                g_App.Mode = AppMode::Manager;
                g_App.StatusMessage.clear();
                RefreshVolumes();
            }
            ImGui::Dummy(ImVec2(0.0f, 6.0f));
            RenderStatusLine(contentW);
        }
        else
        {
            std::string volTitle = VolumeDisplayName(g_App.TargetVolume);
            const float toggleW = 68.0f;
            const float spacing = 8.0f;

            if (g_App.Mode == AppMode::Unlock)
            {
                if (g_FontTitle) ImGui::PushFont(g_FontTitle);
                ImGui::TextColored(Theme::TextPrimary, "Unlock Drive %s", volTitle.c_str());
                if (g_FontTitle) ImGui::PopFont();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 14.0f));

                if (g_App.TargetVolume.State != SentryOneStateProtectedLocked)
                {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(Theme::Warning,
                        "This drive is not currently locked by SentryOne (%s).",
                        SentryClient::StateToLabel(g_App.TargetVolume.State));
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0.0f, 12.0f));
                    if (StyledButton("Open Drive in Explorer", ButtonVariant::Primary, ImVec2(contentW, 38.0f)))
                    {
                        SentryClient::OpenDriveInExplorer(g_App.TargetVolume.MountPoint);
                        if (g_App.LaunchedFromCli) g_App.ShouldQuit = true;
                    }
                }
                else
                {
                    PushInputStyle();
                    ImGui::SetNextItemWidth(contentW - toggleW - spacing);
                    ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue;
                    if (!g_App.ShowPassword) flags |= ImGuiInputTextFlags_Password;
                    bool submitted = ImGui::InputTextWithHint("##PassInput", "Enter volume passphrase...",
                        g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                    PopInputStyle();

                    ImGui::SameLine(0.0f, spacing);
                    if (StyledButton(g_App.ShowPassword ? "Hide" : "Show", ButtonVariant::Secondary, ImVec2(toggleW, 36.0f)))
                        g_App.ShowPassword = !g_App.ShowPassword;

                    ImGui::Dummy(ImVec2(0.0f, 12.0f));
                    if (StyledButton("Unlock Drive", ButtonVariant::Primary, ImVec2(contentW, 38.0f)) || submitted)
                    {
                        size_t len = std::strlen(g_App.Password);
                        if (len == 0)
                        {
                            g_App.StatusMessage = "Passphrase cannot be empty.";
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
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
                }
            }
            else if (g_App.Mode == AppMode::Protect)
            {
                if (g_FontTitle) ImGui::PushFont(g_FontTitle);
                ImGui::TextColored(Theme::TextPrimary, "Protect Drive %s", volTitle.c_str());
                if (g_FontTitle) ImGui::PopFont();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 6.0f));

                bool isSysDrive = SentryClient::IsSystemDrive(g_App.TargetVolume.MountPoint);
                bool busy = g_App.MigrationRunning.load();
                if (isSysDrive)
                {
                    ImGui::TextColored(Theme::Danger, "Protecting the Windows system volume is blocked.");
                }
                else
                {
                    ImGui::BeginDisabled(busy);

                    PushInputStyle();
                    ImGui::SetNextItemWidth(contentW - toggleW - spacing);
                    ImGuiInputTextFlags flags = g_App.ShowPassword ? 0 : ImGuiInputTextFlags_Password;
                    ImGui::InputTextWithHint("##ProtectPass", "Choose a strong passphrase...",
                        g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                    PopInputStyle();

                    ImGui::SameLine(0.0f, spacing);
                    if (StyledButton(g_App.ShowPassword ? "Hide" : "Show", ButtonVariant::Secondary, ImVec2(toggleW, 36.0f)))
                        g_App.ShowPassword = !g_App.ShowPassword;

                    PushInputStyle();
                    ImGui::SetNextItemWidth(contentW);
                    ImGui::InputTextWithHint("##ProtectConfirm", "Confirm passphrase...",
                        g_App.ConfirmPassword, IM_ARRAYSIZE(g_App.ConfirmPassword), flags);
                    PopInputStyle();

                    ImGui::Dummy(ImVec2(0.0f, 2.0f));
                    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                    if (ImGui::RadioButton("Encrypt all non-zero data (safe after quick format)", g_App.EncryptAllNonZero))
                        g_App.EncryptAllNonZero = true;
                    if (ImGui::RadioButton("Encrypt used space only (faster for empty drives)", !g_App.EncryptAllNonZero))
                        g_App.EncryptAllNonZero = false;
                    if (g_FontSmall) ImGui::PopFont();

                    ImGui::Dummy(ImVec2(0.0f, 6.0f));
                    ImGui::Separator();
                    ImGui::Dummy(ImVec2(0.0f, 4.0f));

                    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                    ImGui::TextColored(Theme::TextPrimary, "Password Recovery Method");
                    if (ImGui::RadioButton("Recovery Key (recommended - recover if you forget your password)", g_App.EnableRecoveryKey))
                    {
                        g_App.EnableRecoveryKey = true;
                        if (!g_App.HasGeneratedRecoveryKey)
                        {
                            if (!GenerateRecoveryKey())
                            {
                                g_App.StatusMessage = "Failed to generate a random recovery key via CNG.";
                                g_App.StatusIsError = true;
                                g_App.EnableRecoveryKey = false;
                            }
                        }
                    }
                    if (ImGui::RadioButton("None (no recovery - lost password means permanent data loss)", !g_App.EnableRecoveryKey))
                    {
                        g_App.EnableRecoveryKey = false;
                    }
                    if (g_FontSmall) ImGui::PopFont();

                    if (g_App.EnableRecoveryKey)
                    {
                        ImGui::Dummy(ImVec2(0.0f, 2.0f));
                        ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgLog);
                        ImGui::PushStyleColor(ImGuiCol_Border, Theme::BorderInput);
                        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));

                        if (ImGui::BeginChild("##RecoveryKeyBox", ImVec2(contentW, 134.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
                        {
                            float boxW = ImGui::GetContentRegionAvail().x;
                            if (g_FontMono) ImGui::PushFont(g_FontMono);
                            ImGui::TextColored(Theme::AccentHover, "%s", g_App.RecoveryKeyFormatted);
                            if (g_FontMono) ImGui::PopFont();

                            ImGui::Dummy(ImVec2(0.0f, 6.0f));
                            const float gap = 8.0f;
                            const float btnW = (boxW - gap * 2.0f) / 3.0f;
                            if (StyledButton(g_App.RecoveryKeyCopied ? "Copied!" : "Copy Key", ButtonVariant::Secondary, ImVec2(btnW, 28.0f)))
                            {
                                if (CopyTextToClipboard(g_MainHwnd, g_App.RecoveryKeyFormatted))
                                {
                                    g_App.RecoveryKeyCopied = true;
                                    g_App.StatusMessage = "Recovery key copied to clipboard. Store it somewhere safe (not on this drive).";
                                    g_App.StatusIsError = false;
                                    g_App.StatusIsSuccess = true;
                                }
                            }
                            ImGui::SameLine(0.0f, gap);
                            if (StyledButton("Save to File...", ButtonVariant::Secondary, ImVec2(btnW, 28.0f)))
                            {
                                std::string saveErr;
                                if (SaveRecoveryKeyToFile(g_MainHwnd, g_App.TargetVolume, g_App.RecoveryKeyFormatted, saveErr))
                                {
                                    g_App.RecoveryKeySaved = true;
                                    g_App.StatusMessage = "Recovery key saved successfully.";
                                    g_App.StatusIsError = false;
                                    g_App.StatusIsSuccess = true;
                                    AddLog("[AUTH] Recovery key saved to external file.");
                                }
                                else if (!saveErr.empty())
                                {
                                    g_App.StatusMessage = saveErr;
                                    g_App.StatusIsError = true;
                                    g_App.StatusIsSuccess = false;
                                    AddLog("[WARN] " + saveErr);
                                }
                            }
                            ImGui::SameLine(0.0f, gap);
                            if (StyledButton("Regenerate", ButtonVariant::Ghost, ImVec2(btnW, 28.0f)))
                            {
                                if (GenerateRecoveryKey())
                                {
                                    g_App.StatusMessage = "Generated a new recovery key. Remember to save it before encrypting.";
                                    g_App.StatusIsError = false;
                                    g_App.StatusIsSuccess = false;
                                }
                            }
                        }
                        ImGui::EndChild();
                        ImGui::PopStyleVar(2);
                        ImGui::PopStyleColor(2);

                        ImGui::Dummy(ImVec2(0.0f, 2.0f));
                        if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                        ImGui::Checkbox("I have saved this recovery key in a safe place (not on this drive)", &g_App.RecoveryKeySaved);
                        if (g_FontSmall) ImGui::PopFont();
                    }
                    else
                    {
                        ImGui::Dummy(ImVec2(0.0f, 2.0f));
                        ImGui::PushTextWrapPos(0.0f);
                        if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                        ImGui::TextColored(Theme::Warning,
                            "Warning: Without a recovery key, forgetting your passphrase makes all files permanently inaccessible.");
                        if (g_FontSmall) ImGui::PopFont();
                        ImGui::PopTextWrapPos();
                    }

                    bool canProtect = !g_App.EnableRecoveryKey || (g_App.HasGeneratedRecoveryKey && g_App.RecoveryKeySaved);
                    ImGui::Dummy(ImVec2(0.0f, 4.0f));
                    ImGui::BeginDisabled(!canProtect);
                    if (StyledButton(busy ? "Encrypting..." : "Encrypt & Protect Drive", ButtonVariant::Primary, ImVec2(contentW, 38.0f)))
                    {
                        size_t len = std::strlen(g_App.Password);
                        if (len < 4)
                        {
                            g_App.StatusMessage = "Passphrase must be at least 4 characters.";
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                        }
                        else if (std::strcmp(g_App.Password, g_App.ConfirmPassword) != 0)
                        {
                            g_App.StatusMessage = "Passphrases do not match.";
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                        }
                        else
                        {
                            std::string pw(g_App.Password, len);
                            std::array<UCHAR, SENTRYONE_RECOVERY_KEY_SIZE> recKey = {};
                            bool useRec = g_App.EnableRecoveryKey && g_App.HasGeneratedRecoveryKey;
                            if (useRec)
                                memcpy(recKey.data(), g_App.RecoveryKeyRaw, SENTRYONE_RECOVERY_KEY_SIZE);
                            ScrubPasswords();
                            StartProtectMigration(g_App.TargetVolume, std::move(pw), g_App.EncryptAllNonZero, useRec, recKey);
                            SecureZeroMemory(recKey.data(), recKey.size());
                        }
                    }
                    ImGui::EndDisabled();
                    ImGui::EndDisabled();
                }
            }
            else if (g_App.Mode == AppMode::Unprotect)
            {
                if (g_FontTitle) ImGui::PushFont(g_FontTitle);
                ImGui::TextColored(Theme::TextPrimary, "Turn Off Protection on %s", volTitle.c_str());
                if (g_FontTitle) ImGui::PopFont();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(Theme::Warning,
                    "This decrypts the volume in-place, removes the dual AES-256-XTS tail headers, and restores plaintext access.");
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                bool busy = g_App.MigrationRunning.load();
                ImGui::BeginDisabled(busy);
                ImGui::Checkbox("I confirm I want to remove SentryOne encryption", &g_App.UnprotectConfirmed);
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                ImGui::BeginDisabled(!g_App.UnprotectConfirmed);
                if (StyledButton(busy ? "Decrypting..." : "Confirm & Remove Protection", ButtonVariant::Danger, ImVec2(contentW, 38.0f)))
                {
                    StartUnprotectMigration(g_App.TargetVolume);
                }
                ImGui::EndDisabled();
                ImGui::EndDisabled();
            }
            else if (g_App.Mode == AppMode::ChangePassword)
            {
                if (g_FontTitle) ImGui::PushFont(g_FontTitle);
                ImGui::TextColored(Theme::TextPrimary, "Change Password on %s", volTitle.c_str());
                if (g_FontTitle) ImGui::PopFont();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                if (g_App.TargetVolume.State != SentryOneStateProtectedUnlocked)
                {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(Theme::Warning,
                        "Unlock this drive first before changing its passphrase (%s).",
                        SentryClient::StateToLabel(g_App.TargetVolume.State));
                    ImGui::PopTextWrapPos();
                }
                else if (!g_App.TargetVolume.SupportsPassphraseReset)
                {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(Theme::Warning,
                        "This volume uses a legacy header format. Unprotect and re-protect it to enable instant passphrase changes.");
                    ImGui::PopTextWrapPos();
                }
                else
                {
                    ImGui::PushTextWrapPos(0.0f);
                    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                    ImGui::TextColored(Theme::TextSecondary,
                        g_App.TargetVolume.HasRecoveryKey
                            ? "Updates the passphrase instantly without re-encrypting data. Your existing recovery key remains valid."
                            : "Updates the passphrase instantly without re-encrypting data.");
                    if (g_FontSmall) ImGui::PopFont();
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0.0f, 10.0f));

                    ImGuiInputTextFlags flags = g_App.ShowPassword ? 0 : ImGuiInputTextFlags_Password;
                    PushInputStyle();
                    ImGui::SetNextItemWidth(contentW - toggleW - spacing);
                    ImGui::InputTextWithHint("##ChangePassNew", "Enter new passphrase...",
                        g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                    PopInputStyle();

                    ImGui::SameLine(0.0f, spacing);
                    if (StyledButton(g_App.ShowPassword ? "Hide" : "Show", ButtonVariant::Secondary, ImVec2(toggleW, 36.0f)))
                        g_App.ShowPassword = !g_App.ShowPassword;

                    PushInputStyle();
                    ImGui::SetNextItemWidth(contentW);
                    ImGui::InputTextWithHint("##ChangePassConfirm", "Confirm new passphrase...",
                        g_App.ConfirmPassword, IM_ARRAYSIZE(g_App.ConfirmPassword), flags);
                    PopInputStyle();

                    ImGui::Dummy(ImVec2(0.0f, 12.0f));
                    if (StyledButton("Update Passphrase", ButtonVariant::Primary, ImVec2(contentW, 38.0f)))
                    {
                        size_t len = std::strlen(g_App.Password);
                        if (len < 4)
                        {
                            g_App.StatusMessage = "Passphrase must be at least 4 characters.";
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                        }
                        else if (std::strcmp(g_App.Password, g_App.ConfirmPassword) != 0)
                        {
                            g_App.StatusMessage = "Passphrases do not match.";
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                        }
                        else
                        {
                            DWORD err = ERROR_SUCCESS;
                            bool ok = SentryClient::ResetVolumePassphrase(g_App.TargetVolume.VolumeId, g_App.Password, len, &err);
                            ScrubPasswords();
                            if (ok)
                            {
                                RefreshVolumes();
                                g_App.ShowPassword = false;
                                g_App.StatusMessage = "Passphrase changed successfully.";
                                g_App.StatusIsError = false;
                                g_App.StatusIsSuccess = true;
                                AddLog("[AUTH] Volume passphrase changed.");
                                if (g_App.LaunchedFromCli)
                                    g_App.ShouldQuit = true;
                                else
                                    g_App.Mode = AppMode::Manager;
                            }
                            else
                            {
                                g_App.StatusMessage = "Failed to change passphrase: " + SentryClient::FormatWin32Error(err);
                                g_App.StatusIsError = true;
                                g_App.StatusIsSuccess = false;
                                AddLog("[ERR] " + g_App.StatusMessage);
                            }
                        }
                    }
                }
            }
            else if (g_App.Mode == AppMode::Lock)
            {
                if (g_FontTitle) ImGui::PushFont(g_FontTitle);
                ImGui::TextColored(Theme::TextPrimary, "Lock Drive %s", volTitle.c_str());
                if (g_FontTitle) ImGui::PopFont();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 12.0f));

                bool isSysDrive = SentryClient::IsSystemDrive(g_App.TargetVolume.MountPoint);
                if (isSysDrive)
                {
                    ImGui::TextColored(Theme::Danger, "Locking the Windows system volume is blocked.");
                }
                else
                {
                    ImGui::PushTextWrapPos(0.0f);
                    if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                    ImGui::TextColored(Theme::TextSecondary,
                        "Locking dismounts this volume, scrubs its encryption key from kernel memory, and blocks all read/write access until unlocked.");
                    if (g_FontSmall) ImGui::PopFont();
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0.0f, 14.0f));

                    if (StyledButton("Lock Drive Now", ButtonVariant::Primary, ImVec2(contentW, 38.0f)))
                    {
                        if (ExecuteLockVolume(g_App.TargetVolume))
                        {
                            if (g_App.LaunchedFromCli)
                                g_App.ShouldQuit = true;
                            else
                                g_App.Mode = AppMode::Manager;
                        }
                    }
                }
            }

            ImGui::Dummy(ImVec2(0.0f, 6.0f));
            RenderStatusLine(contentW);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void GetDesiredClientSize(AppMode mode, UINT& outW, UINT& outH)
{
    switch (mode)
    {
    case AppMode::Unlock:
        if (g_App.PromptPassphraseReset)
        {
            outW = 470;
            outH = g_App.StatusMessage.empty() ? 310 : 352;
        }
        else if (g_App.UseRecoveryUnlock)
        {
            outW = 470;
            outH = g_App.StatusMessage.empty() ? 305 : 348;
        }
        else
        {
            outW = 440;
            bool showRecLink = g_App.HasTargetVolume &&
                               g_App.TargetVolume.State == SentryOneStateProtectedLocked &&
                               g_App.TargetVolume.HasRecoveryKey;
            outH = (showRecLink ? 260 : 222) + (g_App.StatusMessage.empty() ? 0 : 46);
        }
        break;
    case AppMode::Lock:
        outW = 470;
        outH = g_App.StatusMessage.empty() ? 370 : 400;
        break;
    case AppMode::ChangePassword:
        outW = 490;
        outH = g_App.StatusMessage.empty() ? 390 : 424;
        break;
    case AppMode::Unprotect:
        outW = 500;
        outH = g_App.StatusMessage.empty() ? 425 : 455;
        break;
    case AppMode::Protect:
        outW = 560;
        if (g_App.EnableRecoveryKey)
            outH = g_App.StatusMessage.empty() ? 660 : 704;
        else
            outH = g_App.StatusMessage.empty() ? 548 : 592;
        break;
    case AppMode::Manager:
    case AppMode::Advanced:
    default:
        outW = 720;
        outH = 520;
        break;
    }
}

static void SyncWindowSizeForMode()
{
    UINT desiredW = 0, desiredH = 0;
    GetDesiredClientSize(g_App.Mode, desiredW, desiredH);
    if (!g_MainHwnd || (desiredW == g_WinWidth && desiredH == g_WinHeight))
        return;

    RECT curRect = {};
    if (!GetWindowRect(g_MainHwnd, &curRect))
        return;
    int cx = (curRect.left + curRect.right) / 2;
    int cy = (curRect.top + curRect.bottom) / 2;

    DWORD style = (DWORD)GetWindowLongPtrW(g_MainHwnd, GWL_STYLE);
    RECT targetRect = { 0, 0, (LONG)desiredW, (LONG)desiredH };
    AdjustWindowRect(&targetRect, style, FALSE);
    int newW = targetRect.right - targetRect.left;
    int newH = targetRect.bottom - targetRect.top;
    int newX = cx - newW / 2;
    int newY = cy - newH / 2;

    HMONITOR hMon = MonitorFromWindow(g_MainHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(hMon, &mi))
    {
        if (newX < mi.rcWork.left) newX = mi.rcWork.left;
        if (newY < mi.rcWork.top) newY = mi.rcWork.top;
        if (newX + newW > mi.rcWork.right) newX = mi.rcWork.right - newW;
        if (newY + newH > mi.rcWork.bottom) newY = mi.rcWork.bottom - newH;
    }

    g_WinWidth = desiredW;
    g_WinHeight = desiredH;
    SetWindowPos(g_MainHwnd, nullptr, newX, newY, newW, newH, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void RenderAlertBanner(float width, const char* msg, const ImVec4& accent)
{
    ImFont* font = g_FontSmall ? g_FontSmall : ImGui::GetFont();
    float fontSize = font ? font->LegacySize : ImGui::GetFontSize();
    float wrapW = width - 26.0f;
    ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, wrapW, msg);
    float barH = textSize.y + 14.0f;
    if (barH < 30.0f) barH = 30.0f;

    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + barH), ToU32(accent, 0.12f), 7.0f);
    dl->AddRect(pos, ImVec2(pos.x + width, pos.y + barH), ToU32(accent, 0.34f), 7.0f, 0, 1.0f);
    dl->AddRectFilled(ImVec2(pos.x + 1.0f, pos.y + 5.0f), ImVec2(pos.x + 4.0f, pos.y + barH - 5.0f), ToU32(accent, 0.95f), 2.0f);
    dl->AddText(font, fontSize, ImVec2(pos.x + 14.0f, pos.y + (barH - textSize.y) * 0.5f), ToU32(accent, 1.0f), msg, nullptr, wrapW);
    ImGui::Dummy(ImVec2(width, barH));
}

static void RenderUnlockCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Theme::BgCard);
    ImGui::PushStyleColor(ImGuiCol_Border, Theme::Border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 16.0f));

    if (ImGui::BeginChild("##UnlockCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
    {
        float contentW = ImGui::GetContentRegionAvail().x;
        ImVec2 topPos = ImGui::GetCursorPos();

        if (!g_App.HasTargetVolume)
        {
            ImGui::TextColored(Theme::Danger, "Target volume not found.");
            if (!g_App.StatusMessage.empty())
            {
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                RenderAlertBanner(contentW, g_App.StatusMessage.c_str(), Theme::Danger);
            }
            ImGui::Dummy(ImVec2(0.0f, 12.0f));
            if (StyledButton("Open Volume Manager", ButtonVariant::Secondary, ImVec2(contentW, 36.0f)))
            {
                g_App.Mode = AppMode::Manager;
                g_App.StatusMessage.clear();
                RefreshVolumes();
            }
        }
        else
        {
            std::string volTitle = VolumeDisplayName(g_App.TargetVolume);
            ID3D11ShaderResourceView* iconSrv = FindVolumeIcon(g_App.TargetVolume);
            ImVec2 headerScreen = ImGui::GetCursorScreenPos();

            if (iconSrv)
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddImage((ImTextureID)(intptr_t)iconSrv, ImVec2(headerScreen.x, headerScreen.y + 4.0f), ImVec2(headerScreen.x + 32.0f, headerScreen.y + 36.0f));
                ImVec2 badgeCenter(headerScreen.x + 29.0f, headerScreen.y + 33.0f);
                dl->AddCircleFilled(badgeCenter, 5.8f, ToU32(Theme::BgCard, 1.0f));
                dl->AddCircleFilled(badgeCenter, 4.0f, ToU32(Theme::Warning, 1.0f));
            }
            else if (g_AppIconSrv)
            {
                ImGui::GetWindowDrawList()->AddImage(
                    (ImTextureID)(intptr_t)g_AppIconSrv,
                    ImVec2(headerScreen.x, headerScreen.y + 5.0f),
                    ImVec2(headerScreen.x + 30.0f, headerScreen.y + 35.0f));
            }
            else
            {
                DrawShieldLogo(ImVec2(headerScreen.x, headerScreen.y + 6.0f), 28.0f);
            }

            float titleX = topPos.x + 42.0f;
            ImGui::SetCursorPos(ImVec2(titleX, topPos.y));
            if (g_FontTitle) ImGui::PushFont(g_FontTitle);
            if (g_App.PromptPassphraseReset)
                ImGui::TextColored(Theme::TextPrimary, "Set New Passphrase");
            else if (g_App.UseRecoveryUnlock)
                ImGui::TextColored(Theme::TextPrimary, "Recover %s", volTitle.c_str());
            else
                ImGui::TextColored(Theme::TextPrimary, "Unlock %s", volTitle.c_str());
            if (g_FontTitle) ImGui::PopFont();

            ImGui::SetCursorPos(ImVec2(titleX, topPos.y + 23.0f));
            RenderVolumeSubtitle();

            const float volsW = 82.0f;
            ImGui::SetCursorPos(ImVec2(topPos.x + contentW - volsW, topPos.y + 4.0f));
            if (StyledButton("Volumes", ButtonVariant::Ghost, ImVec2(volsW, 28.0f)))
            {
                ScrubPasswords();
                ScrubRecoveryKey();
                g_App.UseRecoveryUnlock = false;
                g_App.PromptPassphraseReset = false;
                g_App.Mode = AppMode::Manager;
                g_App.StatusMessage.clear();
                RefreshVolumes();
            }

            ImGui::SetCursorPos(ImVec2(topPos.x, topPos.y + 50.0f));

            // Show error / status banner AT THE TOP above the input
            if (!g_App.StatusMessage.empty())
            {
                ImVec4 accent = g_App.StatusIsError
                    ? Theme::Danger
                    : (g_App.StatusIsSuccess ? Theme::Success : Theme::Warning);
                RenderAlertBanner(contentW, g_App.StatusMessage.c_str(), accent);
                ImGui::Dummy(ImVec2(0.0f, 8.0f));
            }

            auto finishUnlockNavigation = [&](const SENTRYONE_VOLUME_INFO& unlockedVol) {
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
            };

            if (g_App.PromptPassphraseReset)
            {
                ImGui::PushTextWrapPos(0.0f);
                if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                ImGui::TextColored(Theme::TextSecondary,
                    "This drive is now unlocked. Choose a new passphrase so you can unlock normally next time, or skip for now.");
                if (g_FontSmall) ImGui::PopFont();
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 8.0f));

                const float toggleW = 68.0f;
                const float spacing = 8.0f;
                ImGuiInputTextFlags flags = g_App.ShowPassword ? 0 : ImGuiInputTextFlags_Password;

                PushInputStyle();
                ImGui::SetNextItemWidth(contentW - toggleW - spacing);
                ImGui::InputTextWithHint("##NewPassInput", "Enter new passphrase...",
                    g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                PopInputStyle();

                ImGui::SameLine(0.0f, spacing);
                if (StyledButton(g_App.ShowPassword ? "Hide" : "Show", ButtonVariant::Secondary, ImVec2(toggleW, 36.0f)))
                    g_App.ShowPassword = !g_App.ShowPassword;

                PushInputStyle();
                ImGui::SetNextItemWidth(contentW);
                ImGui::InputTextWithHint("##NewPassConfirm", "Confirm new passphrase...",
                    g_App.ConfirmPassword, IM_ARRAYSIZE(g_App.ConfirmPassword), flags);
                PopInputStyle();

                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                const float gap = 8.0f;
                const float skipW = 110.0f;
                const float saveW = contentW - skipW - gap;
                if (StyledButton("Save New Passphrase", ButtonVariant::Primary, ImVec2(saveW, 38.0f)))
                {
                    size_t len = std::strlen(g_App.Password);
                    if (len < 4)
                    {
                        g_App.StatusMessage = "Passphrase must be at least 4 characters.";
                        g_App.StatusIsError = true;
                        g_App.StatusIsSuccess = false;
                    }
                    else if (std::strcmp(g_App.Password, g_App.ConfirmPassword) != 0)
                    {
                        g_App.StatusMessage = "Passphrases do not match.";
                        g_App.StatusIsError = true;
                        g_App.StatusIsSuccess = false;
                    }
                    else
                    {
                        DWORD err = ERROR_SUCCESS;
                        bool ok = SentryClient::ResetVolumePassphrase(g_App.RecoveredVolume.VolumeId, g_App.Password, len, &err);
                        ScrubPasswords();
                        if (ok)
                        {
                            SENTRYONE_VOLUME_INFO volCopy = g_App.RecoveredVolume;
                            g_App.PromptPassphraseReset = false;
                            g_App.UseRecoveryUnlock = false;
                            g_App.ShowPassword = false;
                            g_App.TargetArg.clear();
                            g_App.HasTargetVolume = false;
                            RefreshVolumes();
                            g_App.StatusMessage = "Passphrase updated successfully.";
                            g_App.StatusIsError = false;
                            g_App.StatusIsSuccess = true;
                            AddLog("[AUTH] Passphrase updated via recovery session.");
                            finishUnlockNavigation(volCopy);
                        }
                        else
                        {
                            g_App.StatusMessage = "Failed to update passphrase: " + SentryClient::FormatWin32Error(err);
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                            AddLog("[ERR] " + g_App.StatusMessage);
                        }
                    }
                }
                ImGui::SameLine(0.0f, gap);
                if (StyledButton(g_App.OpenAfterUnlock ? "Skip & Open" : "Skip", ButtonVariant::Secondary, ImVec2(skipW, 38.0f)))
                {
                    SENTRYONE_VOLUME_INFO volCopy = g_App.RecoveredVolume;
                    ScrubPasswords();
                    g_App.PromptPassphraseReset = false;
                    g_App.UseRecoveryUnlock = false;
                    g_App.ShowPassword = false;
                    g_App.TargetArg.clear();
                    g_App.HasTargetVolume = false;
                    finishUnlockNavigation(volCopy);
                }
            }
            else if (g_App.TargetVolume.State != SentryOneStateProtectedLocked)
            {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(Theme::Warning,
                    "This drive is not currently locked (%s).",
                    SentryClient::StateToLabel(g_App.TargetVolume.State));
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 12.0f));
                if (StyledButton("Open Drive in Explorer", ButtonVariant::Primary, ImVec2(contentW, 38.0f)))
                {
                    SentryClient::OpenDriveInExplorer(g_App.TargetVolume.MountPoint);
                    if (g_App.LaunchedFromCli) g_App.ShouldQuit = true;
                }
            }
            else if (g_App.UseRecoveryUnlock)
            {
                ImGui::PushTextWrapPos(0.0f);
                if (g_FontSmall) ImGui::PushFont(g_FontSmall);
                ImGui::TextColored(Theme::TextSecondary,
                    "Paste or enter the 64-character recovery key saved when this drive was protected. Hyphens and spaces are optional.");
                if (g_FontSmall) ImGui::PopFont();
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 6.0f));

                PushInputStyle();
                if (g_FontMono) ImGui::PushFont(g_FontMono);
                ImGui::InputTextMultiline(
                    "##RecoveryKeyInput",
                    g_App.RecoveryKeyInput,
                    IM_ARRAYSIZE(g_App.RecoveryKeyInput),
                    ImVec2(contentW, 92.0f)
                );
                if (g_FontMono) ImGui::PopFont();
                PopInputStyle();

                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                if (StyledButton("Unlock with Recovery Key", ButtonVariant::Primary, ImVec2(contentW, 38.0f)))
                {
                    UCHAR rawKey[SENTRYONE_RECOVERY_KEY_SIZE] = {};
                    if (!ParseRecoveryKeyHex(g_App.RecoveryKeyInput, rawKey))
                    {
                        g_App.StatusMessage = "Invalid recovery key format. Expected 64 hexadecimal characters (0-9, A-F).";
                        g_App.StatusIsError = true;
                        g_App.StatusIsSuccess = false;
                        AddLog("[WARN] Invalid recovery key format entered.");
                    }
                    else
                    {
                        DWORD err = ERROR_SUCCESS;
                        AddLog("[AUTH] Verifying recovery key inside SentryDrv...");
                        bool ok = SentryClient::UnlockVolumeWithRecovery(g_App.TargetVolume.VolumeId, rawKey, &err);
                        SecureZeroMemory(rawKey, sizeof(rawKey));
                        ScrubRecoveryKey();

                        if (ok)
                        {
                            SENTRYONE_VOLUME_INFO unlockedVol = g_App.TargetVolume;
                            SentryClient::DismountVolume(unlockedVol, nullptr);
                            RefreshVolumes();
                            SentryClient::NotifyShellDriveChanged(unlockedVol.MountPoint);
                            g_App.StatusMessage = "Volume unlocked with recovery key.";
                            g_App.StatusIsError = false;
                            g_App.StatusIsSuccess = true;
                            AddLog("[AUTH] Volume unlocked via recovery key.");

                            if (unlockedVol.SupportsPassphraseReset)
                            {
                                g_App.RecoveredVolume = unlockedVol;
                                g_App.PromptPassphraseReset = true;
                                g_App.UseRecoveryUnlock = false;
                                g_App.ShowPassword = false;
                                ScrubPasswords();
                            }
                            else
                            {
                                g_App.TargetArg.clear();
                                g_App.HasTargetVolume = false;
                                g_App.UseRecoveryUnlock = false;
                                finishUnlockNavigation(unlockedVol);
                            }
                        }
                        else
                        {
                            g_App.StatusMessage = SentryClient::FormatWin32Error(err);
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                            AddLog("[ERR] Recovery unlock failed: " + g_App.StatusMessage);
                        }
                    }
                }

                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                if (StyledButton("Back to Password", ButtonVariant::Ghost, ImVec2(contentW, 28.0f)))
                {
                    ScrubRecoveryKey();
                    g_App.UseRecoveryUnlock = false;
                    g_App.StatusMessage.clear();
                    g_App.StatusIsError = false;
                    g_App.StatusIsSuccess = false;
                }
            }
            else
            {
                const float toggleW = 68.0f;
                const float spacing = 8.0f;

                PushInputStyle();
                ImGui::SetNextItemWidth(contentW - toggleW - spacing);
                ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue;
                if (!g_App.ShowPassword) flags |= ImGuiInputTextFlags_Password;
                bool submitted = ImGui::InputTextWithHint("##PassInput", "Enter volume passphrase...",
                    g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                PopInputStyle();

                ImGui::SameLine(0.0f, spacing);
                if (StyledButton(g_App.ShowPassword ? "Hide" : "Show", ButtonVariant::Secondary, ImVec2(toggleW, 36.0f)))
                    g_App.ShowPassword = !g_App.ShowPassword;

                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                if (StyledButton("Unlock Drive", ButtonVariant::Primary, ImVec2(contentW, 38.0f)) || submitted)
                {
                    size_t len = std::strlen(g_App.Password);
                    if (len == 0)
                    {
                        g_App.StatusMessage = "Passphrase cannot be empty.";
                        g_App.StatusIsError = true;
                        g_App.StatusIsSuccess = false;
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
                            finishUnlockNavigation(unlockedVol);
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

                if (g_App.TargetVolume.HasRecoveryKey)
                {
                    ImGui::Dummy(ImVec2(0.0f, 6.0f));
                    if (StyledButton("Forgot password? Use Recovery Key", ButtonVariant::Ghost, ImVec2(contentW, 28.0f)))
                    {
                        ScrubPasswords();
                        ScrubRecoveryKey();
                        g_App.UseRecoveryUnlock = true;
                        g_App.StatusMessage.clear();
                        g_App.StatusIsError = false;
                        g_App.StatusIsSuccess = false;
                    }
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderSentryWindow()
{
    PollMigrationCompletion();
    SyncWindowSizeForMode();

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

    ImGui::PushStyleColor(ImGuiCol_WindowBg, Theme::BgApp);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    if (ImGui::Begin("##MainBackground", nullptr, bgFlags))
    {
        if (g_App.Mode == AppMode::Unlock)
        {
            float cardW = winW - 28.0f;
            float cardH = winH - 24.0f;
            ImGui::SetCursorPos(ImVec2(14.0f, 12.0f));
            RenderUnlockCard(cardW, cardH);
        }
        else if (g_App.Mode == AppMode::Manager || g_App.Mode == AppMode::Advanced)
        {
            float cardW = winW - 44.0f;
            float cardH = winH - 40.0f;
            if (cardW > 676.0f) cardW = 676.0f;
            if (cardH > 480.0f) cardH = 480.0f;
            ImVec2 cardPos((winW - cardW) * 0.5f, (winH - cardH) * 0.5f);
            ImGui::SetCursorPos(cardPos);
            if (g_App.Mode == AppMode::Manager)
                RenderManagerCard(cardW, cardH);
            else
                RenderAdvancedCard(cardW, cardH);
        }
        else
        {
            float cardW = winW - 36.0f;
            float cardH = winH - 32.0f;
            ImGui::SetCursorPos(ImVec2(18.0f, 16.0f));
            RenderActionCard(cardW, cardH);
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
            g_App.EnableRecoveryKey = true;
            if (!GenerateRecoveryKey())
            {
                g_App.StatusMessage = "Failed to generate a random recovery key via CNG.";
                g_App.StatusIsError = true;
                g_App.EnableRecoveryKey = false;
            }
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
        }
        else if (_wcsicmp(cmd.c_str(), L"--change-password") == 0 && argc >= 3)
        {
            g_App.LaunchedFromCli = true;
            g_App.Mode = AppMode::ChangePassword;
            g_App.TargetArg = argv[2];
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

    HICON hIconBig = (HICON)LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_SENTRY_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    HICON hIconSm = (HICON)LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_SENTRY_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);

    WNDCLASSEXW wc = {
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
        hInstance, hIconBig, nullptr, nullptr, nullptr,
        L"SentryOneGuiClass", hIconSm
    };
    ::RegisterClassExW(&wc);

    GetDesiredClientSize(g_App.Mode, g_WinWidth, g_WinHeight);

    RECT rc = { 0, 0, (LONG)g_WinWidth, (LONG)g_WinHeight };
    DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);
    int winOuterW = rc.right - rc.left;
    int winOuterH = rc.bottom - rc.top;

    RECT workArea = {};
    int posX = CW_USEDEFAULT;
    int posY = CW_USEDEFAULT;
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0))
    {
        posX = workArea.left + ((workArea.right - workArea.left) - winOuterW) / 2;
        posY = workArea.top + ((workArea.bottom - workArea.top) - winOuterH) / 2;
    }

    g_MainHwnd = ::CreateWindowW(
        wc.lpszClassName, L"SentryOne",
        style,
        posX, posY,
        winOuterW, winOuterH,
        nullptr, nullptr, wc.hInstance, nullptr
    );

    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
    DWORD cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));
    COLORREF captionColor = RGB(14, 17, 23);
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));
    COLORREF textColor = RGB(240, 246, 252);
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_TEXT_COLOR, &textColor, sizeof(textColor));

    if (!CreateDeviceD3D(g_MainHwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    if (hIconBig) ::SendMessageW(g_MainHwnd, WM_SETICON, ICON_BIG, (LPARAM)hIconBig);
    if (hIconSm)  ::SendMessageW(g_MainHwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSm);
    LoadAppIconTexture(hInstance);

    ::ShowWindow(g_MainHwnd, nShowCmd);
    ::UpdateWindow(g_MainHwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    g_FontBody = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 16.0f);
    if (!g_FontBody) g_FontBody = io.Fonts->AddFontDefault();

    g_FontTitle = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 20.0f);
    if (!g_FontTitle) g_FontTitle = g_FontBody;

    g_FontSmall = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 13.5f);
    if (!g_FontSmall) g_FontSmall = g_FontBody;

    g_FontMono = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", 13.0f);
    if (!g_FontMono) g_FontMono = g_FontSmall;

    ApplySentryTheme();
    ImGui_ImplWin32_Init(g_MainHwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    float clearColor[4] = { Theme::BgApp.x, Theme::BgApp.y, Theme::BgApp.z, 1.00f };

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
    ScrubRecoveryKey();

    ClearVolumeIcons();
    ClearAppIconTexture();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(g_MainHwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (hIconBig) DestroyIcon(hIconBig);
    if (hIconSm)  DestroyIcon(hIconSm);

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
