#include "SentryShell.h"
#include "../DriverClient.h"
#include <strsafe.h>
#include <vector>

enum MenuCmdOffset : UINT
{
    CmdProtect = 0,
    CmdUnlock = 1,
    CmdLock = 2,
    CmdUnprotect = 3
};

class CSentryContextMenu final : public IShellExtInit, public IContextMenu
{
public:
    CSentryContextMenu()
        : m_RefCount(1)
        , m_State(SentryOneStateUnprotected)
        , m_HasDrive(false)
        , m_MenuBitmap(nullptr)
    {
        m_DriveRoot[0] = L'\0';
        DllAddRef();
    }

    ~CSentryContextMenu()
    {
        if (m_MenuBitmap)
        {
            DeleteObject(m_MenuBitmap);
            m_MenuBitmap = nullptr;
        }
        DllRelease();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IShellExtInit))
        {
            *ppv = static_cast<IShellExtInit*>(this);
        }
        else if (IsEqualIID(riid, IID_IContextMenu))
        {
            *ppv = static_cast<IContextMenu*>(this);
        }
        else
        {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return (ULONG)InterlockedIncrement(&m_RefCount);
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        LONG c = InterlockedDecrement(&m_RefCount);
        if (c == 0) delete this;
        return (ULONG)c;
    }

    STDMETHODIMP Initialize(PCIDLIST_ABSOLUTE pidlFolder, IDataObject* pdtobj, HKEY hkeyProgID) override
    {
        UNREFERENCED_PARAMETER(pidlFolder);
        UNREFERENCED_PARAMETER(hkeyProgID);
        m_HasDrive = false;
        m_DriveRoot[0] = L'\0';
        m_CmdMap.clear();

        if (!pdtobj) return E_INVALIDARG;

        WCHAR path[MAX_PATH + 1] = {};
        bool gotSinglePath = false;

        FORMATETC fe = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM sm = {};
        HRESULT hr = pdtobj->GetData(&fe, &sm);
        if (SUCCEEDED(hr))
        {
            HDROP hDrop = (HDROP)GlobalLock(sm.hGlobal);
            if (hDrop)
            {
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                if (count == 1 && DragQueryFileW(hDrop, 0, path, MAX_PATH) > 0)
                {
                    gotSinglePath = true;
                }
                GlobalUnlock(sm.hGlobal);
            }
            ReleaseStgMedium(&sm);
        }
        else
        {
            // Fallback for Explorer views that supply IShellItemArray instead of CF_HDROP
            IShellItemArray* psia = nullptr;
            if (SUCCEEDED(SHCreateShellItemArrayFromDataObject(pdtobj, IID_PPV_ARGS(&psia))) && psia)
            {
                DWORD count = 0;
                if (SUCCEEDED(psia->GetCount(&count)) && count == 1)
                {
                    IShellItem* item = nullptr;
                    if (SUCCEEDED(psia->GetItemAt(0, &item)) && item)
                    {
                        LPWSTR itemPath = nullptr;
                        if ((SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &itemPath)) ||
                             SUCCEEDED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &itemPath))) && itemPath)
                        {
                            if (SUCCEEDED(StringCchCopyW(path, ARRAYSIZE(path), itemPath)))
                                gotSinglePath = true;
                            CoTaskMemFree(itemPath);
                        }
                        item->Release();
                    }
                }
                psia->Release();
            }
        }

        if (gotSinglePath &&
            IsDriveRootPath(path, m_DriveRoot) &&
            !SentryClient::IsSystemDrive(m_DriveRoot) &&
            ResolveDriveStateForAction(m_DriveRoot, m_DriveRoot, m_State))
        {
            m_HasDrive = true;
        }

        return m_HasDrive ? S_OK : E_FAIL;
    }

    STDMETHODIMP QueryContextMenu(HMENU hmenu, UINT indexMenu, UINT idCmdFirst, UINT idCmdLast, UINT uFlags) override
    {
        if (!m_HasDrive || (uFlags & CMF_DEFAULTONLY) || SentryClient::IsSystemDrive(m_DriveRoot))
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);

        UINT needed = (m_State == SentryOneStateProtectedUnlocked) ? 2u : 1u;
        if (idCmdLast < idCmdFirst || (idCmdLast - idCmdFirst + 1) < needed)
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);

        m_CmdMap.clear();
        UINT nextOffset = 0;

        InsertMenuW(hmenu, indexMenu++, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);

        HBITMAP hMenuBmp = EnsureMenuBitmap();
        auto insertItem = [&](UINT cmdId, LPCWSTR text)
        {
            MENUITEMINFOW mii = {};
            mii.cbSize = sizeof(mii);
            mii.fMask = MIIM_ID | MIIM_STRING | (hMenuBmp ? MIIM_BITMAP : 0);
            mii.wID = cmdId;
            mii.dwTypeData = const_cast<LPWSTR>(text);
            mii.hbmpItem = hMenuBmp;
            InsertMenuItemW(hmenu, indexMenu++, TRUE, &mii);
        };

        if (m_State == SentryOneStateProtectedLocked)
        {
            insertItem(idCmdFirst + nextOffset, L"Unlock Drive with SentryOne...");
            m_CmdMap.push_back(CmdUnlock);
            nextOffset++;
        }
        else if (m_State == SentryOneStateProtectedUnlocked)
        {
            insertItem(idCmdFirst + nextOffset, L"Lock Drive (SentryOne)");
            m_CmdMap.push_back(CmdLock);
            nextOffset++;

            insertItem(idCmdFirst + nextOffset, L"Turn Off SentryOne Protection...");
            m_CmdMap.push_back(CmdUnprotect);
            nextOffset++;
        }
        else
        {
            insertItem(idCmdFirst + nextOffset, L"Protect Drive with SentryOne...");
            m_CmdMap.push_back(CmdProtect);
            nextOffset++;
        }

        InsertMenuW(hmenu, indexMenu++, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);

        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, (USHORT)nextOffset);
    }

    STDMETHODIMP InvokeCommand(CMINVOKECOMMANDINFO* pici) override
    {
        if (!pici || !m_HasDrive)
            return E_INVALIDARG;

        if (!IS_INTRESOURCE(pici->lpVerb))
            return E_FAIL;

        if (pici->cbSize >= sizeof(CMINVOKECOMMANDINFOEX) &&
            (pici->fMask & CMIC_MASK_UNICODE) &&
            !IS_INTRESOURCE(reinterpret_cast<const CMINVOKECOMMANDINFOEX*>(pici)->lpVerbW))
        {
            return E_FAIL;
        }

        UINT offset = LOWORD(pici->lpVerb);
        if (offset >= m_CmdMap.size())
            return E_INVALIDARG;

        WCHAR args[64] = {};
        switch (m_CmdMap[offset])
        {
        case CmdProtect:
            StringCchPrintfW(args, ARRAYSIZE(args), L"--protect %s", m_DriveRoot);
            break;
        case CmdUnlock:
            StringCchPrintfW(args, ARRAYSIZE(args), L"--unlock %s", m_DriveRoot);
            break;
        case CmdLock:
            StringCchPrintfW(args, ARRAYSIZE(args), L"--lock %s", m_DriveRoot);
            break;
        case CmdUnprotect:
            StringCchPrintfW(args, ARRAYSIZE(args), L"--unprotect %s", m_DriveRoot);
            break;
        default:
            return E_INVALIDARG;
        }

        // Launch SentryGui.exe out-of-process so Explorer never loads ImGui/D3D11
        return LaunchSentryGui(args, true) ? S_OK : E_FAIL;
    }

    STDMETHODIMP GetCommandString(UINT_PTR idCmd, UINT uType, UINT* pReserved, LPSTR pszName, UINT cchMax) override
    {
        UNREFERENCED_PARAMETER(pReserved);
        if (idCmd >= m_CmdMap.size() || !pszName || cchMax == 0)
            return E_INVALIDARG;

        if (uType == GCS_HELPTEXTW)
        {
            LPCWSTR text = L"Manage volume encryption with SentryOne";
            switch (m_CmdMap[idCmd])
            {
            case CmdProtect:   text = L"Encrypt this volume with SentryOne AES-256-XTS"; break;
            case CmdUnlock:    text = L"Unlock this SentryOne-protected volume"; break;
            case CmdLock:      text = L"Lock this volume and scrub its key from kernel memory"; break;
            case CmdUnprotect: text = L"Remove SentryOne encryption from this volume"; break;
            }
            return StringCchCopyW((LPWSTR)pszName, cchMax, text);
        }
        return E_NOTIMPL;
    }

