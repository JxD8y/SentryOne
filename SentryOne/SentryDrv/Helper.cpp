#include "Helper.h"


 PVOLUME_FILTER_EXTENSION FindVolumeById(_In_ ULONG VolumeId, _In_ PVOID LockTag)
{
    KIRQL oldIrql;
    PVOLUME_FILTER_EXTENSION found = NULL;

    KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
    for (PLIST_ENTRY entry = g_VolumeList.Flink; entry != &g_VolumeList; entry = entry->Flink) {
        PVOLUME_FILTER_EXTENSION ext = CONTAINING_RECORD(entry, VOLUME_FILTER_EXTENSION, ListEntry);
        if (ext->VolumeId == VolumeId) {
            if (NT_SUCCESS(IoAcquireRemoveLock(&ext->RemoveLock, LockTag))) {
                found = ext;
            }
            break;
        }
    }
    KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

    return found;
}

ULONGLONG ComputeHeaderChecksum(_In_ const SENTRYONE_DISK_HEADER* Hdr)
{
    const UCHAR* bytes = (const UCHAR*)Hdr;
    ULONG len = FIELD_OFFSET(SENTRYONE_DISK_HEADER, HeaderChecksum);
    ULONGLONG hash = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
    for (ULONG i = 0; i < len; i++) {
        hash ^= (ULONGLONG)bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

ULONGLONG ComputeSlotsChecksum(_In_ const SENTRYONE_DISK_HEADER* Hdr)
{
    const UCHAR* start = (const UCHAR*)&Hdr->PasswordSlot;
    ULONG len = FIELD_OFFSET(SENTRYONE_DISK_HEADER, SlotsChecksum) - FIELD_OFFSET(SENTRYONE_DISK_HEADER, PasswordSlot);
    ULONGLONG hash = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
    for (ULONG i = 0; i < len; i++) {
        hash ^= (ULONGLONG)start[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

VOID ComputeTailLayout(
    _In_ ULONGLONG PhysicalLength,
    _Out_ PULONGLONG OutUsableLength,
    _Out_ PULONGLONG OutBackupOffset,
    _Out_ PULONGLONG OutPrimaryOffset
)
{
    ULONGLONG tailBase = PhysicalLength & ~((ULONGLONG)SENTRYONE_HEADER_SIZE - 1ULL);
    *OutBackupOffset = tailBase - SENTRYONE_RESERVED_TAIL;
    *OutPrimaryOffset = tailBase - SENTRYONE_HEADER_SIZE;
    *OutUsableLength = *OutBackupOffset;
}

static BOOLEAN IsValidDiskHeader(
    _In_ const SENTRYONE_DISK_HEADER* Hdr,
    _In_ ULONGLONG MaxUsableLength
)
{
    if (Hdr->Magic != SENTRYONE_HEADER_MAGIC ||
        (Hdr->Version != SENTRYONE_HEADER_VER_V3 && Hdr->Version != SENTRYONE_HEADER_VER) ||
        Hdr->Reserved0 != 0 ||
        Hdr->KdfIterations == 0 ||
        Hdr->KdfIterations > SENTRYONE_MAX_PBKDF2_ITERATIONS ||
        (Hdr->HeaderFlags & SENTRYONE_HDR_FLAG_ENCRYPTED) == 0 ||
        Hdr->UsableLength == 0 ||
        Hdr->UsableLength > MaxUsableLength ||
        (Hdr->UsableLength % SENTRYONE_SECTOR_SIZE) != 0) {
        return FALSE;
    }

    if (Hdr->HeaderChecksum != ComputeHeaderChecksum(Hdr)) {
        return FALSE;
    }

    if (Hdr->Version == SENTRYONE_HEADER_VER) {
        if (Hdr->SlotsChecksum != ComputeSlotsChecksum(Hdr)) {
            return FALSE;
        }
        if ((Hdr->PasswordSlot.Flags & SENTRYONE_SLOT_FLAG_USED) == 0 ||
            Hdr->PasswordSlot.KdfIterations == 0 ||
            Hdr->PasswordSlot.KdfIterations > SENTRYONE_MAX_PBKDF2_ITERATIONS) {
            return FALSE;
        }
        BOOLEAN hasRecFlag = (Hdr->HeaderFlags & SENTRYONE_HDR_FLAG_HAS_RECOVERY) != 0;
        BOOLEAN hasRecSlot = (Hdr->RecoverySlot.Flags & SENTRYONE_SLOT_FLAG_USED) != 0;
        if (hasRecFlag != hasRecSlot) {
            return FALSE;
        }
    }

    return TRUE;
}

NTSTATUS SyncQueryLowerVolumeLength(
    _In_ PDEVICE_OBJECT LowerDevice,
    _Out_ PULONGLONG OutPhysicalLength
)
{
    *OutPhysicalLength = 0;

    KEVENT event;
    IO_STATUS_BLOCK iosb = { 0 };
    GET_LENGTH_INFORMATION lenInfo = { 0 };

    KeInitializeEvent(&event, NotificationEvent, FALSE);

    PIRP irp = IoBuildDeviceIoControlRequest(
        IOCTL_DISK_GET_LENGTH_INFO,
        LowerDevice,
        NULL,
        0,
        &lenInfo,
        sizeof(lenInfo),
        FALSE,
        &event,
        &iosb
    );
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = IoCallDriver(LowerDevice, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (iosb.Information < sizeof(GET_LENGTH_INFORMATION) || lenInfo.Length.QuadPart <= 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    *OutPhysicalLength = (ULONGLONG)lenInfo.Length.QuadPart;
    return STATUS_SUCCESS;
}

 VOID ProbeOnDiskHeader(_In_ PVOLUME_FILTER_EXTENSION VolExt)
{
    KIRQL oldIrql;
    BOOLEAN skipProbe = FALSE;

    KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
    if (VolExt->HeaderProbed || VolExt->TransitionInProgress) {
        skipProbe = TRUE;
    }
    KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

    if (skipProbe) {
        return;
    }

    ULONGLONG physicalLength = 0;
    NTSTATUS lenStatus = SyncQueryLowerVolumeLength(VolExt->LowerDeviceObject, &physicalLength);
    if (!NT_SUCCESS(lenStatus) || physicalLength < SENTRYONE_MIN_VOLUME_SIZE) {
        return;
    }

    ULONGLONG maxUsable = 0;
    ULONGLONG backupOffset = 0;
    ULONGLONG primaryOffset = 0;
    ComputeTailLayout(physicalLength, &maxUsable, &backupOffset, &primaryOffset);

    PSENTRYONE_DISK_HEADER hdr = (PSENTRYONE_DISK_HEADER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, SENTRYONE_HEADER_SIZE, SENTRYONE_POOL_TAG);
    if (hdr == NULL) {
        return;
    }

    BOOLEAN valid = FALSE;
    BOOLEAN fromBackup = FALSE;

    // 1. Probe primary tail header at tailBase - 4KB
    NTSTATUS status = SyncLowerVolumeIo(
        VolExt->LowerDeviceObject,
        IRP_MJ_READ,
        hdr,
        SENTRYONE_HEADER_SIZE,
        primaryOffset
    );
    if (NT_SUCCESS(status) && IsValidDiskHeader(hdr, maxUsable)) {
        valid = TRUE;
    }
    else {
        // 2. Fallback to backup tail header at tailBase - 8KB
        RtlZeroMemory(hdr, SENTRYONE_HEADER_SIZE);
        status = SyncLowerVolumeIo(
            VolExt->LowerDeviceObject,
            IRP_MJ_READ,
            hdr,
            SENTRYONE_HEADER_SIZE,
            backupOffset
        );
        if (NT_SUCCESS(status) && IsValidDiskHeader(hdr, maxUsable)) {
            valid = TRUE;
            fromBackup = TRUE;
        }
    }

    if (!NT_SUCCESS(status) && !valid) {
        KdPrint(("SentryOne: ProbeOnDiskHeader failed on %ws (status=0x%08X)\n",
            VolExt->DeviceName, status));
        ExFreePoolWithTag(hdr, SENTRYONE_POOL_TAG);
        return;
    }

    // Self-heal primary tail header from valid backup copy
    if (valid && fromBackup) {
        SyncLowerVolumeIo(
            VolExt->LowerDeviceObject,
            IRP_MJ_WRITE,
            hdr,
            SENTRYONE_HEADER_SIZE,
            primaryOffset
        );
    }

    BOOLEAN detectedLocked = FALSE;
    KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
    if (!VolExt->HeaderProbed && !VolExt->TransitionInProgress && VolExt->State == SentryOneStateUnprotected) {
        VolExt->HeaderProbed = TRUE;
        VolExt->PhysicalLength = physicalLength;
        if (valid) {
            VolExt->HeaderVersion = hdr->Version;
            VolExt->UsableLength = hdr->UsableLength;
            VolExt->KdfIterations = hdr->KdfIterations;
            VolExt->SparseMode = (hdr->HeaderFlags & SENTRYONE_HDR_FLAG_SPARSE) != 0;
            if (hdr->Version == SENTRYONE_HEADER_VER) {
                RtlZeroMemory(VolExt->KeySalt, sizeof(VolExt->KeySalt));
                RtlZeroMemory(VolExt->KeyVerifier, sizeof(VolExt->KeyVerifier));
                RtlCopyMemory(&VolExt->PasswordSlot, &hdr->PasswordSlot, sizeof(SENTRYONE_KEY_SLOT));
                if ((hdr->HeaderFlags & SENTRYONE_HDR_FLAG_HAS_RECOVERY) != 0) {
                    RtlCopyMemory(&VolExt->RecoverySlot, &hdr->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                    VolExt->HasRecoveryKey = TRUE;
                }
                else {
                    RtlZeroMemory(&VolExt->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                    VolExt->HasRecoveryKey = FALSE;
                }
            }
            else {
                RtlCopyMemory(VolExt->KeySalt, hdr->Salt, SENTRYONE_SALT_SIZE);
                RtlCopyMemory(VolExt->KeyVerifier, hdr->KeyVerifier, SENTRYONE_KEY_VERIFIER_SIZE);
                RtlZeroMemory(&VolExt->PasswordSlot, sizeof(SENTRYONE_KEY_SLOT));
                RtlZeroMemory(&VolExt->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                VolExt->HasRecoveryKey = FALSE;
            }
            VolExt->HasKey = FALSE;
            VolExt->CryptoKey = NULL;
            VolExt->State = SentryOneStateProtectedLocked;
            detectedLocked = TRUE;
        }
    }
    KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

    if (detectedLocked) {
        KdPrint(("SentryOne: Detected protected volume %ws (VolId=%lu, backup=%d) -> LOCKED\n",
            VolExt->DeviceName, VolExt->VolumeId, fromBackup));
    }

    RtlSecureZeroMemory(hdr, SENTRYONE_HEADER_SIZE);
    ExFreePoolWithTag(hdr, SENTRYONE_POOL_TAG);
}

 NTSTATUS QueryVolumeMountPoint(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_writes_(OutCch) PWCHAR OutBuf,
    _In_ ULONG OutCch
)
{
    if (OutBuf == NULL || OutCch == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    OutBuf[0] = L'\0';

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    KIRQL oldIrql;
    BOOLEAN started = FALSE;
    KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
    started = VolExt->VolumeStarted;
    KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

    if (!started || VolExt->PhysicalDeviceObject == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    UNICODE_STRING dosName = { 0 };
    NTSTATUS status = IoVolumeDeviceToDosName(VolExt->PhysicalDeviceObject, &dosName);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (dosName.Buffer != NULL && dosName.Length > 0) {
        ULONG charCount = dosName.Length / sizeof(WCHAR);
        status = RtlStringCchCopyNW(OutBuf, OutCch, dosName.Buffer, charCount);
        if (status == STATUS_BUFFER_OVERFLOW) {
            OutBuf[OutCch - 1] = L'\0';
        }
    }

    if (dosName.Buffer != NULL) {
        ExFreePool(dosName.Buffer);
    }

    return status;
}

 NTSTATUS SyncLowerVolumeIo(
    _In_ PDEVICE_OBJECT LowerDevice,
    _In_ ULONG MajorFunction, // IRP_MJ_READ or IRP_MJ_WRITE
    _Inout_updates_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG PhysicalOffset
)
{
    KEVENT event;
    IO_STATUS_BLOCK iosb = { 0 };
    LARGE_INTEGER offset;
    offset.QuadPart = (LONGLONG)PhysicalOffset;

    KeInitializeEvent(&event, NotificationEvent, FALSE);

    PIRP irp = IoBuildSynchronousFsdRequest(
        MajorFunction,
        LowerDevice,
        Buffer,
        Length,
        &offset,
        &event,
        &iosb
    );
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = IoCallDriver(LowerDevice, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (NT_SUCCESS(status) && iosb.Information != (ULONG_PTR)Length) {
        return STATUS_DATA_ERROR;
    }
    return status;
}