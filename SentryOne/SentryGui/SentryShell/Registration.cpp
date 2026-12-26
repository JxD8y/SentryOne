#include "SentryShell.h"
#include <olectl.h>
#include <strsafe.h>

static bool SetRegString(HKEY root, LPCWSTR subKey, LPCWSTR valueName, LPCWSTR data)
{
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return false;

    DWORD cb = (DWORD)((wcslen(data) + 1) * sizeof(WCHAR));
    LONG res = RegSetValueExW(hKey, valueName, 0, REG_SZ, (const BYTE*)data, cb);
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS;
}

static bool ReadRegString(HKEY root, LPCWSTR subKey, LPCWSTR valueName, WCHAR* outBuf, DWORD outCch)
{
    outBuf[0] = L'\0';
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;

    DWORD type = 0;
    DWORD cb = outCch * sizeof(WCHAR);
    LONG res = RegQueryValueExW(hKey, valueName, nullptr, &type, (LPBYTE)outBuf, &cb);
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS && type == REG_SZ;
}

static bool RegisterClsid(REFCLSID clsid, LPCWSTR friendlyName, LPCWSTR dllPath)
{
    WCHAR guidStr[64];
    StringFromGUID2(clsid, guidStr, ARRAYSIZE(guidStr));

    WCHAR keyPath[256];
    StringCchPrintfW(keyPath, ARRAYSIZE(keyPath), L"CLSID\\%s", guidStr);
    if (!SetRegString(HKEY_CLASSES_ROOT, keyPath, nullptr, friendlyName))
        return false;

    WCHAR inprocPath[300];
    StringCchPrintfW(inprocPath, ARRAYSIZE(inprocPath), L"CLSID\\%s\\InprocServer32", guidStr);
    if (!SetRegString(HKEY_CLASSES_ROOT, inprocPath, nullptr, dllPath))
        return false;
    if (!SetRegString(HKEY_CLASSES_ROOT, inprocPath, L"ThreadingModel", L"Apartment"))
        return false;

    SetRegString(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
        guidStr,
        friendlyName
    );
    return true;
}

static void UnregisterClsid(REFCLSID clsid)
{
    WCHAR guidStr[64];
    StringFromGUID2(clsid, guidStr, ARRAYSIZE(guidStr));

    WCHAR keyPath[256];
    StringCchPrintfW(keyPath, ARRAYSIZE(keyPath), L"CLSID\\%s", guidStr);
    RegDeleteTreeW(HKEY_CLASSES_ROOT, keyPath);

    HKEY hApproved = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
        0, KEY_WRITE, &hApproved) == ERROR_SUCCESS)
    {
        RegDeleteValueW(hApproved, guidStr);
        RegCloseKey(hApproved);
    }
}

