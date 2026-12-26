#pragma once

#include <windows.h>
#include <string>
#include "DriverClient.h"

namespace SentryProgress
{
    struct VolumeMigrationResult
    {
        bool        Success = false;
        bool        Cancelled = false;
        bool        BackupPreserved = false;
        DWORD       ErrorCode = ERROR_SUCCESS;
        ULONGLONG   FilesProcessed = 0;
        ULONGLONG   BytesProcessed = 0;
        std::wstring BackupPath;
        std::string Message;
    };

    VolumeMigrationResult ProtectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol,
        const char* passphraseUtf8,
        size_t passphraseLen,
        bool encryptAllNonZero = true,
        const UCHAR* recoveryKey = nullptr
    );

    VolumeMigrationResult UnprotectVolumeWithProgress(
        HWND hwndParent,
        const SENTRYONE_VOLUME_INFO& vol
    );
}
