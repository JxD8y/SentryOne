#include "DriverClient.h"

#include <winioctl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <cwctype>
#include <cstring>

#pragma comment(lib, "shell32.lib")

namespace SentryClient
{
    bool NormalizeDriveColon(LPCWSTR input, WCHAR outColon[3])
    {
        if (!input || !input[0])
            return false;

        WCHAR ch = input[0];
        if (!((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')))
            return false;

        if (input[1] == L'\0' ||
            (input[1] == L':' && (input[2] == L'\0' || input[2] == L'\\' || input[2] == L'/')))
        {
            outColon[0] = (WCHAR)towupper(ch);
            outColon[1] = L':';
            outColon[2] = L'\0';
            return true;
        }
        return false;
    }

    bool NormalizeDriveRoot(LPCWSTR input, WCHAR outRoot[4])
    {
        WCHAR colon[3];
        if (!NormalizeDriveColon(input, colon))
            return false;

        outRoot[0] = colon[0];
        outRoot[1] = L':';
        outRoot[2] = L'\\';
        outRoot[3] = L'\0';
        return true;
    }

    bool IsMountedBlockDrive(LPCWSTR mountPoint)
    {
        if (!mountPoint || !mountPoint[0])
            return false;

        // Reject raw NT object paths like \Device\HarddiskVolume3
        if (mountPoint[0] == L'\\' || mountPoint[0] == L'/')
            return false;

        WCHAR root[4] = {};
        if (NormalizeDriveRoot(mountPoint, root))
        {
            UINT driveType = GetDriveTypeW(root);
            return driveType == DRIVE_FIXED || driveType == DRIVE_REMOVABLE;
        }

        // Folder-mounted volume (e.g., C:\Mount\Vol)
        if (((mountPoint[0] >= L'a' && mountPoint[0] <= L'z') ||
             (mountPoint[0] >= L'A' && mountPoint[0] <= L'Z')) &&
            mountPoint[1] == L':' &&
            (mountPoint[2] == L'\\' || mountPoint[2] == L'/'))
        {
            WCHAR hostRoot[4] = { (WCHAR)towupper(mountPoint[0]), L':', L'\\', L'\0' };
            UINT hostType = GetDriveTypeW(hostRoot);
            if (hostType != DRIVE_FIXED && hostType != DRIVE_REMOVABLE)
                return false;

            std::wstring fullPath = mountPoint;
            if (fullPath.back() != L'\\' && fullPath.back() != L'/')
                fullPath += L'\\';

            UINT mpType = GetDriveTypeW(fullPath.c_str());
            return mpType == DRIVE_FIXED || mpType == DRIVE_REMOVABLE;
        }

        return false;
    }

    bool IsSystemDrive(LPCWSTR mountPoint)
    {
        WCHAR volColon[3];
        if (!NormalizeDriveColon(mountPoint, volColon))
            return false;

        WCHAR winDir[MAX_PATH + 1] = {};
        if (GetSystemWindowsDirectoryW(winDir, MAX_PATH) >= 2 && winDir[1] == L':')
        {
            if (towupper(winDir[0]) == volColon[0])
                return true;
        }

        WCHAR sysDrive[8] = {};
        if (GetEnvironmentVariableW(L"SystemDrive", sysDrive, ARRAYSIZE(sysDrive)) >= 2 && sysDrive[1] == L':')
        {
            if (towupper(sysDrive[0]) == volColon[0])
                return true;
        }
        return false;
    }

    std::wstring BuildVolumeWin32Path(const SENTRYONE_VOLUME_INFO& vol)
    {
        WCHAR colon[3];
        if (NormalizeDriveColon(vol.MountPoint, colon))
        {
            std::wstring path = L"\\\\.\\";
            path += colon;
            return path;
        }

        if (vol.DeviceName[0] == L'\\')
        {
            std::wstring path = L"\\\\?\\GLOBALROOT";
            path += vol.DeviceName;
            return path;
        }

        std::wstring path = L"\\\\?\\GLOBALROOT\\Device\\";
        path += vol.DeviceName;
        return path;
    }

    HANDLE OpenControlDevice(DWORD desiredAccess)
    {
        return CreateFileW(
            SENTRYONE_USER_DEVICE_NAME,
            desiredAccess,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
    }

    bool QueryVolumes(SENTRYONE_QUERY_RESPONSE& outResp, DWORD* outError)
    {
        ZeroMemory(&outResp, sizeof(outResp));
        if (outError) *outError = ERROR_SUCCESS;

        HANDLE hDev = OpenControlDevice(GENERIC_READ);
        if (hDev == INVALID_HANDLE_VALUE)
        {
            // Retry with READ|WRITE in case security descriptor requires it
            hDev = OpenControlDevice(GENERIC_READ | GENERIC_WRITE);
        }
        if (hDev == INVALID_HANDLE_VALUE)
        {
            if (outError) *outError = GetLastError();
            return false;
        }

        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_QUERY_VOLUMES,
            nullptr, 0,
            &outResp, sizeof(outResp),
            &bytesReturned,
            nullptr
        );
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(hDev);

        if (ok && bytesReturned < sizeof(outResp))
        {
            ZeroMemory(&outResp, sizeof(outResp));
            err = ERROR_INVALID_DATA;
            ok = FALSE;
        }
        else if (ok && outResp.Count > SENTRYONE_MAX_VOLUMES)
        {
            outResp.Count = SENTRYONE_MAX_VOLUMES;
        }

        if (outError) *outError = err;
        return ok != FALSE;
    }

    static bool MatchMountPoint(LPCWSTR volMountPoint, LPCWSTR target)
    {
        if (!volMountPoint || !volMountPoint[0] || !target || !target[0])
            return false;

        WCHAR a[3], b[3];
        if (NormalizeDriveColon(volMountPoint, a) && NormalizeDriveColon(target, b))
        {
            return a[0] == b[0];
        }

        return _wcsicmp(volMountPoint, target) == 0;
    }

    bool FindVolumeByDriveRoot(LPCWSTR driveRoot, SENTRYONE_VOLUME_INFO& outInfo, DWORD* outError)
    {
        SENTRYONE_QUERY_RESPONSE resp = {};
        if (!QueryVolumes(resp, outError))
            return false;

        for (ULONG i = 0; i < resp.Count; i++)
        {
            if (MatchMountPoint(resp.Volumes[i].MountPoint, driveRoot))
            {
                outInfo = resp.Volumes[i];
                if (outError) *outError = ERROR_SUCCESS;
                return true;
            }
        }

        if (outError) *outError = ERROR_NOT_FOUND;
        return false;
    }

    bool FindVolumeByArg(LPCWSTR arg, SENTRYONE_VOLUME_INFO& outInfo, DWORD* outError)
    {
        ZeroMemory(&outInfo, sizeof(outInfo));
        if (!arg || !arg[0])
        {
            if (outError) *outError = ERROR_INVALID_PARAMETER;
            return false;
        }

        SENTRYONE_QUERY_RESPONSE resp = {};
        if (!QueryVolumes(resp, outError))
            return false;

        // Check numeric VolumeId first
        bool allDigits = true;
        for (LPCWSTR p = arg; *p; p++)
        {
            if (*p < L'0' || *p > L'9')
            {
                allDigits = false;
                break;
            }
        }
        if (allDigits)
        {
            ULONG id = wcstoul(arg, nullptr, 10);
            for (ULONG i = 0; i < resp.Count; i++)
            {
                if (resp.Volumes[i].VolumeId == id)
                {
                    outInfo = resp.Volumes[i];
                    if (outError) *outError = ERROR_SUCCESS;
                    return true;
                }
            }
        }

        // Check mount point / drive letter or device name
        for (ULONG i = 0; i < resp.Count; i++)
        {
            if (MatchMountPoint(resp.Volumes[i].MountPoint, arg) ||
                _wcsicmp(resp.Volumes[i].DeviceName, arg) == 0)
            {
                outInfo = resp.Volumes[i];
                if (outError) *outError = ERROR_SUCCESS;
                return true;
            }
        }

        if (outError) *outError = ERROR_NOT_FOUND;
        return false;
    }

    static bool SendPassphraseIoctl(
        DWORD ioctlCode,
        ULONG volumeId,
        const char* passphraseUtf8,
        size_t passphraseLen,
        DWORD* outError)
    {
        if (outError) *outError = ERROR_SUCCESS;

        if (!passphraseUtf8 || passphraseLen == 0 || passphraseLen > SENTRYONE_MAX_PASSPHRASE_LEN)
        {
            if (outError) *outError = ERROR_INVALID_PARAMETER;
            return false;
        }

        HANDLE hDev = OpenControlDevice(GENERIC_READ | GENERIC_WRITE);
        if (hDev == INVALID_HANDLE_VALUE)
        {
            if (outError) *outError = GetLastError();
            return false;
        }

        SENTRYONE_NONCE_RESPONSE nonceResp = {};
        SENTRYONE_KEY_REQUEST keyReq = {};
        DWORD bytesReturned = 0;
        BOOL ok = FALSE;
        DWORD err = ERROR_SUCCESS;

        bool lockedNonce = VirtualLock(&nonceResp, sizeof(nonceResp)) != FALSE;
        bool lockedReq = VirtualLock(&keyReq, sizeof(keyReq)) != FALSE;

        ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_GET_SESSION_NONCE,
            nullptr, 0,
            &nonceResp, sizeof(nonceResp),
            &bytesReturned,
            nullptr
        );
        if (!ok)
        {
            err = GetLastError();
            goto Cleanup;
        }
        if (bytesReturned < sizeof(nonceResp) || nonceResp.SessionId == 0)
        {
            ok = FALSE;
            err = ERROR_INVALID_DATA;
            goto Cleanup;
        }

        keyReq.VolumeId = volumeId;
        keyReq.SessionId = nonceResp.SessionId;
        keyReq.PassphraseLength = (ULONG)passphraseLen;
        for (size_t i = 0; i < passphraseLen; i++)
        {
            keyReq.MaskedPassphrase[i] = (UCHAR)passphraseUtf8[i] ^ nonceResp.Nonce[i];
        }
        SecureZeroMemory(&nonceResp, sizeof(nonceResp));

        ok = DeviceIoControl(
            hDev,
            ioctlCode,
            &keyReq, sizeof(keyReq),
            nullptr, 0,
            &bytesReturned,
            nullptr
        );
        if (!ok)
        {
            err = GetLastError();
        }

    Cleanup:
        SecureZeroMemory(&nonceResp, sizeof(nonceResp));
        SecureZeroMemory(&keyReq, sizeof(keyReq));
        if (lockedNonce) VirtualUnlock(&nonceResp, sizeof(nonceResp));
        if (lockedReq) VirtualUnlock(&keyReq, sizeof(keyReq));
        CloseHandle(hDev);

        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool ProtectVolume(ULONG volumeId, const char* passphraseUtf8, size_t passphraseLen, DWORD* outError)
    {
        return SendPassphraseIoctl(IOCTL_SENTRYONE_PROTECT_VOLUME, volumeId, passphraseUtf8, passphraseLen, outError);
    }

    bool UnlockVolume(ULONG volumeId, const char* passphraseUtf8, size_t passphraseLen, DWORD* outError)
    {
        return SendPassphraseIoctl(IOCTL_SENTRYONE_UNLOCK_VOLUME, volumeId, passphraseUtf8, passphraseLen, outError);
    }

    bool UnlockVolumeWithRecovery(ULONG volumeId, const UCHAR recoveryKey[SENTRYONE_RECOVERY_KEY_SIZE], DWORD* outError)
    {
        if (outError) *outError = ERROR_SUCCESS;

        if (!recoveryKey)
        {
            if (outError) *outError = ERROR_INVALID_PARAMETER;
            return false;
        }

        HANDLE hDev = OpenControlDevice(GENERIC_READ | GENERIC_WRITE);
        if (hDev == INVALID_HANDLE_VALUE)
        {
            if (outError) *outError = GetLastError();
            return false;
        }

        SENTRYONE_NONCE_RESPONSE nonceResp = {};
        SENTRYONE_RECOVERY_UNLOCK_REQUEST req = {};
        DWORD bytesReturned = 0;
        BOOL ok = FALSE;
        DWORD err = ERROR_SUCCESS;

        bool lockedNonce = VirtualLock(&nonceResp, sizeof(nonceResp)) != FALSE;
        bool lockedReq = VirtualLock(&req, sizeof(req)) != FALSE;

        ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_GET_SESSION_NONCE,
            nullptr, 0,
            &nonceResp, sizeof(nonceResp),
            &bytesReturned,
            nullptr
        );
        if (!ok)
        {
            err = GetLastError();
            goto Cleanup;
        }
        if (bytesReturned < sizeof(nonceResp) || nonceResp.SessionId == 0)
        {
            ok = FALSE;
            err = ERROR_INVALID_DATA;
            goto Cleanup;
        }

        req.VolumeId = volumeId;
        req.SessionId = nonceResp.SessionId;
        for (size_t i = 0; i < SENTRYONE_RECOVERY_KEY_SIZE; i++)
        {
            req.MaskedRecoveryKey[i] = recoveryKey[i] ^ nonceResp.RecoveryNonce[i];
        }
        SecureZeroMemory(&nonceResp, sizeof(nonceResp));

        ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_UNLOCK_WITH_RECOVERY,
            &req, sizeof(req),
            nullptr, 0,
            &bytesReturned,
            nullptr
        );
        if (!ok)
        {
            err = GetLastError();
        }

    Cleanup:
        SecureZeroMemory(&nonceResp, sizeof(nonceResp));
        SecureZeroMemory(&req, sizeof(req));
        if (lockedNonce) VirtualUnlock(&nonceResp, sizeof(nonceResp));
        if (lockedReq) VirtualUnlock(&req, sizeof(req));
        CloseHandle(hDev);

        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool ResetVolumePassphrase(ULONG volumeId, const char* newPassphraseUtf8, size_t newPassphraseLen, DWORD* outError)
    {
        return SendPassphraseIoctl(IOCTL_SENTRYONE_RESET_PASSPHRASE, volumeId, newPassphraseUtf8, newPassphraseLen, outError);
    }

    static bool SendSimpleOp(DWORD ioctlCode, ULONG volumeId, DWORD* outError)
    {
        if (outError) *outError = ERROR_SUCCESS;

        HANDLE hDev = OpenControlDevice(GENERIC_WRITE | GENERIC_READ);
        if (hDev == INVALID_HANDLE_VALUE)
        {
            if (outError) *outError = GetLastError();
            return false;
        }

        SENTRYONE_VOLUME_OP_REQUEST req = { volumeId };
        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(
            hDev,
            ioctlCode,
            &req, sizeof(req),
            nullptr, 0,
            &bytesReturned,
            nullptr
        );
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(hDev);

        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool LockVolume(ULONG volumeId, DWORD* outError)
    {
        return SendSimpleOp(IOCTL_SENTRYONE_LOCK_VOLUME, volumeId, outError);
    }

    bool UnprotectVolume(ULONG volumeId, DWORD* outError)
    {
        return SendSimpleOp(IOCTL_SENTRYONE_UNPROTECT_VOLUME, volumeId, outError);
    }

    bool BeginTransformSession(
        HANDLE hDev,
        ULONG volumeId,
        bool isProtect,
        const char* passphraseUtf8,
        size_t passphraseLen,
        const UCHAR* recoveryKey,
        SENTRYONE_TRANSFORM_BEGIN_RESPONSE& outInfo,
        DWORD* outError)
    {
        ZeroMemory(&outInfo, sizeof(outInfo));
        if (outError) *outError = ERROR_SUCCESS;

        if (hDev == INVALID_HANDLE_VALUE || hDev == nullptr)
        {
            if (outError) *outError = ERROR_INVALID_HANDLE;
            return false;
        }

        if (isProtect && (!passphraseUtf8 || passphraseLen == 0 || passphraseLen > SENTRYONE_MAX_PASSPHRASE_LEN))
        {
            if (outError) *outError = ERROR_INVALID_PARAMETER;
            return false;
        }

        SENTRYONE_NONCE_RESPONSE nonceResp = {};
        SENTRYONE_TRANSFORM_BEGIN_REQUEST req = {};
        DWORD bytesReturned = 0;
        BOOL ok = FALSE;
        DWORD err = ERROR_SUCCESS;

        bool lockedNonce = VirtualLock(&nonceResp, sizeof(nonceResp)) != FALSE;
        bool lockedReq = VirtualLock(&req, sizeof(req)) != FALSE;

        req.VolumeId = volumeId;
        req.IsProtect = isProtect ? TRUE : FALSE;

        if (isProtect)
        {
            ok = DeviceIoControl(
                hDev,
                IOCTL_SENTRYONE_GET_SESSION_NONCE,
                nullptr, 0,
                &nonceResp, sizeof(nonceResp),
                &bytesReturned,
                nullptr
            );
            if (!ok)
            {
                err = GetLastError();
                goto Cleanup;
            }
            if (bytesReturned < sizeof(nonceResp) || nonceResp.SessionId == 0)
            {
                ok = FALSE;
                err = ERROR_INVALID_DATA;
                goto Cleanup;
            }

            req.SessionId = nonceResp.SessionId;
            req.PassphraseLength = (ULONG)passphraseLen;
            for (size_t i = 0; i < passphraseLen; i++)
            {
                req.MaskedPassphrase[i] = (UCHAR)passphraseUtf8[i] ^ nonceResp.Nonce[i];
            }
            if (recoveryKey != nullptr)
            {
                req.HasRecoveryKey = TRUE;
                for (size_t i = 0; i < SENTRYONE_RECOVERY_KEY_SIZE; i++)
                {
                    req.MaskedRecoveryKey[i] = recoveryKey[i] ^ nonceResp.RecoveryNonce[i];
                }
            }
            SecureZeroMemory(&nonceResp, sizeof(nonceResp));
        }

        bytesReturned = 0;
        ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_BEGIN_TRANSFORM,
            &req, sizeof(req),
            &outInfo, sizeof(outInfo),
            &bytesReturned,
            nullptr
        );
        if (!ok)
        {
            err = GetLastError();
        }
        else if (bytesReturned < sizeof(outInfo))
        {
            ZeroMemory(&outInfo, sizeof(outInfo));
            ok = FALSE;
            err = ERROR_INVALID_DATA;
        }

    Cleanup:
        SecureZeroMemory(&nonceResp, sizeof(nonceResp));
        SecureZeroMemory(&req, sizeof(req));
        if (lockedNonce) VirtualUnlock(&nonceResp, sizeof(nonceResp));
        if (lockedReq) VirtualUnlock(&req, sizeof(req));

        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool TransformSessionRange(
        HANDLE hDev,
        ULONG volumeId,
        ULONGLONG offset,
        ULONGLONG length,
        bool encrypt,
        SENTRYONE_TRANSFORM_RANGE_RESPONSE& outResult,
        DWORD* outError)
    {
        ZeroMemory(&outResult, sizeof(outResult));
        if (outError) *outError = ERROR_SUCCESS;

        if (hDev == INVALID_HANDLE_VALUE || hDev == nullptr)
        {
            if (outError) *outError = ERROR_INVALID_HANDLE;
            return false;
        }

        SENTRYONE_TRANSFORM_RANGE_REQUEST req = {};
        req.VolumeId = volumeId;
        req.Encrypt = encrypt ? TRUE : FALSE;
        req.Offset = offset;
        req.Length = length;

        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_TRANSFORM_RANGE,
            &req, sizeof(req),
            &outResult, sizeof(outResult),
            &bytesReturned,
            nullptr
        );
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (ok && bytesReturned < sizeof(outResult))
        {
            ZeroMemory(&outResult, sizeof(outResult));
            ok = FALSE;
            err = ERROR_INVALID_DATA;
        }

        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool EndTransformSession(
        HANDLE hDev,
        ULONG volumeId,
        bool commit,
        DWORD* outError)
    {
        if (outError) *outError = ERROR_SUCCESS;

        if (hDev == INVALID_HANDLE_VALUE || hDev == nullptr)
        {
            if (outError) *outError = ERROR_INVALID_HANDLE;
            return false;
        }

        SENTRYONE_TRANSFORM_END_REQUEST req = {};
        req.VolumeId = volumeId;
        req.Commit = commit ? TRUE : FALSE;

        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(
            hDev,
            IOCTL_SENTRYONE_END_TRANSFORM,
            &req, sizeof(req),
            nullptr, 0,
            &bytesReturned,
            nullptr
        );
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool LockVolumeHandle(const SENTRYONE_VOLUME_INFO& vol, HANDLE* outLockedHandle, DWORD* outError)
    {
        if (outLockedHandle) *outLockedHandle = INVALID_HANDLE_VALUE;
        if (outError) *outError = ERROR_SUCCESS;

        std::wstring path = BuildVolumeWin32Path(vol);
        HANDLE hVol = CreateFileW(
            path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (hVol == INVALID_HANDLE_VALUE)
        {
            if (outError) *outError = GetLastError();
            return false;
        }

        DWORD bytesReturned = 0;
        if (!DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytesReturned, nullptr))
        {
            DWORD lockErr = GetLastError();
            CloseHandle(hVol);
            if (outError) *outError = lockErr;
            return false;
        }

        if (outLockedHandle)
        {
            *outLockedHandle = hVol;
        }
        else
        {
            DeviceIoControl(hVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytesReturned, nullptr);
            CloseHandle(hVol);
        }
        return true;
    }

    bool DismountVolumeHandle(HANDLE hLockedHandle, DWORD* outError)
    {
        if (outError) *outError = ERROR_SUCCESS;
        if (hLockedHandle == INVALID_HANDLE_VALUE || hLockedHandle == nullptr)
        {
            if (outError) *outError = ERROR_INVALID_HANDLE;
            return false;
        }

        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(hLockedHandle, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytesReturned, nullptr);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool LockAndDismountVolume(const SENTRYONE_VOLUME_INFO& vol, HANDLE* outLockedHandle, DWORD* outError)
    {
        HANDLE hVol = INVALID_HANDLE_VALUE;
        if (!LockVolumeHandle(vol, &hVol, outError))
            return false;

        if (!DismountVolumeHandle(hVol, outError))
        {
            DWORD br = 0;
            DeviceIoControl(hVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
            CloseHandle(hVol);
            return false;
        }

        if (outLockedHandle)
        {
            *outLockedHandle = hVol;
        }
        else
        {
            DWORD br = 0;
            DeviceIoControl(hVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
            CloseHandle(hVol);
        }
        return true;
    }

    bool DismountVolume(const SENTRYONE_VOLUME_INFO& vol, DWORD* outError)
    {
        return LockAndDismountVolume(vol, nullptr, outError);
    }

    bool GetVolumeSizeBytes(const SENTRYONE_VOLUME_INFO& vol, ULONGLONG& outBytes, DWORD* outError)
    {
        outBytes = 0;
        if (outError) *outError = ERROR_SUCCESS;

        std::wstring path = BuildVolumeWin32Path(vol);
        HANDLE hVol = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (hVol == INVALID_HANDLE_VALUE)
        {
            if (outError) *outError = GetLastError();
            return false;
        }

        GET_LENGTH_INFORMATION lenInfo = {};
        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(
            hVol,
            IOCTL_DISK_GET_LENGTH_INFO,
            nullptr, 0,
            &lenInfo, sizeof(lenInfo),
            &bytesReturned,
            nullptr
        );
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(hVol);

        if (ok && lenInfo.Length.QuadPart > 0)
        {
            outBytes = (ULONGLONG)lenInfo.Length.QuadPart;
        }

        if (outError) *outError = err;
        return ok != FALSE;
    }

    bool GetVolumeLabelAndFs(LPCWSTR mountPoint, std::wstring& outLabel, std::wstring& outFs)
    {
        outLabel.clear();
        outFs.clear();

        WCHAR root[4];
        if (!NormalizeDriveRoot(mountPoint, root))
            return false;

        WCHAR labelBuf[MAX_PATH + 1] = {};
        WCHAR fsBuf[MAX_PATH + 1] = {};
        BOOL ok = GetVolumeInformationW(
            root,
            labelBuf, MAX_PATH,
            nullptr, nullptr, nullptr,
            fsBuf, MAX_PATH
        );
        if (ok)
        {
            outLabel = labelBuf;
            outFs = fsBuf;
        }
        return ok != FALSE;
    }

    void NotifyShellDriveChanged(LPCWSTR mountPoint)
    {
        WCHAR root[4];
        if (NormalizeDriveRoot(mountPoint, root))
        {
            SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, root, nullptr);
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, root, nullptr);
        }
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
    }

    void OpenDriveInExplorer(LPCWSTR mountPoint)
    {
        WCHAR root[4];
        if (!NormalizeDriveRoot(mountPoint, root))
            return;

        // Launch explorer.exe directly so we don't recurse through Drive default verb overrides
        WCHAR args[32];
        wsprintfW(args, L"\"%s\"", root);
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args, nullptr, SW_SHOWNORMAL);
    }

    const char* StateToLabel(SENTRYONE_VOLUME_STATE state)
    {
        switch (state)
        {
        case SentryOneStateUnprotected:       return "Unprotected";
        case SentryOneStateProtectedUnlocked: return "Protected (Unlocked)";
        case SentryOneStateProtectedLocked:   return "Protected (Locked)";
        default:                              return "Unknown";
        }
    }

    std::string FormatWin32Error(DWORD err)
    {
        if (err == ERROR_SUCCESS)
            return "Success";
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return "SentryDrv control device not found. Verify SentryDrv.sys is loaded.";
        if (err == ERROR_ACCESS_DENIED)
            return "Access denied. Run SentryGui as Administrator.";
        if (err == ERROR_INVALID_PASSWORD || err == ERROR_WRONG_PASSWORD)
            return "Incorrect passphrase.";

        LPSTR msgBuf = nullptr;
        DWORD len = FormatMessageA(
            FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
            nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
            (LPSTR)&msgBuf, 0, nullptr
        );
        std::string result;
        if (len > 0 && msgBuf)
        {
            result.assign(msgBuf, len);
            while (!result.empty() && (result.back() == '\r' || result.back() == '\n' || result.back() == ' '))
                result.pop_back();
            LocalFree(msgBuf);
        }
        else
        {
            char tmp[64];
            wsprintfA(tmp, "Windows error %lu", err);
            result = tmp;
        }
        return result;
    }
}
