#include "DiskIO.h"

static NTSTATUS ReadCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(Context);
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    if (NT_SUCCESS(Irp->IoStatus.Status) && Irp->IoStatus.Information > 0 && Irp->MdlAddress != NULL) {
        UCHAR plainKey[XORFVE_KEY_SIZE];
        XORFVE_VOLUME_STATE state;

        if (TryGetVolumePlainKey(volExt, plainKey, &state)) {
            PUCHAR dataBuf = (PUCHAR)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
            if (dataBuf != NULL) {
                // Current stack location still holds the logical ByteOffset
                PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
                ULONGLONG logicalOffset = (ULONGLONG)irpSp->Parameters.Read.ByteOffset.QuadPart;
                ULONG bytesRead = (ULONG)Irp->IoStatus.Information;

                XorTransformBuffer(dataBuf, bytesRead, logicalOffset, plainKey);
            }
            RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        }
    }

    return STATUS_SUCCESS;
}

// ============================================================================
// IRP_MJ_READ Dispatch
// ============================================================================
static NTSTATUS DispatchRead(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (volExt->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    KIRQL oldIrql;
    XORFVE_VOLUME_STATE state;
    KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
    state = volExt->State;
    KeReleaseSpinLock(&volExt->StateLock, oldIrql);

    if (state == XorFveStateProtectedLocked) {
        Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_ACCESS_DENIED;
    }

    if (state == XorFveStateUnprotected) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }

    // PROTECTED_UNLOCKED: Shift physical read offset past the 4KB header
    IoCopyCurrentIrpStackLocationToNext(Irp);
    PIO_STACK_LOCATION nextSp = IoGetNextIrpStackLocation(Irp);
    nextSp->Parameters.Read.ByteOffset.QuadPart += XORFVE_HEADER_SIZE;

    IoSetCompletionRoutine(Irp, ReadCompletionRoutine, NULL, TRUE, TRUE, TRUE);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}


static NTSTATUS WriteCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PWRITE_SHADOW_CONTEXT ctx = (PWRITE_SHADOW_CONTEXT)Context;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    if (ctx != NULL) {
        Irp->MdlAddress = ctx->OriginalMdl;
        IoFreeMdl(ctx->ShadowMdl);
        ExFreePoolWithTag(ctx->ShadowBuffer, XORFVE_POOL_TAG);
        ExFreePoolWithTag(ctx, XORFVE_POOL_TAG);
    }

    return STATUS_SUCCESS;
}

// ============================================================================
// IRP_MJ_WRITE Dispatch
// ============================================================================
static NTSTATUS DispatchWrite(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (volExt->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    UCHAR plainKey[XORFVE_KEY_SIZE];
    XORFVE_VOLUME_STATE state;
    BOOLEAN hasKey = TryGetVolumePlainKey(volExt, plainKey, &state);

    if (state == XorFveStateProtectedLocked) {
        RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_ACCESS_DENIED;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG writeLen = irpSp->Parameters.Write.Length;
    if (!hasKey || writeLen == 0 || Irp->MdlAddress == NULL) {
        RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }

    PUCHAR srcBuf = (PUCHAR)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
    if (srcBuf == NULL) {
        RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PWRITE_SHADOW_CONTEXT ctx = (PWRITE_SHADOW_CONTEXT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(WRITE_SHADOW_CONTEXT), XORFVE_POOL_TAG);
    PUCHAR shadowBuf = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, writeLen, XORFVE_POOL_TAG);

    if (ctx == NULL || shadowBuf == NULL) {
        if (ctx) ExFreePoolWithTag(ctx, XORFVE_POOL_TAG);
        if (shadowBuf) ExFreePoolWithTag(shadowBuf, XORFVE_POOL_TAG);
        RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PMDL shadowMdl = IoAllocateMdl(shadowBuf, writeLen, FALSE, FALSE, NULL);
    if (shadowMdl == NULL) {
        ExFreePoolWithTag(shadowBuf, XORFVE_POOL_TAG);
        ExFreePoolWithTag(ctx, XORFVE_POOL_TAG);
        RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    MmBuildMdlForNonPagedPool(shadowMdl);

    RtlCopyMemory(shadowBuf, srcBuf, writeLen);
    ULONGLONG logicalOffset = (ULONGLONG)irpSp->Parameters.Write.ByteOffset.QuadPart;
    XorTransformBuffer(shadowBuf, writeLen, logicalOffset, plainKey);
    RtlSecureZeroMemory(plainKey, sizeof(plainKey));

    ctx->OriginalMdl = Irp->MdlAddress;
    ctx->ShadowMdl = shadowMdl;
    ctx->ShadowBuffer = shadowBuf;
    Irp->MdlAddress = shadowMdl;

    // Shift physical write offset past the 4KB header
    IoCopyCurrentIrpStackLocationToNext(Irp);
    PIO_STACK_LOCATION nextSp = IoGetNextIrpStackLocation(Irp);
    nextSp->Parameters.Write.ByteOffset.QuadPart += XORFVE_HEADER_SIZE;

    IoSetCompletionRoutine(Irp, WriteCompletionRoutine, ctx, TRUE, TRUE, TRUE);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}

static NTSTATUS WriteOnDiskHeader(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ BOOLEAN WriteValidHeader,
    _In_ ULONG ExpectedKeyHash
)
{
    PXORFVE_DISK_HEADER hdr = (PXORFVE_DISK_HEADER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, XORFVE_HEADER_SIZE, XORFVE_POOL_TAG);
    if (hdr == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(hdr, XORFVE_HEADER_SIZE);
    if (WriteValidHeader) {
        hdr->Magic = XORFVE_HEADER_MAGIC;
        hdr->Version = XORFVE_HEADER_VER;
        hdr->ExpectedKeyHash = ExpectedKeyHash;
    }

    NTSTATUS status = SyncLowerVolumeIo(
        VolExt->LowerDeviceObject,
        IRP_MJ_WRITE,
        hdr,
        XORFVE_HEADER_SIZE,
        0
    );

    ExFreePoolWithTag(hdr, XORFVE_POOL_TAG);
    return status;
}

static BOOLEAN TryGetVolumePlainKey(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_writes_bytes_(XORFVE_KEY_SIZE) PUCHAR OutPlainKey,
    _Out_ XORFVE_VOLUME_STATE* OutState
)
{
    KIRQL oldIrql;
    BOOLEAN gotKey = FALSE;

    KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
    *OutState = VolExt->State;

    if (VolExt->State == XorFveStateProtectedUnlocked && VolExt->HasKey) {
        for (ULONG i = 0; i < XORFVE_KEY_SIZE; i++) {
            OutPlainKey[i] = VolExt->ObfuscatedKey[i] ^ g_BootKeyCookie[i];
        }
        gotKey = TRUE;
    }
    KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

    return gotKey;
}