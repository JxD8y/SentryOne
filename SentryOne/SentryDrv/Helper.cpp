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

    PSENTRYONE_DISK_HEADER hdr = (PSENTRYONE_DISK_HEADER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, SENTRYONE_HEADER_SIZE, SENTRYONE_POOL_TAG);
    if (hdr == NULL) {
        return;
    }

    NTSTATUS status = SyncLowerVolumeIo(
        VolExt->LowerDeviceObject,
        IRP_MJ_READ,
        hdr,
        SENTRYONE_HEADER_SIZE,
        0
    );

    if (!NT_SUCCESS(status)) {
        KdPrint(("SentryOne: ProbeOnDiskHeader failed on %ws (status=0x%08X)\n",
            VolExt->DeviceName, status));
        ExFreePoolWithTag(hdr, SENTRYONE_POOL_TAG);
        return;
    }

    BOOLEAN detectedLocked = FALSE;
    KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
    if (!VolExt->HeaderProbed && !VolExt->TransitionInProgress && VolExt->State == SentryOneStateUnprotected) {
        VolExt->HeaderProbed = TRUE;
        if (hdr->Magic == SENTRYONE_HEADER_MAGIC &&
            hdr->Version == SENTRYONE_HEADER_VER &&
            hdr->KdfIterations > 0 &&
            hdr->KdfIterations <= SENTRYONE_MAX_PBKDF2_ITERATIONS) {
            VolExt->KdfIterations = hdr->KdfIterations;
            RtlCopyMemory(VolExt->KeySalt, hdr->Salt, SENTRYONE_SALT_SIZE);
            RtlCopyMemory(VolExt->KeyVerifier, hdr->KeyVerifier, SENTRYONE_KEY_VERIFIER_SIZE);
            VolExt->HasKey = FALSE;
            VolExt->CryptoKey = NULL;
            VolExt->State = SentryOneStateProtectedLocked;
            detectedLocked = TRUE;
        }
    }
    KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

    if (detectedLocked) {
        KdPrint(("SentryOne: Detected protected volume %ws (VolId=%lu) -> LOCKED\n",
            VolExt->DeviceName, VolExt->VolumeId));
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