private:
    HBITMAP EnsureMenuBitmap()
    {
        if (m_MenuBitmap)
            return m_MenuBitmap;

        int cx = GetSystemMetrics(SM_CXSMICON);
        int cy = GetSystemMetrics(SM_CYSMICON);
        if (cx <= 0) cx = 16;
        if (cy <= 0) cy = 16;

        HICON hIcon = (HICON)LoadImageW(
            g_hModule,
            MAKEINTRESOURCEW(IDI_SENTRY_APP),
            IMAGE_ICON,
            cx,
            cy,
            0);
        if (!hIcon)
            return nullptr;

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = cx;
        bmi.bmiHeader.biHeight = -cy; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        HDC hdcScreen = GetDC(nullptr);
        HDC hdcMem = CreateCompatibleDC(hdcScreen);
        void* bits = nullptr;
        HBITMAP hDib = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (hDib && bits)
        {
            const size_t pixelCount = (size_t)cx * (size_t)cy;
            ZeroMemory(bits, pixelCount * 4);
            HGDIOBJ oldObj = SelectObject(hdcMem, hDib);
            DrawIconEx(hdcMem, 0, 0, hIcon, cx, cy, 0, nullptr, DI_NORMAL);
            SelectObject(hdcMem, oldObj);

            // Windows menu items (MIIM_BITMAP) require premultiplied BGRA alpha
            BYTE* px = static_cast<BYTE*>(bits);
            for (size_t i = 0; i < pixelCount; i++)
            {
                BYTE a = px[i * 4 + 3];
                if (a < 255)
                {
                    px[i * 4 + 0] = (BYTE)((px[i * 4 + 0] * a + 127) / 255);
                    px[i * 4 + 1] = (BYTE)((px[i * 4 + 1] * a + 127) / 255);
                    px[i * 4 + 2] = (BYTE)((px[i * 4 + 2] * a + 127) / 255);
                }
            }
            m_MenuBitmap = hDib;
        }
        else if (hDib)
        {
            DeleteObject(hDib);
        }

        if (hdcMem) DeleteDC(hdcMem);
        if (hdcScreen) ReleaseDC(nullptr, hdcScreen);
        DestroyIcon(hIcon);
        return m_MenuBitmap;
    }

    volatile LONG              m_RefCount;
    WCHAR                      m_DriveRoot[4];
    SENTRYONE_VOLUME_STATE     m_State;
    bool                       m_HasDrive;
    HBITMAP                    m_MenuBitmap;
    std::vector<MenuCmdOffset> m_CmdMap;
};

HRESULT CreateContextMenuHandler(REFIID riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    CSentryContextMenu* handler = new (std::nothrow) CSentryContextMenu();
    if (!handler) return E_OUTOFMEMORY;

    HRESULT hr = handler->QueryInterface(riid, ppv);
    handler->Release();
    return hr;
}