STDAPI DllRegisterServer()
{
    WCHAR dllPath[MAX_PATH + 1] = {};
    DWORD pathLen = GetModuleFileNameW(g_hModule, dllPath, MAX_PATH);
    if (pathLen == 0 || pathLen >= MAX_PATH)
        return E_FAIL;

    if (!RegisterClsid(CLSID_SentryLockedOverlay, L"SentryOne Locked Volume Overlay", dllPath) ||
        !RegisterClsid(CLSID_SentryUnlockedOverlay, L"SentryOne Unlocked Volume Overlay", dllPath) ||
        !RegisterClsid(CLSID_SentryContextMenu, L"SentryOne Drive Context Menu", dllPath) ||
        !RegisterClsid(CLSID_SentryOpenCommand, L"SentryOne Drive Open Handler", dllPath))
    {
        return SELFREG_E_CLASS;
    }

    WCHAR guidStr[64];
    bool ok = true;

    // 1. Icon Overlays (leading spaces place them high in Windows' 15-overlay priority list)
    StringFromGUID2(CLSID_SentryLockedOverlay, guidStr, ARRAYSIZE(guidStr));
    ok &= SetRegString(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\   SentryOneLocked",
        nullptr, guidStr);

    StringFromGUID2(CLSID_SentryUnlockedOverlay, guidStr, ARRAYSIZE(guidStr));
    ok &= SetRegString(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\   SentryOneUnlocked",
        nullptr, guidStr);

    // 2. Drive Context Menu Handler
    StringFromGUID2(CLSID_SentryContextMenu, guidStr, ARRAYSIZE(guidStr));
    ok &= SetRegString(HKEY_CLASSES_ROOT,
        L"Drive\\shellex\\ContextMenuHandlers\\SentryOne",
        nullptr, guidStr);

    // 3. Drive Double-Click / Open Intercept (backs up previous default verb cleanly)
    // NOTE: Do NOT set ProgrammaticAccessOnly here — Explorer skips ProgrammaticAccessOnly
    // verbs on interactive double-click and falls through to Drive\shell\encrypt-bde (BitLocker).
    WCHAR prevVerb[128] = {};
    if (ReadRegString(HKEY_CLASSES_ROOT, L"Drive\\shell", nullptr, prevVerb, ARRAYSIZE(prevVerb)) &&
        _wcsicmp(prevVerb, L"SentryOneOpen") != 0)
    {
        ok &= SetRegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne", L"PreviousDriveDefaultVerb", prevVerb);
    }

    // Clean up any leftover ProgrammaticAccessOnly from earlier installs
    HKEY hOpenVerb = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen", 0, KEY_WRITE, &hOpenVerb) == ERROR_SUCCESS)
    {
        RegDeleteValueW(hOpenVerb, L"ProgrammaticAccessOnly");
        RegCloseKey(hOpenVerb);
    }

    StringFromGUID2(CLSID_SentryOpenCommand, guidStr, ARRAYSIZE(guidStr));
    ok &= SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen", nullptr, L"Open");
    ok &= SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen", L"Position", L"Top");
    ok &= SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen", L"MultiSelectModel", L"Single");
    ok &= SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen\\command", nullptr, L"");
    ok &= SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen\\command", L"DelegateExecute", guidStr);
    ok &= SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell", nullptr, L"SentryOneOpen");

    if (!ok)
        return E_FAIL;

    // Create world-readable VolumeStates key (written by elevated SentryGui.exe)
    HKEY hStates = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne\\VolumeStates",
        0, nullptr, 0, KEY_WRITE, nullptr, &hStates, nullptr) == ERROR_SUCCESS)
    {
        RegCloseKey(hStates);
    }

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
    return S_OK;
}

STDAPI DllUnregisterServer()
{
    RegDeleteTreeW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\   SentryOneLocked");
    RegDeleteTreeW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\   SentryOneUnlocked");
    RegDeleteTreeW(HKEY_CLASSES_ROOT, L"Drive\\shellex\\ContextMenuHandlers\\SentryOne");
    RegDeleteTreeW(HKEY_CLASSES_ROOT, L"Drive\\shell\\SentryOneOpen");

    // Restore previous Drive default verb if one was recorded and clean up backup value
    WCHAR prevVerb[128] = {};
    if (ReadRegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne", L"PreviousDriveDefaultVerb", prevVerb, ARRAYSIZE(prevVerb)) &&
        prevVerb[0] != L'\0')
    {
        SetRegString(HKEY_CLASSES_ROOT, L"Drive\\shell", nullptr, prevVerb);
    }
    else
    {
        HKEY hShell = nullptr;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"Drive\\shell", 0, KEY_WRITE, &hShell) == ERROR_SUCCESS)
        {
            RegDeleteValueW(hShell, nullptr);
            RegCloseKey(hShell);
        }
    }

    HKEY hSentry = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne", 0, KEY_WRITE, &hSentry) == ERROR_SUCCESS)
    {
        RegDeleteValueW(hSentry, L"PreviousDriveDefaultVerb");
        RegCloseKey(hSentry);
    }

    UnregisterClsid(CLSID_SentryLockedOverlay);
    UnregisterClsid(CLSID_SentryUnlockedOverlay);
    UnregisterClsid(CLSID_SentryContextMenu);
    UnregisterClsid(CLSID_SentryOpenCommand);

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
    return S_OK;
}
