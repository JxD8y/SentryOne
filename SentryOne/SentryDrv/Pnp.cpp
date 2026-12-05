#include "Pnp.h"


static NTSTATUS DispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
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
            ProbeOnDiskHeader(volExt);
        }

        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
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

        // 2. Scrub any key material in this volume's extension
        KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
        RtlSecureZeroMemory(volExt->ObfuscatedKey, sizeof(volExt->ObfuscatedKey));
        volExt->HasKey = FALSE;
        KeReleaseSpinLock(&volExt->StateLock, oldIrql);

        // 3. Wait for all other active IRPs on this device to finish
        IoReleaseRemoveLockAndWait(&volExt->RemoveLock, Irp);

        // 4. Forward IRP_MN_REMOVE_DEVICE down the stack
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(volExt->LowerDeviceObject, Irp);

        // 5. Detach and delete our filter device object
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

static NTSTATUS PnpStartCompletionRoutine(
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

static NTSTATUS SyncLowerVolumeIo(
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
    return status;
}

static NTSTATUS AddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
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
    volExt->State = XorFveStateUnprotected;
    KeInitializeSpinLock(&volExt->StateLock);
    IoInitializeRemoveLock(&volExt->RemoveLock, XORFVE_POOL_TAG, 0, 0);

    ULONG nameLen = 0;
    IoGetDeviceProperty(PhysicalDeviceObject, DevicePropertyPhysicalDeviceObjectName,
        sizeof(volExt->DeviceName), volExt->DeviceName, &nameLen);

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
