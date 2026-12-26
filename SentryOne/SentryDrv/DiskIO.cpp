#include "DiskIO.h"
#include "Ioctl.h"
#include "Helper.h"

static BOOLEAN IsValidProtectedIoRange(
    _In_ LARGE_INTEGER ByteOffset,
    _In_ ULONG Length,
    _In_ ULONGLONG UsableLength
)
{
    if (ByteOffset.QuadPart < 0 || UsableLength == 0) {
        return FALSE;
    }

    ULONGLONG offset = (ULONGLONG)ByteOffset.QuadPart;
    if ((offset % SENTRYONE_SECTOR_SIZE) != 0 || (Length % SENTRYONE_SECTOR_SIZE) != 0) {
        return FALSE;
    }

    if (offset > (ULONGLONG)MAXLONGLONG || (ULONGLONG)Length > (ULONGLONG)MAXLONGLONG - offset) {
        return FALSE;
    }

    // Never allow reads/writes into the reserved dual tail headers [UsableLength, PhysicalLength)
    if (offset > UsableLength || (ULONGLONG)Length > UsableLength - offset) {
        return FALSE;
    }

    return TRUE;
}

NTSTATUS ReadCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    PREAD_IO_CONTEXT ctx = (PREAD_IO_CONTEXT)Context;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    if (NT_SUCCESS(Irp->IoStatus.Status) && Irp->IoStatus.Information > 0 && ctx != NULL && ctx->CryptoKey != NULL) {
        if (Irp->MdlAddress == NULL) {
            Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
            Irp->IoStatus.Information = 0;
        }
        else {
            PUCHAR dataBuf = (PUCHAR)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
            if (dataBuf == NULL) {
                Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
                Irp->IoStatus.Information = 0;
            }
            else {
                // Current stack location still holds the logical ByteOffset
                PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
                ULONGLONG logicalOffset = (ULONGLONG)irpSp->Parameters.Read.ByteOffset.QuadPart;
                ULONG mdlByteCount = MmGetMdlByteCount(Irp->MdlAddress);

                if (Irp->IoStatus.Information > (ULONG_PTR)mdlByteCount) {
                    Irp->IoStatus.Status = STATUS_DATA_ERROR;
                    Irp->IoStatus.Information = 0;
                }
                else {
                    ULONG bytesRead = (ULONG)Irp->IoStatus.Information;
                    NTSTATUS decStatus = XtsTransformBuffer(ctx->CryptoKey, dataBuf, bytesRead, logicalOffset, FALSE);
                    if (!NT_SUCCESS(decStatus)) {
                        Irp->IoStatus.Status = decStatus;
                        Irp->IoStatus.Information = 0;
                    }
                }
            }
        }
    }

    if (ctx != NULL) {
        ReleaseCryptoKey(ctx->CryptoKey);
        ExFreePoolWithTag(ctx, SENTRYONE_POOL_TAG);
    }

    IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

