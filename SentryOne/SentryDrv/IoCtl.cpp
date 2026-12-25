#pragma once
#include "Ioctl.h"

 NTSTATUS DispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ctrlExt = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;

    /*if (ctrlExt->Type == DevTypeVolumeFilter) {
        PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
        PIO_STACK_LOCATION volSp = IoGetCurrentIrpStackLocation(Irp);

        if (volSp->Parameters.DeviceIoControl.IoControlCode == IOCTL_VOLUME_ONLINE) {
            KEVENT event;
            KeInitializeEvent(&event, NotificationEvent, FALSE);

            IoCopyCurrentIrpStackLocationToNext(Irp);
            IoSetCompletionRoutine(Irp, PnpStartCompletionRoutine, &event, TRUE, TRUE, TRUE);

            NTSTATUS volStatus = IoCallDriver(volExt->LowerDeviceObject, Irp);
            if (volStatus == STATUS_PENDING) {
                KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
                volStatus = Irp->IoStatus.Status;
            }

            if (NT_SUCCESS(volStatus)) {
                ProbeOnDiskHeader(volExt);
            }

            Irp->IoStatus.Status = volStatus;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return volStatus;
        }

        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }*/
    if (ctrlExt->Type == DevTypeVolumeFilter) {
        PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
        PIO_STACK_LOCATION volSp = IoGetCurrentIrpStackLocation(Irp);
        ULONG volIoctl = volSp->Parameters.DeviceIoControl.IoControlCode;

        if (volIoctl == IOCTL_VOLUME_ONLINE) {
            KEVENT event;
            KeInitializeEvent(&event, NotificationEvent, FALSE);

            IoCopyCurrentIrpStackLocationToNext(Irp);
            IoSetCompletionRoutine(Irp, PnpStartCompletionRoutine, &event, TRUE, TRUE, TRUE);

            NTSTATUS volStatus = IoCallDriver(volExt->LowerDeviceObject, Irp);
            if (volStatus == STATUS_PENDING) {
                KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
                volStatus = Irp->IoStatus.Status;
            }

            if (NT_SUCCESS(volStatus)) {
                ProbeOnDiskHeader(volExt);
            }

            Irp->IoStatus.Status = volStatus;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return volStatus;
        }

        if (volIoctl == IOCTL_DISK_GET_LENGTH_INFO ||
            volIoctl == IOCTL_DISK_GET_PARTITION_INFO_EX ||
            volIoctl == IOCTL_DISK_GET_PARTITION_INFO) {

            KIRQL oldIrql;
            XORFVE_VOLUME_STATE state;
            KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
            state = volExt->State;
            KeReleaseSpinLock(&volExt->StateLock, oldIrql);

            if (state != XorFveStateUnprotected) {
                IoCopyCurrentIrpStackLocationToNext(Irp);
                IoSetCompletionRoutine(Irp, VolumeLengthCompletionRoutine, NULL, TRUE, TRUE, TRUE);
                return IoCallDriver(volExt->LowerDeviceObject, Irp);
            }
        }

        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG ioctl = irpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = irpSp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID sysBuf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    switch (ioctl) {

    case IOCTL_XORFVE_QUERY_VOLUMES: {
        if (outLen < sizeof(XORFVE_QUERY_RESPONSE)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PXORFVE_QUERY_RESPONSE resp = (PXORFVE_QUERY_RESPONSE)sysBuf;
        RtlZeroMemory(resp, sizeof(XORFVE_QUERY_RESPONSE));

        KIRQL oldIrql;
        KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
        for (PLIST_ENTRY e = g_VolumeList.Flink; e != &g_VolumeList && resp->Count < XORFVE_MAX_VOLUMES; e = e->Flink) {
            PVOLUME_FILTER_EXTENSION v = CONTAINING_RECORD(e, VOLUME_FILTER_EXTENSION, ListEntry);
            PXORFVE_VOLUME_INFO slot = &resp->Volumes[resp->Count++];

            slot->VolumeId = v->VolumeId;
            RtlStringCchCopyW(slot->DeviceName, XORFVE_VOL_NAME_LEN, v->DeviceName);

            KeAcquireSpinLockAtDpcLevel(&v->StateLock);
            slot->State = v->State;
            slot->HasKeyLoaded = v->HasKey;
            KeReleaseSpinLockFromDpcLevel(&v->StateLock);
        }
        KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

        info = sizeof(XORFVE_QUERY_RESPONSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_XORFVE_GET_SESSION_NONCE: {
        if (outLen < sizeof(XORFVE_NONCE_RESPONSE)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        UCHAR tempNonce[XORFVE_KEY_SIZE];
        GenerateRandomBytes(tempNonce, XORFVE_KEY_SIZE);

        PXORFVE_NONCE_RESPONSE resp = (PXORFVE_NONCE_RESPONSE)sysBuf;
        KIRQL oldIrql;

        KeAcquireSpinLock(&g_NonceLock, &oldIrql);
        g_ActiveSessionId++;
        RtlCopyMemory(g_ActiveNonce, tempNonce, XORFVE_KEY_SIZE);
        g_NonceValid = TRUE;

        resp->SessionId = g_ActiveSessionId;
        RtlCopyMemory(resp->Nonce, g_ActiveNonce, XORFVE_KEY_SIZE);
        KeReleaseSpinLock(&g_NonceLock, oldIrql);

        RtlSecureZeroMemory(tempNonce, sizeof(tempNonce));

        info = sizeof(XORFVE_NONCE_RESPONSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_XORFVE_PROTECT_VOLUME: {
        if (inLen < sizeof(XORFVE_KEY_REQUEST)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PXORFVE_KEY_REQUEST req = (PXORFVE_KEY_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId);
        if (!v) { status = STATUS_NOT_FOUND; break; }

        UCHAR plainKey[XORFVE_KEY_SIZE];
        status = UnmaskAndConsumeSessionKey(req, plainKey);
        RtlSecureZeroMemory(sysBuf, inLen);

        if (NT_SUCCESS(status)) {
            ULONG keyHash = ComputeKeyHash(plainKey);

            // Write persistent 4KB header to physical offset 0 at PASSIVE_LEVEL
            status = WriteOnDiskHeader(v, TRUE, keyHash);
            if (NT_SUCCESS(status)) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (v->State != XorFveStateUnprotected) {
                    status = STATUS_INVALID_DEVICE_STATE;
                }
                else {
                    for (ULONG i = 0; i < XORFVE_KEY_SIZE; i++) {
                        v->ObfuscatedKey[i] = plainKey[i] ^ g_BootKeyCookie[i];
                    }
                    v->ExpectedKeyHash = keyHash;
                    v->HasKey = TRUE;
                    v->State = XorFveStateProtectedUnlocked;
                    status = STATUS_SUCCESS;
                }
                KeReleaseSpinLock(&v->StateLock, oldIrql);
            }
            RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        }
        break;
    }

    case IOCTL_XORFVE_UNLOCK_VOLUME: {
        if (inLen < sizeof(XORFVE_KEY_REQUEST)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PXORFVE_KEY_REQUEST req = (PXORFVE_KEY_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId);
        if (!v) { status = STATUS_NOT_FOUND; break; }

        UCHAR plainKey[XORFVE_KEY_SIZE];
        status = UnmaskAndConsumeSessionKey(req, plainKey);
        RtlSecureZeroMemory(sysBuf, inLen);

        if (NT_SUCCESS(status)) {
            ULONG incomingHash = ComputeKeyHash(plainKey);
            KIRQL oldIrql;
            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->State != XorFveStateProtectedLocked) {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            else if (incomingHash != v->ExpectedKeyHash) {
                status = STATUS_WRONG_PASSWORD;
            }
            else {
                for (ULONG i = 0; i < XORFVE_KEY_SIZE; i++) {
                    v->ObfuscatedKey[i] = plainKey[i] ^ g_BootKeyCookie[i];
                }
                v->HasKey = TRUE;
                v->State = XorFveStateProtectedUnlocked;
                status = STATUS_SUCCESS;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);
            RtlSecureZeroMemory(plainKey, sizeof(plainKey));
        }
        break;
    }

    case IOCTL_XORFVE_LOCK_VOLUME: {
        if (inLen < sizeof(XORFVE_VOLUME_OP_REQUEST)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PXORFVE_VOLUME_OP_REQUEST req = (PXORFVE_VOLUME_OP_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId);
        if (!v) { status = STATUS_NOT_FOUND; break; }

        KIRQL oldIrql;
        KeAcquireSpinLock(&v->StateLock, &oldIrql);
        if (v->State != XorFveStateProtectedUnlocked) {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else {
            RtlSecureZeroMemory(v->ObfuscatedKey, sizeof(v->ObfuscatedKey));
            v->HasKey = FALSE;
            v->State = XorFveStateProtectedLocked;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&v->StateLock, oldIrql);
        break;
    }

    case IOCTL_XORFVE_UNPROTECT_VOLUME: {
        if (inLen < sizeof(XORFVE_VOLUME_OP_REQUEST)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PXORFVE_VOLUME_OP_REQUEST req = (PXORFVE_VOLUME_OP_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId);
        if (!v) { status = STATUS_NOT_FOUND; break; }

        // Wipe the on-disk header first at PASSIVE_LEVEL
        status = WriteOnDiskHeader(v, FALSE, 0);
        if (NT_SUCCESS(status)) {
            KIRQL oldIrql;
            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->State != XorFveStateProtectedUnlocked) {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            else {
                RtlSecureZeroMemory(v->ObfuscatedKey, sizeof(v->ObfuscatedKey));
                v->HasKey = FALSE;
                v->ExpectedKeyHash = 0;
                v->State = XorFveStateUnprotected;
                status = STATUS_SUCCESS;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);
        }
        break;
    }
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

 NTSTATUS DispatchPassThrough(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ext = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (ext->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}

 NTSTATUS DispatchCreateClose(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ext = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (ext->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}
 NTSTATUS VolumeLengthCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    if (NT_SUCCESS(Irp->IoStatus.Status) && Irp->AssociatedIrp.SystemBuffer != NULL) {
        PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
        ULONG ioctl = irpSp->Parameters.DeviceIoControl.IoControlCode;
        ULONG_PTR info = Irp->IoStatus.Information;

        if (ioctl == IOCTL_DISK_GET_LENGTH_INFO && info >= sizeof(GET_LENGTH_INFORMATION)) {
            PGET_LENGTH_INFORMATION lenInfo = (PGET_LENGTH_INFORMATION)Irp->AssociatedIrp.SystemBuffer;
            if (lenInfo->Length.QuadPart > XORFVE_HEADER_SIZE) {
                lenInfo->Length.QuadPart -= XORFVE_HEADER_SIZE;
            }
        }
        else if (ioctl == IOCTL_DISK_GET_PARTITION_INFO_EX && info >= sizeof(PARTITION_INFORMATION_EX)) {
            PPARTITION_INFORMATION_EX partInfo = (PPARTITION_INFORMATION_EX)Irp->AssociatedIrp.SystemBuffer;
            if (partInfo->PartitionLength.QuadPart > XORFVE_HEADER_SIZE) {
                partInfo->PartitionLength.QuadPart -= XORFVE_HEADER_SIZE;
            }
        }
        else if (ioctl == IOCTL_DISK_GET_PARTITION_INFO && info >= sizeof(PARTITION_INFORMATION)) {
            PPARTITION_INFORMATION partInfo = (PPARTITION_INFORMATION)Irp->AssociatedIrp.SystemBuffer;
            if (partInfo->PartitionLength.QuadPart > XORFVE_HEADER_SIZE) {
                partInfo->PartitionLength.QuadPart -= XORFVE_HEADER_SIZE;
            }
        }
    }

    return STATUS_SUCCESS;


}

NTSTATUS UnmaskAndConsumeSessionKey(
     _In_ PXORFVE_KEY_REQUEST Req,
     _Out_writes_bytes_(XORFVE_KEY_SIZE) PUCHAR OutPlainKey
 )
 {
     KIRQL oldIrql;
     NTSTATUS status = STATUS_ACCESS_DENIED;

     KeAcquireSpinLock(&g_NonceLock, &oldIrql);
     if (g_NonceValid && Req->SessionId == g_ActiveSessionId) {
         for (ULONG i = 0; i < XORFVE_KEY_SIZE; i++) {
             OutPlainKey[i] = Req->MaskedKey[i] ^ g_ActiveNonce[i];
         }
         RtlSecureZeroMemory(g_ActiveNonce, sizeof(g_ActiveNonce));
         g_NonceValid = FALSE;
         status = STATUS_SUCCESS;
     }
     KeReleaseSpinLock(&g_NonceLock, oldIrql);

     if (NT_SUCCESS(status)) {
         if (ComputeKeyHash(OutPlainKey) != Req->KeyCheckHash) {
             RtlSecureZeroMemory(OutPlainKey, XORFVE_KEY_SIZE);
             status = STATUS_DATA_ERROR;
         }
     }

     return status;
 }


