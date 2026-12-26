#include "VolumeProgress.h"

#include <shlobj.h>
#include <shldisp.h>
#include <winioctl.h>
#include <string>

#pragma comment(lib, "ole32.lib")

namespace SentryProgress
{
    static constexpr ULONGLONG kHeaderSize = 4096ULL;
    static constexpr ULONGLONG kReservedTail = kHeaderSize * 2ULL;

    struct ProgressDialogGuard
    {
        IProgressDialog* Dialog = nullptr;
        bool ComInit = false;

        ProgressDialogGuard()
        {
            HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ComInit = SUCCEEDED(hrCo);
        }

        bool Start(HWND hwndParent, LPCWSTR title, LPCWSTR initialLine)
        {
            HRESULT hr = CoCreateInstance(
                CLSID_ProgressDialog,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&Dialog)
            );
            if (FAILED(hr) || !Dialog)
                return false;

            Dialog->SetTitle(title);
            Dialog->SetLine(1, initialLine, FALSE, nullptr);
            Dialog->SetLine(2, L"Please wait...", FALSE, nullptr);

            hr = Dialog->StartProgressDialog(
                hwndParent,
                nullptr,
                PROGDLG_NORMAL | PROGDLG_MARQUEEPROGRESS | PROGDLG_NOCANCEL | PROGDLG_NOMINIMIZE,
                nullptr
            );
            return SUCCEEDED(hr);
        }

        void Update(LPCWSTR line1, LPCWSTR line2)
        {
            if (!Dialog) return;
            if (line1) Dialog->SetLine(1, line1, FALSE, nullptr);
            if (line2) Dialog->SetLine(2, line2, FALSE, nullptr);
        }

        void Close()
        {
            if (Dialog)
            {
                Dialog->StopProgressDialog();
                Dialog->Release();
                Dialog = nullptr;
            }
        }

