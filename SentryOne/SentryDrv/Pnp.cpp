#include "Pnp.h"
#include "Crypto.h"


 NTSTATUS DispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ctrlExt = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (ctrlExt->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    NTSTATUS status = IoAcquireRemoveLock(&volExt->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

    switch (irpSp->MinorFunction) {

    case IRP_MN_START_DEVICE: {
        // Forward synchronously so the lower volume driver starts first
        KEVENT event;
        KeInitializeEvent(&event, NotificationEvent, FALSE);

        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, PnpStartCompletionRoutine, &event, TRUE, TRUE, TRUE);

        status = IoCallDriver(volExt->LowerDeviceObject, Irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = Irp->IoStatus.Status;
        }

        // Now that the volume is started, probe physical offset 0 for our header
        if (NT_SUCCESS(status)) {
            KIRQL startIrql;
            KeAcquireSpinLock(&volExt->StateLock, &startIrql);
            volExt->VolumeStarted = TRUE;
            KeReleaseSpinLock(&volExt->StateLock, startIrql);
            ProbeOnDiskHeader(volExt);
        }

        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return status;
    }

    case IRP_MN_SURPRISE_REMOVAL: {
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
        if (volExt->InVolumeList) {
            RemoveEntryList(&volExt->ListEntry);
            volExt->InVolumeList = FALSE;
        }
        KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

        PSENTRYONE_CRYPTO_KEY oldKey = NULL;
        PSENTRYONE_CRYPTO_KEY oldTransformKey = NULL;
        KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
        volExt->VolumeStarted = FALSE;
        oldKey = volExt->CryptoKey;
        volExt->CryptoKey = NULL;
        oldTransformKey = volExt->TransformKey;
        volExt->TransformKey = NULL;
        volExt->TransformActive = FALSE;
        volExt->TransformOwner = NULL;
        volExt->TransitionInProgress = FALSE;
        volExt->HasKey = FALSE;
        volExt->HeaderVersion = 0;
        volExt->HasRecoveryKey = FALSE;
        volExt->KdfIterations = 0;
        volExt->TransformKdfIterations = 0;
        volExt->TransformHasRecoveryKey = FALSE;
        RtlSecureZeroMemory(volExt->KeySalt, sizeof(volExt->KeySalt));
        RtlSecureZeroMemory(volExt->KeyVerifier, sizeof(volExt->KeyVerifier));
        RtlSecureZeroMemory(&volExt->PasswordSlot, sizeof(volExt->PasswordSlot));
        RtlSecureZeroMemory(&volExt->RecoverySlot, sizeof(volExt->RecoverySlot));
        RtlSecureZeroMemory(volExt->TransformSalt, sizeof(volExt->TransformSalt));
        RtlSecureZeroMemory(volExt->TransformVerifier, sizeof(volExt->TransformVerifier));
        RtlSecureZeroMemory(&volExt->TransformPasswordSlot, sizeof(volExt->TransformPasswordSlot));
        RtlSecureZeroMemory(&volExt->TransformRecoverySlot, sizeof(volExt->TransformRecoverySlot));
        if (volExt->State == SentryOneStateProtectedUnlocked) {
            volExt->State = SentryOneStateProtectedLocked;
        }
        KeReleaseSpinLock(&volExt->StateLock, oldIrql);

        ReleaseCryptoKey(oldTransformKey);
        ReleaseCryptoKey(oldKey);

        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(volExt->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return status;
    }

    case IRP_MN_REMOVE_DEVICE: {
        // 1. Remove from global volume list so IOCTLs can't touch a dying device
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
        if (volExt->InVolumeList) {
            RemoveEntryList(&volExt->ListEntry);
            volExt->InVolumeList = FALSE;
        }
        KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

        // 2. Detach active crypto key and scrub metadata
        PSENTRYONE_CRYPTO_KEY oldKey = NULL;
        PSENTRYONE_CRYPTO_KEY oldTransformKey = NULL;
        KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
        oldKey = volExt->CryptoKey;
        volExt->CryptoKey = NULL;
        oldTransformKey = volExt->TransformKey;
        volExt->TransformKey = NULL;
        volExt->TransformActive = FALSE;
        volExt->TransformOwner = NULL;
        volExt->TransitionInProgress = FALSE;
        volExt->HasKey = FALSE;
        volExt->HeaderVersion = 0;
        volExt->HasRecoveryKey = FALSE;
        volExt->KdfIterations = 0;
        volExt->TransformKdfIterations = 0;
        volExt->TransformHasRecoveryKey = FALSE;
        RtlSecureZeroMemory(volExt->KeySalt, sizeof(volExt->KeySalt));
        RtlSecureZeroMemory(volExt->KeyVerifier, sizeof(volExt->KeyVerifier));
        RtlSecureZeroMemory(&volExt->PasswordSlot, sizeof(volExt->PasswordSlot));
        RtlSecureZeroMemory(&volExt->RecoverySlot, sizeof(volExt->RecoverySlot));
        RtlSecureZeroMemory(volExt->TransformSalt, sizeof(volExt->TransformSalt));
        RtlSecureZeroMemory(volExt->TransformVerifier, sizeof(volExt->TransformVerifier));
        RtlSecureZeroMemory(&volExt->TransformPasswordSlot, sizeof(volExt->TransformPasswordSlot));
        RtlSecureZeroMemory(&volExt->TransformRecoverySlot, sizeof(volExt->TransformRecoverySlot));
        KeReleaseSpinLock(&volExt->StateLock, oldIrql);

        // 3. Wait for all other active IRPs on this device to finish
        IoReleaseRemoveLockAndWait(&volExt->RemoveLock, Irp);

        // 4. Destroy key context at PASSIVE_LEVEL once no active I/O can reference it
        ReleaseCryptoKey(oldTransformKey);
        ReleaseCryptoKey(oldKey);

        // 5. Forward IRP_MN_REMOVE_DEVICE down the stack
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(volExt->LowerDeviceObject, Irp);

        // 6. Detach and delete our filter device object
        IoDetachDevice(volExt->LowerDeviceObject);
        IoDeleteDevice(DeviceObject);
        return status;
    }

    default: {
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(volExt->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
        return status;
    }
    }
}

 NTSTATUS PnpStartCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    PKEVENT event = (PKEVENT)Context;
    KeSetEvent(event, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static BOOLEAN IsSupportedBlockVolumePdo(_In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    if (PhysicalDeviceObject == NULL) {
        return FALSE;
    }

    DEVICE_TYPE devType = PhysicalDeviceObject->DeviceType;
    if (devType != FILE_DEVICE_DISK && devType != FILE_DEVICE_MASS_STORAGE) {
        return FALSE;
    }

    if ((PhysicalDeviceObject->Characteristics & FILE_READ_ONLY_DEVICE) != 0) {
        return FALSE;
    }

    return TRUE;
}

NTSTATUS AddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    if (!IsSupportedBlockVolumePdo(PhysicalDeviceObject)) {
        // Ignore non-block / optical / network / read-only devices
        return STATUS_SUCCESS;
    }

    PDEVICE_OBJECT filterDo = NULL;
    NTSTATUS status = IoCreateDevice(
        DriverObject,
        sizeof(VOLUME_FILTER_EXTENSION),
        NULL,
        FILE_DEVICE_DISK,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &filterDo
    );
    if (!NT_SUCCESS(status)) return status;

    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)filterDo->DeviceExtension;
    RtlZeroMemory(volExt, sizeof(VOLUME_FILTER_EXTENSION));

    volExt->Type = DevTypeVolumeFilter;
    volExt->SelfDeviceObject = filterDo;
    volExt->PhysicalDeviceObject = PhysicalDeviceObject;
    volExt->VolumeId = (ULONG)InterlockedIncrement(&g_NextVolumeId);
    volExt->State = SentryOneStateUnprotected;
    KeInitializeSpinLock(&volExt->StateLock);
    IoInitializeRemoveLock(&volExt->RemoveLock, SENTRYONE_POOL_TAG, 0, 0);

    ULONG nameLen = 0;
    NTSTATUS propStatus = IoGetDeviceProperty(
        PhysicalDeviceObject,
        DevicePropertyPhysicalDeviceObjectName,
        sizeof(volExt->DeviceName) - sizeof(WCHAR),
        volExt->DeviceName,
        &nameLen
    );
    if (!NT_SUCCESS(propStatus)) {
        volExt->DeviceName[0] = L'\0';
    }
    else {
        volExt->DeviceName[SENTRYONE_VOL_NAME_LEN - 1] = L'\0';
    }

    volExt->LowerDeviceObject = IoAttachDeviceToDeviceStack(filterDo, PhysicalDeviceObject);
    if (volExt->LowerDeviceObject == NULL) {
        IoDeleteDevice(filterDo);
        return STATUS_NO_SUCH_DEVICE;
    }

    filterDo->Flags |= volExt->LowerDeviceObject->Flags & (DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE);
    filterDo->Flags &= ~DO_DEVICE_INITIALIZING;

    KIRQL oldIrql;
    KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
    InsertTailList(&g_VolumeList, &volExt->ListEntry);
    volExt->InVolumeList = TRUE;
    KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

    return STATUS_SUCCESS;
}