// ============================================================================
// IRP_MJ_READ Dispatch
// ============================================================================
NTSTATUS DispatchRead(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (volExt->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    NTSTATUS lockStatus = IoAcquireRemoveLock(&volExt->RemoveLock, Irp);
    if (!NT_SUCCESS(lockStatus)) {
        Irp->IoStatus.Status = lockStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return lockStatus;
    }

    SENTRYONE_VOLUME_STATE state;
    BOOLEAN transitioning = FALSE;
    ULONGLONG usableLength = 0;
    PSENTRYONE_CRYPTO_KEY keyCtx = AcquireVolumeCryptoKey(volExt, &state, &transitioning, &usableLength);

    if (transitioning) {
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_DEVICE_BUSY;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_DEVICE_BUSY;
    }

    if (state == SentryOneStateProtectedLocked) {
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_ACCESS_DENIED;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG readLen = irpSp->Parameters.Read.Length;

    if (state == SentryOneStateUnprotected || readLen == 0) {
        ReleaseCryptoKey(keyCtx);
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, RemoveLockCompletionRoutine, NULL, TRUE, TRUE, TRUE);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }

    if (keyCtx == NULL || Irp->MdlAddress == NULL ||
        !IsValidProtectedIoRange(irpSp->Parameters.Read.ByteOffset, readLen, usableLength)) {
        ReleaseCryptoKey(keyCtx);
        NTSTATUS failStatus = (keyCtx == NULL) ? STATUS_ACCESS_DENIED : STATUS_INVALID_PARAMETER;
        Irp->IoStatus.Status = failStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return failStatus;
    }

    PREAD_IO_CONTEXT ctx = (PREAD_IO_CONTEXT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(READ_IO_CONTEXT), SENTRYONE_POOL_TAG);
    if (ctx == NULL) {
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->CryptoKey = keyCtx;

    // PROTECTED_UNLOCKED: Logical offset == physical offset (headers live in reserved tail)
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, ReadCompletionRoutine, ctx, TRUE, TRUE, TRUE);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}

NTSTATUS WriteCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
)
{
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    PWRITE_SHADOW_CONTEXT ctx = (PWRITE_SHADOW_CONTEXT)Context;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    if (ctx != NULL) {
        Irp->MdlAddress = ctx->OriginalMdl;
        IoFreeMdl(ctx->ShadowMdl);
        ExFreePoolWithTag(ctx->ShadowBuffer, SENTRYONE_POOL_TAG);
        ExFreePoolWithTag(ctx, SENTRYONE_POOL_TAG);
    }

    IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

// ============================================================================
// IRP_MJ_WRITE Dispatch
// ============================================================================
NTSTATUS DispatchWrite(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (volExt->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    NTSTATUS lockStatus = IoAcquireRemoveLock(&volExt->RemoveLock, Irp);
    if (!NT_SUCCESS(lockStatus)) {
        Irp->IoStatus.Status = lockStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return lockStatus;
    }

    SENTRYONE_VOLUME_STATE state;
    BOOLEAN transitioning = FALSE;
    ULONGLONG usableLength = 0;
    PSENTRYONE_CRYPTO_KEY keyCtx = AcquireVolumeCryptoKey(volExt, &state, &transitioning, &usableLength);

    if (transitioning) {
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_DEVICE_BUSY;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_DEVICE_BUSY;
    }

    if (state == SentryOneStateProtectedLocked) {
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_ACCESS_DENIED;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG writeLen = irpSp->Parameters.Write.Length;
    if (state == SentryOneStateUnprotected || writeLen == 0) {
        ReleaseCryptoKey(keyCtx);
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, RemoveLockCompletionRoutine, NULL, TRUE, TRUE, TRUE);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }

    if (keyCtx == NULL || Irp->MdlAddress == NULL ||
        MmGetMdlByteCount(Irp->MdlAddress) < writeLen ||
        !IsValidProtectedIoRange(irpSp->Parameters.Write.ByteOffset, writeLen, usableLength)) {
        ReleaseCryptoKey(keyCtx);
        NTSTATUS failStatus = (keyCtx == NULL) ? STATUS_ACCESS_DENIED : STATUS_INVALID_PARAMETER;
        Irp->IoStatus.Status = failStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return failStatus;
    }

    PUCHAR srcBuf = (PUCHAR)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
    if (srcBuf == NULL) {
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PWRITE_SHADOW_CONTEXT ctx = (PWRITE_SHADOW_CONTEXT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(WRITE_SHADOW_CONTEXT), SENTRYONE_POOL_TAG);
    PUCHAR shadowBuf = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, writeLen, SENTRYONE_POOL_TAG);

    if (ctx == NULL || shadowBuf == NULL) {
        if (ctx) ExFreePoolWithTag(ctx, SENTRYONE_POOL_TAG);
        if (shadowBuf) ExFreePoolWithTag(shadowBuf, SENTRYONE_POOL_TAG);
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PMDL shadowMdl = IoAllocateMdl(shadowBuf, writeLen, FALSE, FALSE, NULL);
    if (shadowMdl == NULL) {
        ExFreePoolWithTag(shadowBuf, SENTRYONE_POOL_TAG);
        ExFreePoolWithTag(ctx, SENTRYONE_POOL_TAG);
        ReleaseCryptoKey(keyCtx);
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    MmBuildMdlForNonPagedPool(shadowMdl);

    RtlCopyMemory(shadowBuf, srcBuf, writeLen);
    ULONGLONG logicalOffset = (ULONGLONG)irpSp->Parameters.Write.ByteOffset.QuadPart;
    NTSTATUS encStatus = XtsTransformBuffer(keyCtx, shadowBuf, writeLen, logicalOffset, TRUE);
    ReleaseCryptoKey(keyCtx);

    if (!NT_SUCCESS(encStatus)) {
        RtlSecureZeroMemory(shadowBuf, writeLen);
        IoFreeMdl(shadowMdl);
        ExFreePoolWithTag(shadowBuf, SENTRYONE_POOL_TAG);
        ExFreePoolWithTag(ctx, SENTRYONE_POOL_TAG);
        Irp->IoStatus.Status = encStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return encStatus;
    }

    ctx->OriginalMdl = Irp->MdlAddress;
    ctx->ShadowMdl = shadowMdl;
    ctx->ShadowBuffer = shadowBuf;
    Irp->MdlAddress = shadowMdl;

    // Logical offset == physical offset (headers live in reserved tail)
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, WriteCompletionRoutine, ctx, TRUE, TRUE, TRUE);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}

NTSTATUS WriteOnDiskHeader(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ BOOLEAN WriteValidHeader,
    _In_ ULONGLONG PhysicalLength,
    _In_ ULONGLONG UsableLength,
    _In_ ULONG HeaderFlags,
    _In_ ULONG KdfIterations,
    _In_reads_bytes_opt_(SENTRYONE_SALT_SIZE) const UCHAR* Salt,
    _In_reads_bytes_opt_(SENTRYONE_KEY_VERIFIER_SIZE) const UCHAR* KeyVerifier
)
{
    if (PhysicalLength < SENTRYONE_MIN_VOLUME_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONGLONG maxUsable = 0;
    ULONGLONG backupOffset = 0;
    ULONGLONG primaryOffset = 0;
    ComputeTailLayout(PhysicalLength, &maxUsable, &backupOffset, &primaryOffset);

    PSENTRYONE_DISK_HEADER hdr = (PSENTRYONE_DISK_HEADER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, SENTRYONE_HEADER_SIZE, SENTRYONE_POOL_TAG);
    if (hdr == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(hdr, SENTRYONE_HEADER_SIZE);
    if (WriteValidHeader) {
        if (Salt == NULL || KeyVerifier == NULL || KdfIterations == 0 ||
            UsableLength == 0 || UsableLength > maxUsable ||
            (UsableLength % SENTRYONE_SECTOR_SIZE) != 0) {
            ExFreePoolWithTag(hdr, SENTRYONE_POOL_TAG);
            return STATUS_INVALID_PARAMETER;
        }
        hdr->Magic = SENTRYONE_HEADER_MAGIC;
        hdr->Version = SENTRYONE_HEADER_VER;
        hdr->KdfIterations = KdfIterations;
        hdr->HeaderFlags = HeaderFlags;
        hdr->Reserved0 = 0;
        hdr->UsableLength = UsableLength;
        RtlCopyMemory(hdr->Salt, Salt, SENTRYONE_SALT_SIZE);
        RtlCopyMemory(hdr->KeyVerifier, KeyVerifier, SENTRYONE_KEY_VERIFIER_SIZE);
        hdr->HeaderChecksum = ComputeHeaderChecksum(hdr);
    }

    // Write backup header first, then primary header so an interrupted write leaves one consistent copy
    NTSTATUS status = SyncLowerVolumeIo(
        VolExt->LowerDeviceObject,
        IRP_MJ_WRITE,
        hdr,
        SENTRYONE_HEADER_SIZE,
        backupOffset
    );
    if (NT_SUCCESS(status)) {
        status = SyncLowerVolumeIo(
            VolExt->LowerDeviceObject,
            IRP_MJ_WRITE,
            hdr,
            SENTRYONE_HEADER_SIZE,
            primaryOffset
        );
    }

    RtlSecureZeroMemory(hdr, SENTRYONE_HEADER_SIZE);
    ExFreePoolWithTag(hdr, SENTRYONE_POOL_TAG);
    return status;
}

NTSTATUS TransformVolumeInPlace(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _In_ ULONGLONG UsableLength,
    _In_ BOOLEAN Encrypt,
    _Out_ PULONGLONG OutBytesTransformed
)
{
    *OutBytesTransformed = 0;

    if (KeyCtx == NULL || (UsableLength % SENTRYONE_SECTOR_SIZE) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (UsableLength == 0) {
        return STATUS_SUCCESS;
    }

    ULONG bufSize = SENTRYONE_TRANSFORM_CHUNK_SIZE;
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, bufSize, SENTRYONE_POOL_TAG);
    if (buf == NULL) {
        bufSize = SENTRYONE_HEADER_SIZE;
        buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, bufSize, SENTRYONE_POOL_TAG);
        if (buf == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    NTSTATUS status = STATUS_SUCCESS;
    ULONGLONG offset = 0;
    while (offset < UsableLength) {
        ULONGLONG remaining = UsableLength - offset;
        ULONG chunkLen = (remaining < (ULONGLONG)bufSize) ? (ULONG)remaining : bufSize;

        status = SyncLowerVolumeIo(
            VolExt->LowerDeviceObject,
            IRP_MJ_READ,
            buf,
            chunkLen,
            offset
        );
        if (!NT_SUCCESS(status)) {
            break;
        }

        status = XtsTransformBuffer(KeyCtx, buf, chunkLen, offset, Encrypt);
        if (!NT_SUCCESS(status)) {
            break;
        }

        status = SyncLowerVolumeIo(
            VolExt->LowerDeviceObject,
            IRP_MJ_WRITE,
            buf,
            chunkLen,
            offset
        );
        if (!NT_SUCCESS(status)) {
            break;
        }

        offset += chunkLen;
        *OutBytesTransformed = offset;
    }

    RtlSecureZeroMemory(buf, bufSize);
    ExFreePoolWithTag(buf, SENTRYONE_POOL_TAG);
    return status;
}

PSENTRYONE_CRYPTO_KEY AcquireVolumeCryptoKey(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_ SENTRYONE_VOLUME_STATE* OutState,
    _Out_ BOOLEAN* OutTransitioning,
    _Out_ PULONGLONG OutUsableLength
)
{
    KIRQL oldIrql;
    PSENTRYONE_CRYPTO_KEY keyCtx = NULL;

    KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
    *OutState = VolExt->State;
    *OutTransitioning = VolExt->TransitionInProgress;
    *OutUsableLength = VolExt->UsableLength;

    if (!VolExt->TransitionInProgress &&
        VolExt->State == SentryOneStateProtectedUnlocked &&
        VolExt->HasKey && VolExt->CryptoKey != NULL) {
        keyCtx = VolExt->CryptoKey;
        ReferenceCryptoKey(keyCtx);
    }
    KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

    return keyCtx;
}
