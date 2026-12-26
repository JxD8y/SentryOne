#include "VolumeProgress.h"

#include <shlobj.h>
#include <shldisp.h>
#include <shlwapi.h>
#include <vector>
#include <algorithm>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")

namespace SentryProgress
{
    struct FileEntry
    {
        std::wstring RelativePath;
        ULONGLONG    Size = 0;
    };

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
            Dialog->SetLine(2, L"Scanning files...", TRUE, nullptr);
            Dialog->SetCancelMsg(L"Cancelling safely — no files have been modified yet...", nullptr);

            hr = Dialog->StartProgressDialog(
                hwndParent,
                nullptr,
                PROGDLG_NORMAL | PROGDLG_AUTOTIME | PROGDLG_NOMINIMIZE,
                nullptr
            );
            return SUCCEEDED(hr);
        }

        void Update(ULONGLONG completed, ULONGLONG total, LPCWSTR line1, LPCWSTR line2)
        {
            if (!Dialog) return;
            if (line1) Dialog->SetLine(1, line1, FALSE, nullptr);
            if (line2) Dialog->SetLine(2, line2, TRUE, nullptr);
            Dialog->SetProgress64(completed, total > 0 ? total : 1);
        }

        bool Cancelled() const
        {
            return Dialog && Dialog->HasUserCancelled();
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

    static bool IsSystemExcludedFolder(LPCWSTR name)
    {
        return _wcsicmp(name, L"System Volume Information") == 0 ||
               _wcsicmp(name, L"$RECYCLE.BIN") == 0 ||
               _wcsicmp(name, L"Recovery") == 0 ||
               _wcsicmp(name, L"Config.Msi") == 0;
    }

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

        // Folder-mounted volume (e.g., C:\Mount\Vol)
        outRoot = mountPoint;
        if (outRoot.back() != L'\\' && outRoot.back() != L'/')
            outRoot += L'\\';
        return true;
    }

    static std::wstring ToLongPath(const std::wstring& path)
    {
        if (path.size() < 240 || path.rfind(L"\\\\?\\", 0) == 0)
            return path;
        if (path.rfind(L"\\\\", 0) == 0)
            return L"\\\\?\\UNC\\" + path.substr(2);
        return L"\\\\?\\" + path;
    }

    static bool CollectFilesRecursive(
        const std::wstring& rootDir,
        const std::wstring& relDir,
        std::vector<FileEntry>& outFiles,
        std::vector<std::wstring>& outDirs,
        ULONGLONG& outTotalBytes,
        ProgressDialogGuard& dlg,
        bool& outCancelled,
        DWORD& outError)
    {
        outCancelled = false;
        outError = ERROR_SUCCESS;

        if (dlg.Cancelled())
        {
            outCancelled = true;
            return false;
        }

        std::wstring searchPath = rootDir;
        if (!relDir.empty())
        {
            searchPath += relDir;
            if (searchPath.back() != L'\\') searchPath += L'\\';
        }
        searchPath += L"*";

        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(ToLongPath(searchPath).c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE)
        {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES)
                return true;
            outError = err;
            return false;
        }

        do
        {
            if (dlg.Cancelled())
            {
                FindClose(hFind);
                outCancelled = true;
                return false;
            }

            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;

            if (relDir.empty() && IsSystemExcludedFolder(fd.cFileName))
                continue;

            std::wstring relPath = relDir.empty() ? fd.cFileName : (relDir + L"\\" + fd.cFileName);

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                    continue;
                outDirs.push_back(relPath);
                if (!CollectFilesRecursive(rootDir, relPath, outFiles, outDirs, outTotalBytes, dlg, outCancelled, outError))
                {
                    FindClose(hFind);
                    return false;
                }
            }
            else
            {
                ULARGE_INTEGER sz;
                sz.LowPart = fd.nFileSizeLow;
                sz.HighPart = fd.nFileSizeHigh;
                outFiles.push_back({ relPath, sz.QuadPart });
                outTotalBytes += sz.QuadPart;
            }
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
        return true;
    }

    static bool EnsureParentDirectories(const std::wstring& filePath)
    {
        size_t pos = filePath.find_last_of(L"\\/");
        if (pos == std::wstring::npos) return true;

        std::wstring dir = filePath.substr(0, pos);
        int res = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        return res == ERROR_SUCCESS || res == ERROR_ALREADY_EXISTS || res == ERROR_FILE_EXISTS;
    }

    static void RemoveDirectoryTree(const std::wstring& dirPath)
    {
        std::wstring pattern = dirPath;
        if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
        pattern += L"*";

        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                    continue;

                std::wstring full = dirPath;
                if (!full.empty() && full.back() != L'\\') full += L'\\';
                full += fd.cFileName;

                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    RemoveDirectoryTree(full);
                else
                    DeleteFileW(full.c_str());
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        RemoveDirectoryW(dirPath.c_str());
    }

    static bool CopyFileWithProgress(
        const std::wstring& srcPath,
        const std::wstring& dstPath,
        ULONGLONG& bytesDone,
        ULONGLONG totalBytes,
        LPCWSTR phaseLabel,
        const std::wstring& displayRelPath,
        ProgressDialogGuard& dlg,
        bool& outCancelled,
        DWORD& outError)
    {
        outCancelled = false;
        outError = ERROR_SUCCESS;

        if (!EnsureParentDirectories(dstPath))
        {
            outError = GetLastError();
            return false;
        }

        std::wstring longSrc = ToLongPath(srcPath);
        std::wstring longDst = ToLongPath(dstPath);

        HANDLE hSrc = CreateFileW(
            longSrc.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr
        );
        if (hSrc == INVALID_HANDLE_VALUE)
        {
            outError = GetLastError();
            return false;
        }

        DWORD srcAttrs = GetFileAttributesW(longSrc.c_str());
        FILETIME ftCreate = {}, ftAccess = {}, ftWrite = {};
        bool hasTimes = GetFileTime(hSrc, &ftCreate, &ftAccess, &ftWrite) != FALSE;

        HANDLE hDst = CreateFileW(
            longDst.c_str(), GENERIC_WRITE, 0,
            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr
        );
        if (hDst == INVALID_HANDLE_VALUE)
        {
            outError = GetLastError();
            CloseHandle(hSrc);
            return false;
        }

        const DWORD chunkSize = 1024 * 1024; // 1 MB chunks
        std::vector<BYTE> buffer(chunkSize);

        dlg.Update(bytesDone, totalBytes, phaseLabel, displayRelPath.c_str());

        bool ok = true;
        while (true)
        {
            if (dlg.Cancelled())
            {
                outCancelled = true;
                ok = false;
                break;
            }

            DWORD readBytes = 0;
            if (!ReadFile(hSrc, buffer.data(), chunkSize, &readBytes, nullptr))
            {
                outError = GetLastError();
                ok = false;
                break;
            }
            if (readBytes == 0)
                break;

            DWORD writtenBytes = 0;
            if (!WriteFile(hDst, buffer.data(), readBytes, &writtenBytes, nullptr))
            {
                outError = GetLastError();
                ok = false;
                break;
            }
            if (writtenBytes != readBytes)
            {
                outError = ERROR_WRITE_FAULT;
                ok = false;
                break;
            }

            bytesDone += writtenBytes;
            dlg.Update(bytesDone, totalBytes, phaseLabel, displayRelPath.c_str());
        }

        if (ok && hasTimes)
        {
            SetFileTime(hDst, &ftCreate, &ftAccess, &ftWrite);
        }

        CloseHandle(hDst);
        CloseHandle(hSrc);

        if (ok && srcAttrs != INVALID_FILE_ATTRIBUTES)
        {
            DWORD preserveAttrs = srcAttrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                              FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
            if (preserveAttrs != 0)
            {
                SetFileAttributesW(longDst.c_str(), preserveAttrs);
            }
        }

        if (!ok)
        {
            SetFileAttributesW(longDst.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(longDst.c_str());
        }
        return ok;
    }

    static bool CreateStagingDir(LPCWSTR targetRoot, ULONGLONG requiredBytes, std::wstring& outStagingDir, std::string& outErr)
    {
        WCHAR tempDir[MAX_PATH + 1] = {};
        if (!GetTempPathW(MAX_PATH, tempDir))
        {
            outErr = "Failed to determine staging temp folder.";
            return false;
        }

        if (targetRoot && targetRoot[0] && towupper(tempDir[0]) == towupper(targetRoot[0]))
        {
            outErr = "Temp staging folder is on the target drive itself. Please free space on another drive or protect an empty volume.";
            return false;
        }

        ULARGE_INTEGER freeBytes = {};
        if (!GetDiskFreeSpaceExW(tempDir, &freeBytes, nullptr, nullptr))
        {
            outErr = "Failed to check available free space for staging.";
            return false;
        }

        const ULONGLONG marginBytes = 16ULL * 1024ULL * 1024ULL;
        if (requiredBytes > MAXULONGLONG - marginBytes ||
            freeBytes.QuadPart < requiredBytes + marginBytes)
        {
            outErr = "Not enough free space in the staging drive to safely back up existing files.";
            return false;
        }

        WCHAR subName[64];
        wsprintfW(subName, L"SentryOne_Stage_%lu_%llu", GetCurrentProcessId(), GetTickCount64());
        outStagingDir = tempDir;
        if (!outStagingDir.empty() && outStagingDir.back() != L'\\') outStagingDir += L'\\';
        outStagingDir += subName;

        if (!CreateDirectoryW(outStagingDir.c_str(), nullptr))
        {
            outErr = "Failed to create staging folder: " + SentryClient::FormatWin32Error(GetLastError());
            return false;
        }
        return true;
    }

    static std::string NarrowUtf8(const std::wstring& ws)
    {
        if (ws.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
        std::string s(len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), s.data(), len, nullptr, nullptr);
        return s;
    }

    static VolumeMigrationResult RunMigrationWithProgress(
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

        std::wstring phase1Label = isProtect ? L"Backing up existing files before encryption..." : L"Decrypting and staging existing files...";
        std::wstring phase2Label = isProtect ? L"Encrypting files with AES-256-XTS..." : L"Restoring plaintext files...";

        ProgressDialogGuard dlg;
        dlg.Start(hwndParent, title.c_str(), L"Preparing volume...");

        std::vector<FileEntry> files;
        std::vector<std::wstring> dirs;
        ULONGLONG totalBytes = 0;

        if (hasMount)
        {
            bool scanCancelled = false;
            DWORD scanErr = ERROR_SUCCESS;
            if (!CollectFilesRecursive(mountRoot, L"", files, dirs, totalBytes, dlg, scanCancelled, scanErr))
            {
                result.Cancelled = scanCancelled;
                result.ErrorCode = scanErr;
                result.Message = scanCancelled
                    ? "Operation cancelled before modifying the volume."
                    : ("Failed while scanning volume files (no files were modified): " + SentryClient::FormatWin32Error(scanErr));
                return result;
            }
        }

        // Total progress spans both copy-out and copy-back phases
        ULONGLONG totalWork = totalBytes > 0 ? totalBytes * 2 : 1;
        ULONGLONG bytesDone = 0;
        std::wstring stagingDir;

        if (!files.empty())
        {
            std::string stageErr;
            if (!CreateStagingDir(mountRoot.c_str(), totalBytes, stagingDir, stageErr))
            {
                result.ErrorCode = ERROR_DISK_FULL;
                result.Message = stageErr;
                return result;
            }

            // Phase 1: Copy files off volume before switching header state
            for (const auto& f : files)
            {
                std::wstring src = mountRoot + f.RelativePath;
                std::wstring dst = stagingDir + L"\\" + f.RelativePath;
                bool cancelled = false;
                DWORD copyErr = ERROR_SUCCESS;

                if (!CopyFileWithProgress(src, dst, bytesDone, totalWork, phase1Label.c_str(), f.RelativePath, dlg, cancelled, copyErr))
                {
                    RemoveDirectoryTree(stagingDir);
                    result.Cancelled = cancelled;
                    result.ErrorCode = copyErr;
                    result.Message = cancelled
                        ? "Operation cancelled safely — no files were modified."
                        : ("Failed while staging files: " + SentryClient::FormatWin32Error(copyErr));
                    return result;
                }
            }
        }

        if (dlg.Cancelled())
        {
            if (!stagingDir.empty()) RemoveDirectoryTree(stagingDir);
            result.Cancelled = true;
            result.Message = "Operation cancelled safely — no files were modified.";
            return result;
        }

        // Switch driver protection state under an exclusive volume lock + dismount
        dlg.Update(bytesDone, totalWork,
            isProtect ? L"Writing encrypted volume header..." : L"Removing volume encryption header...",
            vol.DeviceName);

        HANDLE hLockedVol = INVALID_HANDLE_VALUE;
        DWORD dismountErr = ERROR_SUCCESS;
        if (!SentryClient::LockAndDismountVolume(vol, &hLockedVol, &dismountErr))
        {
            if (!stagingDir.empty()) RemoveDirectoryTree(stagingDir);
            result.ErrorCode = dismountErr;
            result.Message = "Could not lock and dismount the volume (close open apps/Explorer windows on this drive and retry): " +
                             SentryClient::FormatWin32Error(dismountErr);
            return result;
        }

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
            if (!stagingDir.empty()) RemoveDirectoryTree(stagingDir);
            result.ErrorCode = opErr;
            result.Message = (isProtect ? "Failed to protect volume: " : "Failed to unprotect volume: ") +
                             SentryClient::FormatWin32Error(opErr);
            return result;
        }

        SentryClient::NotifyShellDriveChanged(vol.MountPoint);

        // Phase 2: Write directories and files back if the mounted filesystem is writable
        if (!files.empty() || !dirs.empty())
        {
            DWORD attrs = GetFileAttributesW(mountRoot.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
            {
                if (!files.empty())
                {
                    // Keep backup safe — raw volume header offset shifted by 4KB so filesystem needs reformatting
                    result.Success = true;
                    result.BackupPreserved = true;
                    result.BackupPath = stagingDir;
                    result.FilesProcessed = files.size();
                    result.BytesProcessed = totalBytes;
                    result.Message = (isProtect
                        ? "Volume header enabled (AES-256-XTS). Next steps: (1) Format the drive in Windows, (2) Copy your backed-up files from: "
                        : "Protection removed. If Windows prompts to format, format the drive and copy your backed-up files from: ")
                        + NarrowUtf8(stagingDir);
                    return result;
                }
                result.Success = true;
                result.Message = isProtect
                    ? "Volume header enabled (AES-256-XTS). Format the drive in Windows before storing files."
                    : "Protection removed. Format the drive in Windows if prompted.";
                return result;
            }

            for (const auto& d : dirs)
            {
                std::wstring dstDir = mountRoot + d;
                SHCreateDirectoryExW(nullptr, dstDir.c_str(), nullptr);
            }

            for (const auto& f : files)
            {
                std::wstring src = stagingDir + L"\\" + f.RelativePath;
                std::wstring dst = mountRoot + f.RelativePath;
                bool cancelled = false;
                DWORD copyErr = ERROR_SUCCESS;

                if (!CopyFileWithProgress(src, dst, bytesDone, totalWork, phase2Label.c_str(), f.RelativePath, dlg, cancelled, copyErr))
                {
                    result.Success = false;
                    result.Cancelled = cancelled;
                    result.BackupPreserved = true;
                    result.BackupPath = stagingDir;
                    result.ErrorCode = copyErr;
                    result.Message = "Restore interrupted. Your backup was preserved at: " + NarrowUtf8(stagingDir);
                    return result;
                }
                result.FilesProcessed++;
                result.BytesProcessed += f.Size;
            }

            RemoveDirectoryTree(stagingDir);
        }

        dlg.Update(totalWork, totalWork,
            isProtect ? L"Drive is now protected with AES-256-XTS." : L"Drive protection removed.",
            L"Complete");
        SentryClient::NotifyShellDriveChanged(vol.MountPoint);

        result.Success = true;
        result.Message = isProtect
            ? "Volume is now protected and encrypted with AES-256-XTS."
            : "Volume protection has been removed.";
        return result;
    }

    VolumeMigrationResult ProtectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol,
        const char* passphraseUtf8,
        size_t passphraseLen)
    {
        return RunMigrationWithProgress(hwndParent, vol, true, passphraseUtf8, passphraseLen);
    }

    VolumeMigrationResult UnprotectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol)
    {
        return RunMigrationWithProgress(hwndParent, vol, false, nullptr, 0);
    }
}
