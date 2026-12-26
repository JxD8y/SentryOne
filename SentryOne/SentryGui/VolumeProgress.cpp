#include "VolumeProgress.h"

#include <shlobj.h>
#include <shldisp.h>
#include <winioctl.h>
#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#pragma comment(lib, "ole32.lib")

namespace SentryProgress
{
    static constexpr ULONGLONG kHeaderSize = 4096ULL;
    static constexpr ULONGLONG kReservedTail = kHeaderSize * 2ULL;
    static constexpr ULONGLONG kSectorSize = 512ULL;
    static constexpr ULONGLONG kMinVolumeSize = 64ULL * 1024ULL;
    static constexpr ULONGLONG kRangeBatchSize = 4ULL * 1024ULL * 1024ULL; // 4 MB per IOCTL for smooth progress
    static constexpr ULONGLONG kMetadataHeadBytes = 64ULL * 1024ULL;
    static constexpr size_t    kBitmapChunkBytes = 1024ULL * 1024ULL;      // 1 MB bitmap query buffer

    struct ByteExtent
    {
        ULONGLONG Offset;
        ULONGLONG Length;
    };

    static std::wstring FormatBytesW(ULONGLONG bytes)
    {
        const wchar_t* units[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
        double val = (double)bytes;
        int idx = 0;
        while (val >= 1024.0 && idx < 4)
        {
            val /= 1024.0;
            idx++;
        }
        wchar_t buf[64] = {};
        if (idx == 0)
            swprintf_s(buf, L"%llu %s", bytes, units[idx]);
        else
            swprintf_s(buf, L"%.1f %s", val, units[idx]);
        return buf;
    }

    static std::wstring FormatDriveDisplay(const SENTRYONE_VOLUME_INFO& vol, const std::wstring& mountRoot, bool hasMount)
    {
        if (hasMount && mountRoot.size() >= 2)
        {
            if (mountRoot.size() == 3 && mountRoot[1] == L':' && mountRoot[2] == L'\\')
            {
                std::wstring s = L"Drive ";
                s += mountRoot[0];
                s += L":";
                return s;
            }
            return mountRoot;
        }
        return vol.DeviceName;
    }

    struct ProgressDialogGuard
    {
        IProgressDialog* Dialog = nullptr;
        bool ComInit = false;

        ProgressDialogGuard()
        {
            HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ComInit = SUCCEEDED(hrCo);
        }

        bool Start(HWND hwndParent, LPCWSTR title, LPCWSTR line1, LPCWSTR line2, LPCWSTR cancelMsg)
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
            if (cancelMsg) Dialog->SetCancelMsg(cancelMsg, nullptr);
            if (line1) Dialog->SetLine(1, line1, FALSE, nullptr);
            if (line2) Dialog->SetLine(2, line2, FALSE, nullptr);

            hr = Dialog->StartProgressDialog(
                hwndParent,
                nullptr,
                PROGDLG_NORMAL | PROGDLG_AUTOTIME | PROGDLG_NOMINIMIZE,
                nullptr
            );
            if (SUCCEEDED(hr))
            {
                Dialog->SetProgress64(0, 100);
            }
            return SUCCEEDED(hr);
        }

        void UpdateLines(LPCWSTR line1, LPCWSTR line2)
        {
            if (!Dialog) return;
            if (line1) Dialog->SetLine(1, line1, FALSE, nullptr);
            if (line2) Dialog->SetLine(2, line2, FALSE, nullptr);
        }

        void SetProgress(ULONGLONG completed, ULONGLONG total)
        {
            if (!Dialog) return;
            if (total == 0) total = 1;
            if (completed > total) completed = total;
            Dialog->SetProgress64(completed, total);
        }

        void ResetTimer()
        {
            if (Dialog) Dialog->Timer(PDTIMER_RESET, nullptr);
        }

        bool HasUserCancelled() const
        {
            return Dialog && Dialog->HasUserCancelled() != FALSE;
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

    static ULONGLONG AlignDown(ULONGLONG value, ULONGLONG alignment)
    {
        return value & ~(alignment - 1ULL);
    }

    static ULONGLONG AlignUp(ULONGLONG value, ULONGLONG alignment)
    {
        ULONGLONG rem = value % alignment;
        if (rem == 0) return value;
        if (value > ULLONG_MAX - (alignment - rem)) return value;
        return value + (alignment - rem);
    }

    static void CoalesceAndClampExtents(std::vector<ByteExtent>& extents, ULONGLONG maxLength)
    {
        std::vector<ByteExtent> aligned;
        aligned.reserve(extents.size());

        for (const auto& e : extents)
        {
            if (e.Length == 0 || e.Offset >= maxLength)
                continue;

            ULONGLONG rawEnd = (e.Length > maxLength - e.Offset) ? maxLength : (e.Offset + e.Length);
            ULONGLONG start = AlignDown(e.Offset, kSectorSize);
            ULONGLONG end = AlignUp(rawEnd, kSectorSize);
            if (end > maxLength)
                end = AlignDown(maxLength, kSectorSize);
            if (end > start)
                aligned.push_back({ start, end - start });
        }

        if (aligned.empty())
        {
            extents.clear();
            return;
        }

        std::sort(aligned.begin(), aligned.end(), [](const ByteExtent& a, const ByteExtent& b) {
            if (a.Offset != b.Offset) return a.Offset < b.Offset;
            return a.Length < b.Length;
        });

        std::vector<ByteExtent> merged;
        merged.reserve(aligned.size());
        merged.push_back(aligned[0]);

        for (size_t i = 1; i < aligned.size(); i++)
        {
            ByteExtent& last = merged.back();
            ULONGLONG lastEnd = last.Offset + last.Length;
            ULONGLONG curEnd = aligned[i].Offset + aligned[i].Length;
            if (aligned[i].Offset <= lastEnd)
            {
                if (curEnd > lastEnd)
                    last.Length = curEnd - last.Offset;
            }
            else
            {
                merged.push_back(aligned[i]);
            }
        }

        extents.swap(merged);
    }

    static bool QueryNtfsVolumeData(HANDLE hVol, NTFS_VOLUME_DATA_BUFFER& outData)
    {
        ZeroMemory(&outData, sizeof(outData));
        DWORD br = 0;
        return DeviceIoControl(
            hVol,
            FSCTL_GET_NTFS_VOLUME_DATA,
            nullptr, 0,
            &outData, sizeof(outData),
            &br,
            nullptr
        ) != FALSE && br >= sizeof(outData);
    }

    // Enumerates allocated (used) byte extents from the mounted filesystem's volume bitmap.
    // Accounts for FAT32/exFAT reserved/FAT regions via FSCTL_GET_RETRIEVAL_POINTER_BASE
    // and NTFS's trailing backup boot sector via FSCTL_GET_NTFS_VOLUME_DATA.
    static bool QueryUsedByteExtents(
        HANDLE hVol,
        const std::wstring& mountRoot,
        bool hasMount,
        const std::wstring& fsName,
        ULONGLONG limitLength,
        std::vector<ByteExtent>& outExtents,
        bool& outUsedBitmap,
        bool* outTailClusterAllocated = nullptr,
        ULONGLONG tailCheckStart = 0,
        ULONGLONG tailCheckEnd = 0)
    {
        outExtents.clear();
        outUsedBitmap = false;
        if (outTailClusterAllocated) *outTailClusterAllocated = false;

        if (!hasMount || hVol == INVALID_HANDLE_VALUE || limitLength == 0)
            return false;

        bool isNtfs = (_wcsicmp(fsName.c_str(), L"NTFS") == 0);
        ULONGLONG bytesPerSector = 0;
        ULONGLONG bytesPerCluster = 0;
        ULONGLONG ntfsDataEndBytes = 0;
        ULONGLONG ntfsBackupBootStart = 0;
        ULONGLONG ntfsBackupBootEnd = 0;

        if (isNtfs)
        {
            NTFS_VOLUME_DATA_BUFFER ntfsData = {};
            if (!QueryNtfsVolumeData(hVol, ntfsData) ||
                ntfsData.BytesPerSector == 0 ||
                ntfsData.BytesPerCluster == 0)
            {
                return false;
            }
            bytesPerSector = (ULONGLONG)ntfsData.BytesPerSector;
            bytesPerCluster = (ULONGLONG)ntfsData.BytesPerCluster;
            if (ntfsData.TotalClusters.QuadPart > 0)
                ntfsDataEndBytes = (ULONGLONG)ntfsData.TotalClusters.QuadPart * bytesPerCluster;
            if (ntfsData.NumberSectors.QuadPart > 0)
            {
                ntfsBackupBootStart = (ULONGLONG)ntfsData.NumberSectors.QuadPart * bytesPerSector;
                ntfsBackupBootEnd = ntfsBackupBootStart + bytesPerSector;
            }
        }
        else
        {
            DWORD spc = 0;
            DWORD bps = 0;
            if (!GetDiskFreeSpaceW(mountRoot.c_str(), &spc, &bps, nullptr, nullptr) || spc == 0 || bps == 0)
                return false;
            bytesPerSector = (ULONGLONG)bps;
            bytesPerCluster = (ULONGLONG)spc * (ULONGLONG)bps;
        }

        // Determine where LCN 0 begins relative to byte offset 0 of the volume.
        // NTFS: 0. FAT32/exFAT: after boot sectors, reserved sectors, and FAT tables.
        ULONGLONG fileAreaOffsetBytes = 0;
        RETRIEVAL_POINTER_BASE rpb = {};
        DWORD br = 0;
        BOOL hasRpb = DeviceIoControl(
            hVol,
            FSCTL_GET_RETRIEVAL_POINTER_BASE,
            nullptr, 0,
            &rpb, sizeof(rpb),
            &br,
            nullptr
        );
        if (hasRpb && br >= sizeof(rpb) && rpb.FileAreaOffset.QuadPart >= 0)
        {
            fileAreaOffsetBytes = (ULONGLONG)rpb.FileAreaOffset.QuadPart * bytesPerSector;
        }
        else if (!isNtfs)
        {
            // Cannot determine FAT/exFAT cluster heap base safely; fall back to zero-skipping scan.
            return false;
        }

        std::vector<BYTE> buffer(kBitmapChunkBytes);
        STARTING_LCN_INPUT_BUFFER input = {};
        input.StartingLcn.QuadPart = 0;

        ULONGLONG runStartByte = 0;
        ULONGLONG runLenBytes = 0;
        bool inRun = false;
        bool gotAnyBitmap = false;

        for (;;)
        {
            br = 0;
            BOOL ok = DeviceIoControl(
                hVol,
                FSCTL_GET_VOLUME_BITMAP,
                &input, sizeof(input),
                buffer.data(), (DWORD)buffer.size(),
                &br,
                nullptr
            );
            DWORD err = ok ? ERROR_SUCCESS : GetLastError();
            if (!ok && err != ERROR_MORE_DATA)
            {
                if (!gotAnyBitmap)
                    return false;
                break;
            }

            if (br < offsetof(VOLUME_BITMAP_BUFFER, Buffer))
                return false;

            auto* bmp = reinterpret_cast<const VOLUME_BITMAP_BUFFER*>(buffer.data());
            if (bmp->StartingLcn.QuadPart < 0 || bmp->BitmapSize.QuadPart < 0)
                break;

            ULONGLONG startLcn = (ULONGLONG)bmp->StartingLcn.QuadPart;
            ULONGLONG totalRemaining = (ULONGLONG)bmp->BitmapSize.QuadPart;
            ULONGLONG availBytes = (ULONGLONG)(br - offsetof(VOLUME_BITMAP_BUFFER, Buffer));
            ULONGLONG availBits = availBytes * 8ULL;
            ULONGLONG bitsToRead = (totalRemaining < availBits) ? totalRemaining : availBits;
            if (bitsToRead == 0)
                break;

            gotAnyBitmap = true;

            for (ULONGLONG bitIdx = 0; bitIdx < bitsToRead; bitIdx++)
            {
                bool allocated = (bmp->Buffer[bitIdx >> 3] & (1U << (bitIdx & 7))) != 0;
                if (allocated)
                {
                    ULONGLONG lcn = startLcn + bitIdx;
                    ULONGLONG byteOffset = fileAreaOffsetBytes + (lcn * bytesPerCluster);
                    ULONGLONG byteEnd = byteOffset + bytesPerCluster;

                    if (outTailClusterAllocated && tailCheckEnd > tailCheckStart)
                    {
                        if (byteOffset < tailCheckEnd && byteEnd > tailCheckStart)
                            *outTailClusterAllocated = true;
                    }

                    if (!inRun)
                    {
                        inRun = true;
                        runStartByte = byteOffset;
                        runLenBytes = bytesPerCluster;
                    }
                    else if (runStartByte + runLenBytes == byteOffset)
                    {
                        runLenBytes += bytesPerCluster;
                    }
                    else
                    {
                        outExtents.push_back({ runStartByte, runLenBytes });
                        runStartByte = byteOffset;
                        runLenBytes = bytesPerCluster;
                    }
                }
                else if (inRun)
                {
                    outExtents.push_back({ runStartByte, runLenBytes });
                    inRun = false;
                }
            }

            if (ok || err != ERROR_MORE_DATA || bitsToRead >= totalRemaining)
                break;

            LONGLONG nextLcn = bmp->StartingLcn.QuadPart + (LONGLONG)bitsToRead;
            if (nextLcn <= input.StartingLcn.QuadPart)
                break;
            input.StartingLcn.QuadPart = nextLcn;
        }

        if (inRun)
        {
            outExtents.push_back({ runStartByte, runLenBytes });
        }

        if (!gotAnyBitmap)
            return false;

        // Always include filesystem boot sector / header / FAT tables region
        if (fileAreaOffsetBytes > 0)
            outExtents.push_back({ 0, fileAreaOffsetBytes });
        else
            outExtents.push_back({ 0, (kMetadataHeadBytes < limitLength) ? kMetadataHeadBytes : limitLength });

        // Explicitly include NTFS backup boot sector (which sits beyond TotalClusters * BytesPerCluster)
        if (isNtfs && ntfsBackupBootEnd > ntfsBackupBootStart)
        {
            ULONGLONG tailStart = (ntfsDataEndBytes > 0 && ntfsDataEndBytes < ntfsBackupBootStart)
                ? ntfsDataEndBytes
                : ntfsBackupBootStart;
            outExtents.push_back({ tailStart, ntfsBackupBootEnd - tailStart });
        }

        CoalesceAndClampExtents(outExtents, limitLength);
        outUsedBitmap = true;
        return true;
    }

    // Reserves the trailing 8KB (primary + backup SentryOne headers) BEFORE
    // SentryDrv writes to the tail of the physical volume.
    // On NTFS, verifies/shrinks via FSCTL_GET_NTFS_VOLUME_DATA + FSCTL_SHRINK_VOLUME
    // so NTFS's backup boot sector at (NumberSectors * BytesPerSector) sits strictly
    // below targetUsable and can NEVER collide with SentryOne's tail headers.
    static bool ReserveTailSpaceOnFilesystem(
        const SENTRYONE_VOLUME_INFO& vol,
        const std::wstring& mountRoot,
        bool hasMount,
        const std::wstring& fsName,
        ULONGLONG& outPhysicalLength,
        ULONGLONG& outTargetUsable,
        DWORD& outError,
        std::string& outMsg)
    {
        outPhysicalLength = 0;
        outTargetUsable = 0;
        outError = ERROR_SUCCESS;
        outMsg.clear();

        if (!SentryClient::GetVolumeSizeBytes(vol, outPhysicalLength, &outError))
        {
            outMsg = "Failed to query volume length: " + SentryClient::FormatWin32Error(outError);
            return false;
        }
        if (outPhysicalLength < kMinVolumeSize)
        {
            outError = ERROR_INVALID_PARAMETER;
            outMsg = "Volume is too small to protect with SentryOne.";
            return false;
        }

        ULONGLONG tailBase = outPhysicalLength & ~(kHeaderSize - 1ULL);
        outTargetUsable = tailBase - kReservedTail;

        if (!hasMount)
            return true;

        // RAW / unformatted volume: nothing to shrink, safe to place tail headers directly.
        if (fsName.empty())
            return true;

        std::wstring volPath = SentryClient::BuildVolumeWin32Path(vol);

        if (_wcsicmp(fsName.c_str(), L"NTFS") == 0)
        {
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
                outMsg = "Failed to open NTFS volume to verify header space: " + SentryClient::FormatWin32Error(outError);
                return false;
            }

            NTFS_VOLUME_DATA_BUFFER ntfsData = {};
            if (!QueryNtfsVolumeData(hVol, ntfsData) ||
                ntfsData.BytesPerSector == 0 ||
                ntfsData.BytesPerCluster == 0 ||
                ntfsData.NumberSectors.QuadPart <= 0)
            {
                outError = GetLastError();
                CloseHandle(hVol);
                outMsg = "Failed to query NTFS geometry before protecting: " + SentryClient::FormatWin32Error(outError);
                return false;
            }

            ULONGLONG bps = (ULONGLONG)ntfsData.BytesPerSector;
            ULONGLONG clusterSize = (ULONGLONG)ntfsData.BytesPerCluster;
            ULONGLONG ntfsEndBytes = ((ULONGLONG)ntfsData.NumberSectors.QuadPart + 1ULL) * bps;

            if (ntfsEndBytes <= outTargetUsable)
            {
                CloseHandle(hVol);
                return true;
            }

            // Ensure (NewNumberOfSectors + 1) * bps <= outTargetUsable by subtracting bps
            // before flooring to a cluster boundary. That guarantees NTFS's relocated backup
            // boot sector stays strictly below our backup header at outTargetUsable.
            if (outTargetUsable <= bps + clusterSize)
            {
                CloseHandle(hVol);
                outError = ERROR_INVALID_PARAMETER;
                outMsg = "NTFS volume is too small to reserve space for SentryOne headers.";
                return false;
            }

            ULONGLONG newFsBytes = ((outTargetUsable - bps) / clusterSize) * clusterSize;
            LONGLONG newNumberOfSectors = (LONGLONG)(newFsBytes / bps);

            SHRINK_VOLUME_INFORMATION shrinkReq = {};
            shrinkReq.ShrinkRequestType = ShrinkPrepare;
            shrinkReq.Flags = 0;
            shrinkReq.NewNumberOfSectors = newNumberOfSectors;

            DWORD br = 0;
            if (!DeviceIoControl(hVol, FSCTL_SHRINK_VOLUME, &shrinkReq, sizeof(shrinkReq), nullptr, 0, &br, nullptr))
            {
                outError = GetLastError();
                CloseHandle(hVol);
                outMsg = "Failed to shrink NTFS to reserve space for SentryOne headers (free space or defragment tail files): " +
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

            // Re-verify NTFS's final end boundary so we NEVER overwrite its backup boot sector.
            NTFS_VOLUME_DATA_BUFFER afterData = {};
            bool verified = QueryNtfsVolumeData(hVol, afterData) &&
                            afterData.BytesPerSector > 0 &&
                            afterData.NumberSectors.QuadPart > 0 &&
                            (((ULONGLONG)afterData.NumberSectors.QuadPart + 1ULL) * (ULONGLONG)afterData.BytesPerSector <= outTargetUsable);
            CloseHandle(hVol);

            if (!verified)
            {
                outError = ERROR_DISK_FULL;
                outMsg = "NTFS backup boot sector still overlaps SentryOne's reserved tail area after shrink. Protection aborted safely.";
                return false;
            }

            return true;
        }

        // Non-NTFS (e.g., FAT32/exFAT): backup boot sector is at the start of the volume,
        // not the tail. Verify free space AND ensure no allocated cluster overlaps the last 8 KB.
        ULARGE_INTEGER freeBytes = {};
        ULARGE_INTEGER totalBytes = {};
        if (!GetDiskFreeSpaceExW(mountRoot.c_str(), &freeBytes, &totalBytes, nullptr))
        {
            return true;
        }
        if (freeBytes.QuadPart < 16ULL * 1024ULL * 1024ULL)
        {
            outError = ERROR_DISK_FULL;
            outMsg = "Not enough free space on this volume to safely reserve 8 KB for SentryOne headers.";
            return false;
        }

        HANDLE hVol = CreateFileW(
            volPath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (hVol != INVALID_HANDLE_VALUE)
        {
            std::vector<ByteExtent> tmpExtents;
            bool usedBitmap = false;
            bool tailAllocated = false;
            if (QueryUsedByteExtents(
                    hVol,
                    mountRoot,
                    true,
                    fsName,
                    outTargetUsable,
                    tmpExtents,
                    usedBitmap,
                    &tailAllocated,
                    outTargetUsable,
                    outPhysicalLength) && tailAllocated)
            {
                CloseHandle(hVol);
                outError = ERROR_DISK_FULL;
                outMsg = "A file or metadata cluster occupies the last 8 KB of this FAT32/exFAT volume. Free or move tail data before protecting.";
                return false;
            }
            CloseHandle(hVol);
        }

        return true;
    }

    static std::vector<ByteExtent> SplitIntoBatches(const std::vector<ByteExtent>& extents, ULONGLONG maxBatch)
    {
        std::vector<ByteExtent> batches;
        for (const auto& e : extents)
        {
            ULONGLONG offset = e.Offset;
            ULONGLONG remaining = e.Length;
            while (remaining > 0)
            {
                ULONGLONG len = (remaining < maxBatch) ? remaining : maxBatch;
                batches.push_back({ offset, len });
                offset += len;
                remaining -= len;
            }
        }
        return batches;
    }

    static void RollbackBatches(
        HANDLE hCtrl,
        ULONG volumeId,
        const std::vector<ByteExtent>& doneBatches,
        bool originalEncrypt,
        ProgressDialogGuard& dlg)
    {
        if (doneBatches.empty())
            return;

        dlg.ResetTimer();
        dlg.UpdateLines(
            L"Cancelling - restoring original drive state...",
            L"Please wait and do not disconnect this drive."
        );

        ULONGLONG total = 0;
        for (const auto& b : doneBatches) total += b.Length;
        ULONGLONG restored = 0;
        dlg.SetProgress(0, total);

        for (size_t i = doneBatches.size(); i > 0; i--)
        {
            const auto& b = doneBatches[i - 1];
            SENTRYONE_TRANSFORM_RANGE_RESPONSE rr = {};
            SentryClient::TransformSessionRange(hCtrl, volumeId, b.Offset, b.Length, !originalEncrypt, rr, nullptr);
            restored += b.Length;
            dlg.SetProgress(restored, total);
        }
    }

    static VolumeMigrationResult RunInPlaceTransform(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol,
        bool isProtect,
        const char* passphraseUtf8,
        size_t passphraseLen,
        bool encryptAllNonZero,
        const UCHAR* recoveryKey)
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
        std::wstring driveDisplay = FormatDriveDisplay(vol, mountRoot, hasMount);

        std::wstring label;
        std::wstring fsName;
        if (hasMount)
        {
            SentryClient::GetVolumeLabelAndFs(mountRoot.c_str(), label, fsName);
        }

        std::wstring title = isProtect
            ? (L"SentryOne - Protecting " + driveDisplay)
            : (L"SentryOne - Decrypting " + driveDisplay);
        std::wstring cancelMsg = isProtect
            ? L"Cancelling encryption and restoring the drive safely..."
            : L"Cancelling decryption and restoring the drive safely...";
        std::wstring subtitle = fsName.empty() ? driveDisplay : (driveDisplay + L" (" + fsName + L")");

        ProgressDialogGuard dlg;
        dlg.Start(
            hwndParent,
            title.c_str(),
            isProtect ? L"Checking volume layout and reserved header space..." : L"Checking volume layout...",
            subtitle.c_str(),
            cancelMsg.c_str()
        );

        // 1. On Protect, reserve & verify the dual tail header area [targetUsable, physicalLength)
        //    so NTFS's backup boot sector or FAT32/exFAT clusters are never overwritten.
        ULONGLONG physicalLength = 0;
        ULONGLONG targetUsable = 0;
        if (isProtect)
        {
            DWORD shrinkErr = ERROR_SUCCESS;
            std::string shrinkMsg;
            if (!ReserveTailSpaceOnFilesystem(vol, mountRoot, hasMount, fsName, physicalLength, targetUsable, shrinkErr, shrinkMsg))
            {
                result.ErrorCode = shrinkErr;
                result.Message = shrinkMsg;
                return result;
            }
        }
        else
        {
            DWORD sizeErr = ERROR_SUCCESS;
            if (!SentryClient::GetVolumeSizeBytes(vol, targetUsable, &sizeErr))
            {
                result.ErrorCode = sizeErr;
                result.Message = "Failed to query volume length: " + SentryClient::FormatWin32Error(sizeErr);
                return result;
            }
        }

        if (dlg.HasUserCancelled())
        {
            result.Cancelled = true;
            result.Message = isProtect ? "Protection cancelled before any changes were made."
                                       : "Decryption cancelled before any changes were made.";
            return result;
        }

        // 2. Acquire exclusive volume lock FIRST (while mounted) so we can snapshot the exact
        //    allocation bitmap with zero race conditions before dismounting.
        bool useBitmap = (!isProtect || !encryptAllNonZero);
        dlg.UpdateLines(
            useBitmap ? L"Locking volume and detecting used space..." : L"Locking volume for protection scan...",
            subtitle.c_str()
        );

        HANDLE hLockedVol = INVALID_HANDLE_VALUE;
        DWORD lockErr = ERROR_SUCCESS;
        if (!SentryClient::LockVolumeHandle(vol, &hLockedVol, &lockErr))
        {
            result.ErrorCode = lockErr;
            result.Message = "Could not lock the volume (close open apps or Explorer windows on this drive and retry): " +
                             SentryClient::FormatWin32Error(lockErr);
            return result;
        }

        std::vector<ByteExtent> extents;
        bool usedBitmap = false;
        if (useBitmap && hasMount && !fsName.empty())
        {
            QueryUsedByteExtents(
                hLockedVol,
                mountRoot,
                hasMount,
                fsName,
                targetUsable,
                extents,
                usedBitmap
            );
        }

        DWORD dismountErr = ERROR_SUCCESS;
        if (!SentryClient::DismountVolumeHandle(hLockedVol, &dismountErr))
        {
            DWORD br = 0;
            DeviceIoControl(hLockedVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
            CloseHandle(hLockedVol);
            result.ErrorCode = dismountErr;
            result.Message = "Could not dismount the volume: " + SentryClient::FormatWin32Error(dismountErr);
            return result;
        }

        auto releaseVolumeHandle = [&]() {
            if (hLockedVol != INVALID_HANDLE_VALUE)
            {
                DWORD br = 0;
                DeviceIoControl(hLockedVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
                DeviceIoControl(hLockedVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
                CloseHandle(hLockedVol);
                hLockedVol = INVALID_HANDLE_VALUE;
            }
        };

        // 3. Open control device handle and start an exclusive kernel transform session.
        HANDLE hCtrl = SentryClient::OpenControlDevice(GENERIC_READ | GENERIC_WRITE);
        if (hCtrl == INVALID_HANDLE_VALUE)
        {
            DWORD openErr = GetLastError();
            releaseVolumeHandle();
            result.ErrorCode = openErr;
            result.Message = "Failed to open SentryDrv control device: " + SentryClient::FormatWin32Error(openErr);
            return result;
        }

        SENTRYONE_TRANSFORM_BEGIN_RESPONSE beginInfo = {};
        DWORD beginErr = ERROR_SUCCESS;
        if (!SentryClient::BeginTransformSession(
                hCtrl,
                vol.VolumeId,
                isProtect,
                passphraseUtf8,
                passphraseLen,
                recoveryKey,
                beginInfo,
                &beginErr))
        {
            CloseHandle(hCtrl);
            releaseVolumeHandle();
            result.ErrorCode = beginErr;
            result.Message = (isProtect ? "Failed to start protection session: "
                                        : "Failed to start decryption session: ") +
                             SentryClient::FormatWin32Error(beginErr);
            return result;
        }

        // Clamp extents strictly to the kernel-reported UsableLength.
        if (!usedBitmap)
        {
            // RAW or unsupported bitmap filesystem: scan UsableLength in batches;
            // kernel SkipZeroSectors still leaves all-zero sectors completely untouched.
            extents.clear();
            extents.push_back({ 0, beginInfo.UsableLength });
        }
        else
        {
            CoalesceAndClampExtents(extents, beginInfo.UsableLength);
        }

        std::vector<ByteExtent> batches = SplitIntoBatches(extents, kRangeBatchSize);
        ULONGLONG totalBytes = 0;
        for (const auto& b : batches) totalBytes += b.Length;

        std::vector<ByteExtent> doneBatches;
        doneBatches.reserve(batches.size());

        ULONGLONG processedBytes = 0;
        ULONGLONG writtenBytes = 0;
        bool cancelled = false;
        bool failed = false;
        DWORD opErr = ERROR_SUCCESS;

        dlg.ResetTimer();
        dlg.SetProgress(0, totalBytes > 0 ? totalBytes : 1);

        for (size_t i = 0; i < batches.size(); i++)
        {
            if (dlg.HasUserCancelled())
            {
                cancelled = true;
                break;
            }

            const auto& b = batches[i];
            SENTRYONE_TRANSFORM_RANGE_RESPONSE rr = {};
            if (!SentryClient::TransformSessionRange(
                    hCtrl,
                    vol.VolumeId,
                    b.Offset,
                    b.Length,
                    isProtect,
                    rr,
                    &opErr))
            {
                // Kernel TransformRangeInPlace rolls back any partial prefix inside the failing batch.
                failed = true;
                break;
            }

            // Only record batches that actually wrote ciphertext/plaintext so
            // cancelling or rolling back skips untouched zero regions immediately.
            if (rr.BytesWritten > 0)
                doneBatches.push_back(b);
            processedBytes += b.Length;
            writtenBytes += rr.BytesWritten;

            std::wstring line1;
            std::wstring line2;
            if (isProtect && encryptAllNonZero)
            {
                line1 = L"Encrypting all non-zero data with AES-256-XTS";
                line2 = FormatBytesW(processedBytes) + L" of " + FormatBytesW(totalBytes) +
                        L" scanned  (" + FormatBytesW(writtenBytes) + L" encrypted)";
            }
            else if (isProtect)
            {
                line1 = L"Encrypting used data with AES-256-XTS";
                line2 = FormatBytesW(processedBytes) + L" of " + FormatBytesW(totalBytes) +
                        (usedBitmap ? L"  (empty areas skipped)" : L"  (zero sectors left untouched)");
            }
            else
            {
                line1 = L"Decrypting used data with AES-256-XTS";
                line2 = FormatBytesW(processedBytes) + L" of " + FormatBytesW(totalBytes) +
                        (usedBitmap ? L"  (empty areas skipped)" : L"  (zero sectors left untouched)");
            }
            dlg.UpdateLines(line1.c_str(), line2.c_str());
            dlg.SetProgress(processedBytes, totalBytes > 0 ? totalBytes : 1);
        }

        if (cancelled || failed)
        {
            RollbackBatches(hCtrl, vol.VolumeId, doneBatches, isProtect, dlg);
            SentryClient::EndTransformSession(hCtrl, vol.VolumeId, false, nullptr);
            CloseHandle(hCtrl);
            releaseVolumeHandle();

            if (cancelled)
            {
                result.Cancelled = true;
                result.Message = isProtect
                    ? "Protection cancelled. Volume restored cleanly to its unprotected state."
                    : "Decryption cancelled. Volume restored cleanly to its protected state.";
            }
            else
            {
                result.ErrorCode = opErr;
                result.Message = (isProtect ? "Failed to protect volume (rolled back safely): "
                                            : "Failed to unprotect volume (rolled back safely): ") +
                                 SentryClient::FormatWin32Error(opErr);
            }
            return result;
        }

        // 4. Commit: write dual checksummed tail headers (Protect) or wipe them (Unprotect).
        dlg.UpdateLines(
            isProtect ? L"Writing SentryOne protection headers..." : L"Removing SentryOne protection headers...",
            driveDisplay.c_str()
        );
        dlg.SetProgress(1, 1);

        DWORD commitErr = ERROR_SUCCESS;
        if (!SentryClient::EndTransformSession(hCtrl, vol.VolumeId, true, &commitErr))
        {
            RollbackBatches(hCtrl, vol.VolumeId, doneBatches, isProtect, dlg);
            SentryClient::EndTransformSession(hCtrl, vol.VolumeId, false, nullptr);
            CloseHandle(hCtrl);
            releaseVolumeHandle();

            result.ErrorCode = commitErr;
            result.Message = (isProtect ? "Failed to write protection headers (rolled back safely): "
                                        : "Failed to remove protection headers (rolled back safely): ") +
                             SentryClient::FormatWin32Error(commitErr);
            return result;
        }

        CloseHandle(hCtrl);
        releaseVolumeHandle();

        SentryClient::NotifyShellDriveChanged(vol.MountPoint);

        std::wstring doneLine1 = isProtect
            ? (driveDisplay + L" is now protected with AES-256-XTS.")
            : (L"Protection removed from " + driveDisplay + L".");
        std::wstring doneLine2 = FormatBytesW(writtenBytes) + L" transformed (zero sectors left untouched).";
        dlg.UpdateLines(doneLine1.c_str(), doneLine2.c_str());

        result.Success = true;
        result.BytesProcessed = writtenBytes;
        result.Message = isProtect
            ? (encryptAllNonZero
                ? "Volume protected. All non-zero data (including quick-format remnants) encrypted; zero space left untouched."
                : "Volume protected. Used data encrypted; empty areas left untouched.")
            : "Volume decrypted and tail headers removed. Empty areas were left untouched and files remain intact.";
        return result;
    }

    VolumeMigrationResult ProtectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol,
        const char* passphraseUtf8,
        size_t passphraseLen,
        bool encryptAllNonZero,
        const UCHAR* recoveryKey)
    {
        return RunInPlaceTransform(hwndParent, vol, true, passphraseUtf8, passphraseLen, encryptAllNonZero, recoveryKey);
    }

    VolumeMigrationResult UnprotectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol)
    {
        return RunInPlaceTransform(hwndParent, vol, false, nullptr, 0, false, nullptr);
    }
}
