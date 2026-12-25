#include "SentryShell.h"
#include <new>

HMODULE g_hModule = nullptr;
volatile LONG g_DllRefCount = 0;

// {A7E3C1D0-4F2B-4A8E-9C1D-100000000001}
const CLSID CLSID_SentryLockedOverlay =
{ 0xa7e3c1d0, 0x4f2b, 0x4a8e, { 0x9c, 0x1d, 0x10, 0x00, 0x00, 0x00, 0x00, 0x01 } };

// {A7E3C1D0-4F2B-4A8E-9C1D-100000000002}
const CLSID CLSID_SentryUnlockedOverlay =
{ 0xa7e3c1d0, 0x4f2b, 0x4a8e, { 0x9c, 0x1d, 0x10, 0x00, 0x00, 0x00, 0x00, 0x02 } };

// {A7E3C1D0-4F2B-4A8E-9C1D-100000000003}
const CLSID CLSID_SentryContextMenu =
{ 0xa7e3c1d0, 0x4f2b, 0x4a8e, { 0x9c, 0x1d, 0x10, 0x00, 0x00, 0x00, 0x00, 0x03 } };

// {A7E3C1D0-4F2B-4A8E-9C1D-100000000004}
const CLSID CLSID_SentryOpenCommand =
{ 0xa7e3c1d0, 0x4f2b, 0x4a8e, { 0x9c, 0x1d, 0x10, 0x00, 0x00, 0x00, 0x00, 0x04 } };

enum class HandlerKind
{
    LockedOverlay,
    UnlockedOverlay,
    ContextMenu,
    OpenCommand
};

class CClassFactory final : public IClassFactory
{
public:
    explicit CClassFactory(HandlerKind kind)
        : m_RefCount(1)
        , m_Kind(kind)
    {
        DllAddRef();
    }

    ~CClassFactory()
    {
        DllRelease();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory))
        {
            *ppv = static_cast<IClassFactory*>(this);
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

    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override
    {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;

        switch (m_Kind)
        {
        case HandlerKind::LockedOverlay:   return CreateOverlayHandler(true, riid, ppv);
        case HandlerKind::UnlockedOverlay: return CreateOverlayHandler(false, riid, ppv);
        case HandlerKind::ContextMenu:     return CreateContextMenuHandler(riid, ppv);
        case HandlerKind::OpenCommand:     return CreateExecuteCommandHandler(riid, ppv);
        default:                           return E_FAIL;
        }
    }

    STDMETHODIMP LockServer(BOOL fLock) override
    {
        if (fLock) DllAddRef();
        else DllRelease();
        return S_OK;
    }

private:
    volatile LONG m_RefCount;
    HandlerKind   m_Kind;
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReason, LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(lpReserved);
    if (ulReason == DLL_PROCESS_ATTACH)
    {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow()
{
    return (g_DllRefCount == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    HandlerKind kind;
    if (IsEqualCLSID(rclsid, CLSID_SentryLockedOverlay))
        kind = HandlerKind::LockedOverlay;
    else if (IsEqualCLSID(rclsid, CLSID_SentryUnlockedOverlay))
        kind = HandlerKind::UnlockedOverlay;
    else if (IsEqualCLSID(rclsid, CLSID_SentryContextMenu))
        kind = HandlerKind::ContextMenu;
    else if (IsEqualCLSID(rclsid, CLSID_SentryOpenCommand))
        kind = HandlerKind::OpenCommand;
    else
        return CLASS_E_CLASSNOTAVAILABLE;

    CClassFactory* factory = new (std::nothrow) CClassFactory(kind);
    if (!factory) return E_OUTOFMEMORY;

    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}
