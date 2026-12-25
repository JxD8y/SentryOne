#include "Driver.h"
#include "Ioctl.h"
#include "Crypto.h"
#include "DiskIO.h"
#include "Helper.h"
#include "Pnp.h"


PDEVICE_OBJECT g_ControlDevice = NULL;
LIST_ENTRY     g_VolumeList;
KSPIN_LOCK     g_VolumeListLock;
LONG           g_NextVolumeId = 0;

KSPIN_LOCK     g_NonceLock;
ULONGLONG      g_ActiveSessionId = 0;
UCHAR          g_ActiveNonce[SENTRYONE_NONCE_SIZE];
BOOLEAN        g_NonceValid = FALSE;



 VOID DriverUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    RtlSecureZeroMemory(g_ActiveNonce, sizeof(g_ActiveNonce));

    UNICODE_STRING dosName = RTL_CONSTANT_STRING(SENTRYONE_DOS_DEVICE_NAME);
    IoDeleteSymbolicLink(&dosName);
    if (g_ControlDevice) {
        IoDeleteDevice(g_ControlDevice);
    }

    CryptoCleanup();
}

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    InitializeListHead(&g_VolumeList);
    KeInitializeSpinLock(&g_VolumeListLock);
    KeInitializeSpinLock(&g_NonceLock);

    NTSTATUS status = CryptoInit();
    if (!NT_SUCCESS(status)) return status;

    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        DriverObject->MajorFunction[i] = DispatchPassThrough;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_READ] = DispatchRead;
    DriverObject->MajorFunction[IRP_MJ_WRITE] = DispatchWrite;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = DispatchPnp;
    DriverObject->DriverExtension->AddDevice = AddDevice;
    DriverObject->DriverUnload = DriverUnload;

    UNICODE_STRING ntName = RTL_CONSTANT_STRING(SENTRYONE_NT_DEVICE_NAME);
    UNICODE_STRING dosName = RTL_CONSTANT_STRING(SENTRYONE_DOS_DEVICE_NAME);

    status = IoCreateDeviceSecure(
        DriverObject,
        sizeof(CONTROL_DEVICE_EXTENSION),
        &ntName,
        FILE_DEVICE_SENTRYONE,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &SDDL_DEVOBJ_SYS_ALL_ADM_ALL,
        NULL,
        &g_ControlDevice
    );
    if (!NT_SUCCESS(status)) {
        CryptoCleanup();
        return status;
    }

    PCONTROL_DEVICE_EXTENSION ctrlExt = (PCONTROL_DEVICE_EXTENSION)g_ControlDevice->DeviceExtension;
    ctrlExt->Type = DevTypeControl;

    status = IoCreateSymbolicLink(&dosName, &ntName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(g_ControlDevice);
        g_ControlDevice = NULL;
        CryptoCleanup();
        return status;
    }

    g_ControlDevice->Flags |= DO_BUFFERED_IO;
    g_ControlDevice->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}