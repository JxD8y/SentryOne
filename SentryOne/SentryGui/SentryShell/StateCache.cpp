#include "SentryShell.h"
#include "../DriverClient.h"
#include <shellapi.h>

static SRWLOCK g_CacheLock = SRWLOCK_INIT;
static ULONGLONG g_LastRefreshTick = 0;
static bool g_DriverAvailable = false;
static bool g_DriverAccessDenied = false;
static SENTRYONE_VOLUME_STATE g_DriveStates[26] = {};

static bool ReadSingleRegistryDriveState(WCHAR driveLetter, SENTRYONE_VOLUME_STATE& outState)
{
    outState = SentryOneStateUnprotected;
    if (driveLetter < L'A' || driveLetter > L'Z')
        return false;

    WCHAR name[2] = { driveLetter, L'\0' };
    DWORD value = 0;
    DWORD size = sizeof(value);
    LONG res = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\SentryOne\\VolumeStates",
        name,
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    if (res == ERROR_SUCCESS && value <= SentryOneStateProtectedLocked)
    {
        outState = (SENTRYONE_VOLUME_STATE)value;
        return true;
    }
    return false;
}

static void LoadRegistryDriveStates(SENTRYONE_VOLUME_STATE outStates[26])
{
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne\\VolumeStates", 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return;

    for (int i = 0; i < 26; i++)
    {
        WCHAR name[2] = { (WCHAR)(L'A' + i), L'\0' };
        DWORD value = 0;
        DWORD type = 0;
        DWORD size = sizeof(value);
        LONG res = RegQueryValueExW(hKey, name, nullptr, &type, (LPBYTE)&value, &size);
        if (res == ERROR_SUCCESS && type == REG_DWORD && value <= SentryOneStateProtectedLocked)
        {
            outStates[i] = (SENTRYONE_VOLUME_STATE)value;
        }
    }

    RegCloseKey(hKey);
}

static void RefreshCacheIfNeeded(bool forceRefresh)
{
    ULONGLONG now = GetTickCount64();
    if (!forceRefresh)
    {
        AcquireSRWLockShared(&g_CacheLock);
        ULONGLONG age = now - g_LastRefreshTick;
        ULONGLONG ttl = g_DriverAvailable ? 1000 : 2500;
        bool fresh = (g_LastRefreshTick != 0 && age < ttl);
        ReleaseSRWLockShared(&g_CacheLock);
        if (fresh)
            return;
    }

    AcquireSRWLockExclusive(&g_CacheLock);
    now = GetTickCount64();
    ULONGLONG ttl = g_DriverAvailable ? 1000 : 2500;
    if (forceRefresh || g_LastRefreshTick == 0 || (now - g_LastRefreshTick) >= ttl)
    {
        g_LastRefreshTick = now;
        for (int i = 0; i < 26; i++)
            g_DriveStates[i] = SentryOneStateUnprotected;

        SENTRYONE_QUERY_RESPONSE resp = {};
        DWORD err = ERROR_SUCCESS;
        if (!g_DriverAccessDenied && SentryClient::QueryVolumes(resp, &err))
        {
            g_DriverAvailable = true;
            for (ULONG i = 0; i < resp.Count; i++)
            {
                if (!SentryClient::IsMountedBlockDrive(resp.Volumes[i].MountPoint))
                    continue;
                WCHAR colon[3];
                if (SentryClient::NormalizeDriveColon(resp.Volumes[i].MountPoint, colon))
                {
                    int idx = colon[0] - L'A';
                    if (idx >= 0 && idx < 26)
                        g_DriveStates[idx] = resp.Volumes[i].State;
                }
            }
        }
        else
        {
            // Explorer runs unelevated while SentryDrv control device requires Admin;
            // remember ACCESS_DENIED so we stop issuing doomed CreateFileW calls on every action.
            if (err == ERROR_ACCESS_DENIED)
                g_DriverAccessDenied = true;
            g_DriverAvailable = false;
            LoadRegistryDriveStates(g_DriveStates);
        }
    }
    ReleaseSRWLockExclusive(&g_CacheLock);
}

bool IsDriveRootPath(LPCWSTR path, WCHAR outRoot[4])
{
    if (!path)
        return false;

    size_t len = wcslen(path);
    if (len < 2 || len > 3)
        return false;

    return SentryClient::NormalizeDriveRoot(path, outRoot);
}

