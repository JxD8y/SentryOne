#include "SentryShell.h"
#include <strsafe.h>

class CSentryOverlayHandler final : public IShellIconOverlayIdentifier
{
public:
    explicit CSentryOverlayHandler(bool forLocked)
        : m_RefCount(1)
        , m_ForLocked(forLocked)
    {
        DllAddRef();
    }

    ~CSentryOverlayHandler()
    {
        DllRelease();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IShellIconOverlayIdentifier))
        {
            *ppv = static_cast<IShellIconOverlayIdentifier*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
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

    STDMETHODIMP IsMemberOf(LPCWSTR pwszPath, DWORD dwAttrib) override
    {
        UNREFERENCED_PARAMETER(dwAttrib);
        if (!pwszPath) return S_FALSE;

        // Fast-path reject for non-drive paths to avoid any Explorer slowdown
        WCHAR root[4];
        if (!IsDriveRootPath(pwszPath, root))
            return S_FALSE;

        SENTRYONE_VOLUME_STATE state = SentryOneStateUnprotected;
        if (!GetCachedDriveState(root, state))
            return S_FALSE;

        if (m_ForLocked)
            return (state == SentryOneStateProtectedLocked) ? S_OK : S_FALSE;
        else
            return (state == SentryOneStateProtectedUnlocked) ? S_OK : S_FALSE;
    }

    STDMETHODIMP GetOverlayInfo(LPWSTR pwszIconFile, int cchMax, int* pIndex, DWORD* pdwFlags) override
    {
        if (!pwszIconFile || !pIndex || !pdwFlags || cchMax <= 0)
            return E_INVALIDARG;

        DWORD len = GetModuleFileNameW(g_hModule, pwszIconFile, (DWORD)cchMax);
        if (len == 0 || len >= (DWORD)cchMax)
            return E_FAIL;

        // Negative index tells Explorer to load the icon by resource ID
        *pIndex = -(m_ForLocked ? IDI_SENTRY_LOCKED : IDI_SENTRY_UNLOCKED);
        *pdwFlags = ISIOI_ICONFILE | ISIOI_ICONINDEX;
        return S_OK;
    }

    STDMETHODIMP GetPriority(int* pPriority) override
    {
        if (!pPriority) return E_POINTER;
        *pPriority = 0; // Highest priority (0..100)
        return S_OK;
    }

private:
    volatile LONG m_RefCount;
    bool          m_ForLocked;
};

HRESULT CreateOverlayHandler(bool forLocked, REFIID riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    CSentryOverlayHandler* handler = new (std::nothrow) CSentryOverlayHandler(forLocked);
    if (!handler) return E_OUTOFMEMORY;

    HRESULT hr = handler->QueryInterface(riid, ppv);
    handler->Release();
    return hr;
}
