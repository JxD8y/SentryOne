#pragma once

#include <windows.h>
#include <string>
#include "../shared.h"

namespace SentryClient
{
    bool NormalizeDriveRoot(LPCWSTR input, WCHAR outRoot[4]);
    bool NormalizeDriveColon(LPCWSTR input, WCHAR outColon[3]);
    bool IsMountedBlockDrive(LPCWSTR mountPoint);
    bool IsSystemDrive(LPCWSTR mountPoint);
    std::wstring BuildVolumeWin32Path(const SENTRYONE_VOLUME_INFO& vol);

    HANDLE OpenControlDevice(DWORD desiredAccess);

    bool QueryVolumes(SENTRYONE_QUERY_RESPONSE& outResp, DWORD* outError = nullptr);
    bool FindVolumeByArg(LPCWSTR arg, SENTRYONE_VOLUME_INFO& outInfo, DWORD* outError = nullptr);
    bool FindVolumeByDriveRoot(LPCWSTR driveRoot, SENTRYONE_VOLUME_INFO& outInfo, DWORD* outError = nullptr);

    bool ProtectVolume(ULONG volumeId, const char* passphraseUtf8, size_t passphraseLen, DWORD* outError = nullptr);
    bool UnlockVolume(ULONG volumeId, const char* passphraseUtf8, size_t passphraseLen, DWORD* outError = nullptr);
    bool UnlockVolumeWithRecovery(ULONG volumeId, const UCHAR recoveryKey[SENTRYONE_RECOVERY_KEY_SIZE], DWORD* outError = nullptr);
    bool ResetVolumePassphrase(ULONG volumeId, const char* newPassphraseUtf8, size_t newPassphraseLen, DWORD* outError = nullptr);
    bool LockVolume(ULONG volumeId, DWORD* outError = nullptr);
    bool UnprotectVolume(ULONG volumeId, DWORD* outError = nullptr);

    // Chunked, progress-reported transform session helpers (single control handle per session)
    bool BeginTransformSession(
        HANDLE hDev,
        ULONG volumeId,
        bool isProtect,
        const char* passphraseUtf8,
        size_t passphraseLen,
        const UCHAR* recoveryKey,
        SENTRYONE_TRANSFORM_BEGIN_RESPONSE& outInfo,
        DWORD* outError = nullptr
    );
    bool TransformSessionRange(
        HANDLE hDev,
        ULONG volumeId,
        ULONGLONG offset,
        ULONGLONG length,
        bool encrypt,
        SENTRYONE_TRANSFORM_RANGE_RESPONSE& outResult,
        DWORD* outError = nullptr
    );
    bool EndTransformSession(
        HANDLE hDev,
        ULONG volumeId,
        bool commit,
        DWORD* outError = nullptr
    );

    bool LockVolumeHandle(const SENTRYONE_VOLUME_INFO& vol, HANDLE* outLockedHandle, DWORD* outError = nullptr);
    bool DismountVolumeHandle(HANDLE hLockedHandle, DWORD* outError = nullptr);
    bool LockAndDismountVolume(const SENTRYONE_VOLUME_INFO& vol, HANDLE* outLockedHandle, DWORD* outError = nullptr);
    bool DismountVolume(const SENTRYONE_VOLUME_INFO& vol, DWORD* outError = nullptr);
    bool GetVolumeSizeBytes(const SENTRYONE_VOLUME_INFO& vol, ULONGLONG& outBytes, DWORD* outError = nullptr);
    bool GetVolumeLabelAndFs(LPCWSTR mountPoint, std::wstring& outLabel, std::wstring& outFs);

    void NotifyShellDriveChanged(LPCWSTR mountPoint);
    void OpenDriveInExplorer(LPCWSTR mountPoint);

    const char* StateToLabel(SENTRYONE_VOLUME_STATE state);
    std::string FormatWin32Error(DWORD err);
}