static bool ProbeVolumeAccessDenied(LPCWSTR root)
{
    if (!root || SentryClient::IsSystemDrive(root))
        return false;

    DWORD attrs = GetFileAttributesW(root);
    if (attrs == INVALID_FILE_ATTRIBUTES)
    {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    return false;
}

bool GetCachedDriveState(LPCWSTR path, SENTRYONE_VOLUME_STATE& outState, bool forceRefresh)
{
    outState = SentryOneStateUnprotected;

    WCHAR root[4];
    if (!IsDriveRootPath(path, root))
        return false;

    if (!SentryClient::IsMountedBlockDrive(root))
        return false;

    int idx = root[0] - L'A';
    if (idx < 0 || idx >= 26)
        return false;

    RefreshCacheIfNeeded(forceRefresh);

    AcquireSRWLockShared(&g_CacheLock);
    outState = g_DriveStates[idx];
    ReleaseSRWLockShared(&g_CacheLock);
    return true;
}

bool ResolveDriveStateForAction(LPCWSTR path, WCHAR outRoot[4], SENTRYONE_VOLUME_STATE& outState)
{
    outState = SentryOneStateUnprotected;
    if (!IsDriveRootPath(path, outRoot))
        return false;

    if (!SentryClient::IsMountedBlockDrive(outRoot))
        return false;

    int idx = outRoot[0] - L'A';
    if (idx < 0 || idx >= 26)
        return false;

    RefreshCacheIfNeeded(true);

    bool driverLive = false;
    AcquireSRWLockShared(&g_CacheLock);
    outState = g_DriveStates[idx];
    driverLive = g_DriverAvailable;
    ReleaseSRWLockShared(&g_CacheLock);

    // Explorer runs unelevated and cannot query SentryDrv directly. If the
    // registry cache is missing or stale (e.g., before SentryGui has been
    // opened after boot/reboot), detect locked volumes via ACCESS_DENIED.
    if (!driverLive &&
        outState != SentryOneStateProtectedLocked &&
        !SentryClient::IsSystemDrive(outRoot) &&
        ProbeVolumeAccessDenied(outRoot))
    {
        outState = SentryOneStateProtectedLocked;
    }

    return true;
}

bool ResolveDriveStateFast(LPCWSTR path, WCHAR outRoot[4], SENTRYONE_VOLUME_STATE& outState)
{
    outState = SentryOneStateUnprotected;
    if (!IsDriveRootPath(path, outRoot))
        return false;

    if (SentryClient::IsSystemDrive(outRoot))
        return true;

    if (!SentryClient::IsMountedBlockDrive(outRoot))
        return false;

    int idx = outRoot[0] - L'A';
    if (idx < 0 || idx >= 26)
        return false;

    bool accessDenied = false;
    bool driverLive = false;
    AcquireSRWLockShared(&g_CacheLock);
    accessDenied = g_DriverAccessDenied;
    driverLive = g_DriverAvailable;
    if (driverLive)
        outState = g_DriveStates[idx];
    ReleaseSRWLockShared(&g_CacheLock);

    if (accessDenied)
    {
        // Fast path for unelevated Explorer: single registry value read, zero driver syscalls.
        ReadSingleRegistryDriveState(outRoot[0], outState);
    }
    else if (!driverLive)
    {
        // First time only: probe cache (will record g_DriverAccessDenied if unelevated).
        RefreshCacheIfNeeded(false);
        AcquireSRWLockShared(&g_CacheLock);
        outState = g_DriveStates[idx];
        driverLive = g_DriverAvailable;
        ReleaseSRWLockShared(&g_CacheLock);
    }

    if (!driverLive &&
        outState != SentryOneStateProtectedLocked &&
        ProbeVolumeAccessDenied(outRoot))
    {
        outState = SentryOneStateProtectedLocked;
    }

    return true;
}

bool LaunchSentryGui(LPCWSTR arguments, bool elevate)
{
    WCHAR dllPath[MAX_PATH + 1] = {};
    DWORD pathLen = GetModuleFileNameW(g_hModule, dllPath, MAX_PATH);
    if (pathLen == 0 || pathLen >= MAX_PATH)
        return false;

    WCHAR* lastSlash = wcsrchr(dllPath, L'\\');
    if (!lastSlash)
        return false;
    *(lastSlash + 1) = L'\0';

    std::wstring exePath = dllPath;
    exePath += L"SentryGui.exe";

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = elevate ? L"runas" : L"open";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = arguments;
    sei.lpDirectory = dllPath;
    sei.nShow = SW_SHOWNORMAL;

    return ShellExecuteExW(&sei) != FALSE;
}

void OpenDriveNormally(LPCWSTR driveRoot)
{
    WCHAR root[4];
    if (!SentryClient::NormalizeDriveRoot(driveRoot, root))
        return;

    WCHAR args[32];
    wsprintfW(args, L"\"%s\"", root);
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args, nullptr, SW_SHOWNORMAL);
}
