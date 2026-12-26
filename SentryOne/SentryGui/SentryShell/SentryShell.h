#pragma once

#include <windows.h>
#include <shlobj.h>
#include <new>
#include <string>
#include "../../shared.h"

#define IDI_SENTRY_LOCKED   101
#define IDI_SENTRY_UNLOCKED 102
#define IDI_SENTRY_APP      103

// {A7E3C1D0-4F2B-4A8E-9C1D-100000000001}
extern const CLSID CLSID_SentryLockedOverlay;
// {A7E3C1D0-4F2B-4A8E-9C1D-100000000002}
extern const CLSID CLSID_SentryUnlockedOverlay;
// {A7E3C1D0-4F2B-4A8E-9C1D-100000000003}
extern const CLSID CLSID_SentryContextMenu;
// {A7E3C1D0-4F2B-4A8E-9C1D-100000000004}
extern const CLSID CLSID_SentryOpenCommand;

extern HMODULE g_hModule;
extern volatile LONG g_DllRefCount;

inline void DllAddRef() { InterlockedIncrement(&g_DllRefCount); }
inline void DllRelease() { InterlockedDecrement(&g_DllRefCount); }

// Cached drive state lookup safe for Explorer's unelevated context
bool GetCachedDriveState(LPCWSTR path, SENTRYONE_VOLUME_STATE& outState, bool forceRefresh = false);
bool ResolveDriveStateForAction(LPCWSTR path, WCHAR outRoot[4], SENTRYONE_VOLUME_STATE& outState);
bool ResolveDriveStateFast(LPCWSTR path, WCHAR outRoot[4], SENTRYONE_VOLUME_STATE& outState);
bool IsDriveRootPath(LPCWSTR path, WCHAR outRoot[4]);

// Out-of-process launch helper (never hosts ImGui/D3D inside explorer.exe)
bool LaunchSentryGui(LPCWSTR arguments, bool elevate = true);
void OpenDriveNormally(LPCWSTR driveRoot);

// Factory creators
HRESULT CreateOverlayHandler(bool forLocked, REFIID riid, void** ppv);
HRESULT CreateContextMenuHandler(REFIID riid, void** ppv);
HRESULT CreateExecuteCommandHandler(REFIID riid, void** ppv);