        ~ProgressDialogGuard()
        {
            Close();
            if (ComInit)
            {
                CoUninitialize();
            }
        }
    };

    static bool NormalizeMountRoot(LPCWSTR mountPoint, std::wstring& outRoot)
    {
        outRoot.clear();
        if (!mountPoint || !mountPoint[0])
            return false;

        WCHAR driveRoot[4] = {};
        if (SentryClient::NormalizeDriveRoot(mountPoint, driveRoot))
        {
            outRoot = driveRoot;
            return true;
        }

        outRoot = mountPoint;
        if (outRoot.back() != L'\\' && outRoot.back() != L'/')
            outRoot += L'\\';
        return true;
    }

    // Reserves the trailing 8KB (primary + backup SentryOne headers) BEFORE
    // SentryDrv writes to the tail of the physical volume.
    // On NTFS, FSCTL_SHRINK_VOLUME moves NTFS's backup boot sector out of the last 8KB
    // so the filesystem stays 100% intact and never prompts to format.
    static bool ReserveTailSpaceOnFilesystem(
        const SENTRYONE_VOLUME_INFO& vol,
        const std::wstring& mountRoot,
        bool hasMount,
        DWORD& outError,
        std::string& outMsg)
    {
        outError = ERROR_SUCCESS;
        outMsg.clear();

        if (!hasMount)
            return true;

        ULONGLONG physicalLength = 0;
        if (!SentryClient::GetVolumeSizeBytes(vol, physicalLength, &outError))
        {
            outMsg = "Failed to query volume length: " + SentryClient::FormatWin32Error(outError);
            return false;
        }
        if (physicalLength < 64ULL * 1024ULL)
        {
            outError = ERROR_INVALID_PARAMETER;
            outMsg = "Volume is too small to protect with SentryOne.";
            return false;
        }

        ULONGLONG tailBase = physicalLength & ~(kHeaderSize - 1ULL);
        ULONGLONG targetUsable = tailBase - kReservedTail;

        ULARGE_INTEGER totalBytes = {};
        ULARGE_INTEGER freeBytes = {};
        if (!GetDiskFreeSpaceExW(mountRoot.c_str(), &freeBytes, &totalBytes, nullptr))
        {
            // RAW / unformatted volume: nothing to shrink, safe to place tail headers directly
            return true;
        }

        if (totalBytes.QuadPart <= targetUsable)
        {
            // Filesystem already fits strictly inside [0, targetUsable)
            return true;
        }

        WCHAR fsName[64] = {};
        GetVolumeInformationW(mountRoot.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fsName, ARRAYSIZE(fsName));

        if (_wcsicmp(fsName, L"NTFS") != 0)
        {
            // Non-NTFS (e.g., FAT32/exFAT): backup boot sector is at the start of the volume, not the tail.
            // Require a comfortable free-space margin before claiming the last 8KB.
            if (freeBytes.QuadPart < 16ULL * 1024ULL * 1024ULL)
            {
                outError = ERROR_DISK_FULL;
                outMsg = "Not enough free space on this volume to safely reserve 8 KB for SentryOne headers.";
                return false;
            }
            return true;
        }

        DWORD sectorsPerCluster = 0;
        DWORD bytesPerSector = 0;
        if (!GetDiskFreeSpaceW(mountRoot.c_str(), &sectorsPerCluster, &bytesPerSector, nullptr, nullptr) ||
            sectorsPerCluster == 0 || bytesPerSector == 0)
        {
            outError = GetLastError();
            outMsg = "Failed to query NTFS cluster geometry: " + SentryClient::FormatWin32Error(outError);
            return false;
        }

        ULONGLONG clusterSize = (ULONGLONG)sectorsPerCluster * (ULONGLONG)bytesPerSector;
        ULONGLONG newFsBytes = (targetUsable / clusterSize) * clusterSize;
        if (newFsBytes == 0 || newFsBytes >= totalBytes.QuadPart)
        {
            return true;
        }

        LONGLONG newNumberOfSectors = (LONGLONG)(newFsBytes / (ULONGLONG)bytesPerSector);
        std::wstring volPath = SentryClient::BuildVolumeWin32Path(vol);

        HANDLE hVol = CreateFileW(
            volPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (hVol == INVALID_HANDLE_VALUE)
        {
            outError = GetLastError();
            outMsg = "Failed to open volume to reserve header space: " + SentryClient::FormatWin32Error(outError);
            return false;
        }

        SHRINK_VOLUME_INFORMATION shrinkReq = {};
        shrinkReq.ShrinkRequestType = ShrinkPrepare;
        shrinkReq.Flags = 0;
        shrinkReq.NewNumberOfSectors = newNumberOfSectors;

        DWORD br = 0;
        if (!DeviceIoControl(hVol, FSCTL_SHRINK_VOLUME, &shrinkReq, sizeof(shrinkReq), nullptr, 0, &br, nullptr))
        {
            outError = GetLastError();
            CloseHandle(hVol);
            outMsg = "Failed to shrink NTFS by 8 KB for SentryOne headers (free space or defragment tail files): " +
                     SentryClient::FormatWin32Error(outError);
            return false;
        }

        shrinkReq.ShrinkRequestType = ShrinkCommit;
        shrinkReq.NewNumberOfSectors = 0;
        if (!DeviceIoControl(hVol, FSCTL_SHRINK_VOLUME, &shrinkReq, sizeof(shrinkReq), nullptr, 0, &br, nullptr))
        {
            outError = GetLastError();
            shrinkReq.ShrinkRequestType = ShrinkAbort;
            DeviceIoControl(hVol, FSCTL_SHRINK_VOLUME, &shrinkReq, sizeof(shrinkReq), nullptr, 0, &br, nullptr);
            CloseHandle(hVol);
            outMsg = "Failed to commit NTFS shrink for SentryOne headers: " + SentryClient::FormatWin32Error(outError);
            return false;
        }

        CloseHandle(hVol);
        return true;
    }

    static VolumeMigrationResult RunInPlaceTransform(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol,
        bool isProtect,
        const char* passphraseUtf8,
        size_t passphraseLen)
    {
        VolumeMigrationResult result;
        if (isProtect && SentryClient::IsSystemDrive(vol.MountPoint))
        {
            result.ErrorCode = ERROR_ACCESS_DENIED;
            result.Message = "Protecting the Windows system drive is blocked to prevent an unbootable system.";
            return result;
        }

        std::wstring mountRoot;
        bool hasMount = NormalizeMountRoot(vol.MountPoint, mountRoot);

        std::wstring title = isProtect ? L"SentryOne — Protecting Drive " : L"SentryOne — Removing Protection from ";
        title += hasMount ? mountRoot : vol.DeviceName;

        ProgressDialogGuard dlg;
        dlg.Start(
            hwndParent,
            title.c_str(),
            isProtect ? L"Preparing volume header space..." : L"Preparing volume for decryption..."
        );

        // 1. On Protect, shrink NTFS by 8KB so its backup boot sector moves safely
        //    below our dual tail headers [tailBase - 8KB, tailBase).
        if (isProtect)
        {
            DWORD shrinkErr = ERROR_SUCCESS;
            std::string shrinkMsg;
            if (!ReserveTailSpaceOnFilesystem(vol, mountRoot, hasMount, shrinkErr, shrinkMsg))
            {
                result.ErrorCode = shrinkErr;
                result.Message = shrinkMsg;
                return result;
            }
        }

        // 2. Acquire exclusive volume lock & dismount so all dirty filesystem pages
        //    are flushed to disk and no concurrent I/O occurs during transformation.
        dlg.Update(
            isProtect ? L"Locking and dismounting volume..." : L"Locking and dismounting volume...",
            hasMount ? mountRoot.c_str() : vol.DeviceName
        );

        HANDLE hLockedVol = INVALID_HANDLE_VALUE;
        DWORD dismountErr = ERROR_SUCCESS;
        if (!SentryClient::LockAndDismountVolume(vol, &hLockedVol, &dismountErr))
        {
            result.ErrorCode = dismountErr;
            result.Message = "Could not lock and dismount the volume (close open apps/Explorer windows on this drive and retry): " +
                             SentryClient::FormatWin32Error(dismountErr);
            return result;
        }

        // 3. Kernel-side atomic in-place AES-256-XTS encryption/decryption + dual tail header update.
        //    Rolls back automatically if any chunk I/O fails.
        dlg.Update(
            isProtect ? L"Encrypting volume in-place with AES-256-XTS..." : L"Decrypting volume in-place...",
            L"Do not disconnect the drive or power off..."
        );

        DWORD opErr = ERROR_SUCCESS;
        bool opOk = isProtect
            ? SentryClient::ProtectVolume(vol.VolumeId, passphraseUtf8, passphraseLen, &opErr)
            : SentryClient::UnprotectVolume(vol.VolumeId, &opErr);

        if (hLockedVol != INVALID_HANDLE_VALUE)
        {
            DWORD br = 0;
            DeviceIoControl(hLockedVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
            DeviceIoControl(hLockedVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
            CloseHandle(hLockedVol);
        }

        if (!opOk)
        {
            result.ErrorCode = opErr;
            result.Message = (isProtect ? "Failed to protect volume (rolled back safely): "
                                        : "Failed to unprotect volume (rolled back safely): ") +
                             SentryClient::FormatWin32Error(opErr);
            return result;
        }

        SentryClient::NotifyShellDriveChanged(vol.MountPoint);

        dlg.Update(
            isProtect ? L"Drive is now protected with AES-256-XTS." : L"Drive protection removed.",
            L"Complete"
        );

        result.Success = true;
        result.Message = isProtect
            ? "Volume encrypted in-place with AES-256-XTS. All files and formatting remain intact."
            : "Volume decrypted in-place and protection removed. All files remain intact.";
        return result;
    }

    VolumeMigrationResult ProtectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol,
        const char* passphraseUtf8,
        size_t passphraseLen)
    {
        return RunInPlaceTransform(hwndParent, vol, true, passphraseUtf8, passphraseLen);
    }

    VolumeMigrationResult UnprotectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol)
    {
        return RunInPlaceTransform(hwndParent, vol, false, nullptr, 0);
    }
}
