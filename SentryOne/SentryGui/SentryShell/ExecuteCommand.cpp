#include "SentryShell.h"
#include "../DriverClient.h"
#include <shlwapi.h>
#include <strsafe.h>

class CSentryExecuteCommand final
    : public IExecuteCommand
    , public IObjectWithSelection
    , public IInitializeCommand
    , public IObjectWithSite
{
public:
    CSentryExecuteCommand()
        : m_RefCount(1)
        , m_Selection(nullptr)
        , m_Site(nullptr)
        , m_KeyState(0)
    {
        DllAddRef();
    }

    ~CSentryExecuteCommand()
    {
        if (m_Selection)
        {
            m_Selection->Release();
            m_Selection = nullptr;
        }
        if (m_Site)
        {
            m_Site->Release();
            m_Site = nullptr;
        }
        DllRelease();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IExecuteCommand))
            *ppv = static_cast<IExecuteCommand*>(this);
        else if (IsEqualIID(riid, IID_IObjectWithSelection))
            *ppv = static_cast<IObjectWithSelection*>(this);
        else if (IsEqualIID(riid, IID_IInitializeCommand))
            *ppv = static_cast<IInitializeCommand*>(this);
        else if (IsEqualIID(riid, IID_IObjectWithSite))
            *ppv = static_cast<IObjectWithSite*>(this);
        else
            return E_NOINTERFACE;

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

    // IInitializeCommand
    STDMETHODIMP Initialize(LPCWSTR pszCommandName, IPropertyBag* ppb) override
    {
        UNREFERENCED_PARAMETER(pszCommandName);
        UNREFERENCED_PARAMETER(ppb);
        return S_OK;
    }

    // IObjectWithSite
    STDMETHODIMP SetSite(IUnknown* pUnkSite) override
    {
        if (pUnkSite)
            pUnkSite->AddRef();
        if (m_Site)
            m_Site->Release();
        m_Site = pUnkSite;
        return S_OK;
    }

    STDMETHODIMP GetSite(REFIID riid, void** ppvSite) override
    {
        if (!ppvSite) return E_POINTER;
        *ppvSite = nullptr;
        if (!m_Site) return E_FAIL;
        return m_Site->QueryInterface(riid, ppvSite);
    }

    // IObjectWithSelection
    STDMETHODIMP SetSelection(IShellItemArray* psia) override
    {
        if (psia)
            psia->AddRef();
        if (m_Selection)
            m_Selection->Release();
        m_Selection = psia;
        return S_OK;
    }

    STDMETHODIMP GetSelection(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!m_Selection) return E_FAIL;
        return m_Selection->QueryInterface(riid, ppv);
    }

    // IExecuteCommand
    STDMETHODIMP SetKeyState(DWORD grfKeyState) override { m_KeyState = grfKeyState; return S_OK; }
    STDMETHODIMP SetParameters(LPCWSTR pszParameters) override { UNREFERENCED_PARAMETER(pszParameters); return S_OK; }
    STDMETHODIMP SetPosition(POINT pt) override { UNREFERENCED_PARAMETER(pt); return S_OK; }
    STDMETHODIMP SetShowWindow(int nShow) override { UNREFERENCED_PARAMETER(nShow); return S_OK; }
    STDMETHODIMP SetNoShowUI(BOOL fNoShowUI) override { UNREFERENCED_PARAMETER(fNoShowUI); return S_OK; }
    STDMETHODIMP SetDirectory(LPCWSTR pszDirectory) override { UNREFERENCED_PARAMETER(pszDirectory); return S_OK; }

    STDMETHODIMP Execute() override
    {
        if (!m_Selection)
            return E_FAIL;

        DWORD count = 0;
        if (FAILED(m_Selection->GetCount(&count)) || count == 0)
            return E_FAIL;

        for (DWORD i = 0; i < count; i++)
        {
            IShellItem* item = nullptr;
            if (FAILED(m_Selection->GetItemAt(i, &item)) || !item)
                continue;

            LPWSTR path = nullptr;
            if ((SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) ||
                 SUCCEEDED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &path))) && path)
            {
                WCHAR root[4];
                if (IsDriveRootPath(path, root))
                {
                    if (SentryClient::IsSystemDrive(root))
                    {
                        OpenDriveInPlaceOrFallback(item, root);
                    }
                    else
                    {
                        SENTRYONE_VOLUME_STATE state = SentryOneStateUnprotected;
                        ResolveDriveStateFast(root, root, state);

                        if (state == SentryOneStateProtectedLocked)
                        {
                            WCHAR args[64];
                            StringCchPrintfW(args, ARRAYSIZE(args), L"--unlock %s --open-after", root);
                            LaunchSentryGui(args, true);
                        }
                        else
                        {
                            OpenDriveInPlaceOrFallback(item, root);
                        }
                    }
                }
                else
                {
                    ShellExecuteW(nullptr, L"open", path, nullptr, nullptr, SW_SHOWNORMAL);
                }
                CoTaskMemFree(path);
            }
            item->Release();
        }
        return S_OK;
    }

private:
    bool BrowseInCurrentExplorerWindow(IShellItem* item) const
    {
        if (!m_Site || !item)
            return false;

        IServiceProvider* pSp = nullptr;
        if (FAILED(m_Site->QueryInterface(IID_PPV_ARGS(&pSp))) || !pSp)
            return false;

        IShellBrowser* pBrowser = nullptr;
        HRESULT hr = pSp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&pBrowser));
        pSp->Release();
        if (FAILED(hr) || !pBrowser)
            return false;

        PIDLIST_ABSOLUTE pidl = nullptr;
        hr = SHGetIDListFromObject(item, &pidl);
        if (SUCCEEDED(hr) && pidl)
        {
            UINT flags = (m_KeyState & MK_CONTROL)
                ? (SBSP_NEWBROWSER | SBSP_ABSOLUTE)
                : (SBSP_SAMEBROWSER | SBSP_ABSOLUTE);
            hr = pBrowser->BrowseObject(pidl, flags);
            CoTaskMemFree(pidl);
        }
        pBrowser->Release();
        return SUCCEEDED(hr);
    }

    void OpenDriveInPlaceOrFallback(IShellItem* item, LPCWSTR root) const
    {
        if (!BrowseInCurrentExplorerWindow(item))
        {
            OpenDriveNormally(root);
        }
    }

    volatile LONG    m_RefCount;
    IShellItemArray* m_Selection;
    IUnknown*        m_Site;
    DWORD            m_KeyState;
};

HRESULT CreateExecuteCommandHandler(REFIID riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    CSentryExecuteCommand* handler = new (std::nothrow) CSentryExecuteCommand();
    if (!handler) return E_OUTOFMEMORY;

    HRESULT hr = handler->QueryInterface(riid, ppv);
    handler->Release();
    return hr;
}
