#include <ntifs.h>
#include <wdmsec.h>
#include <ntstrsafe.h>
#include <ntddvol.h>
#include <ntdddisk.h>

#include "Driver.h"
#include "Ioctl.h"
#include "Crypto.h"
#include "DiskIO.h"
#include "Helper.h"
#include "Pnp.h"
#include "../shared.h"



// Global driver state
static PDEVICE_OBJECT g_ControlDevice = NULL;
static LIST_ENTRY     g_VolumeList;
static KSPIN_LOCK     g_VolumeListLock;
static LONG           g_NextVolumeId = 1;

// Per-boot random cookie used to obfuscate keys at rest in kernel RAM
static UCHAR          g_BootKeyCookie[XORFVE_KEY_SIZE];

// Single-slot ephemeral session nonce for key transport
static KSPIN_LOCK     g_NonceLock;
static ULONGLONG      g_ActiveSessionId = 0;
static UCHAR          g_ActiveNonce[XORFVE_KEY_SIZE];
static BOOLEAN        g_NonceValid = FALSE;



static VOID DriverUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    RtlSecureZeroMemory(g_BootKeyCookie, sizeof(g_BootKeyCookie));
    RtlSecureZeroMemory(g_ActiveNonce, sizeof(g_ActiveNonce));

    UNICODE_STRING dosName = RTL_CONSTANT_STRING(XORFVE_DOS_DEVICE_NAME);
    IoDeleteSymbolicLink(&dosName);
    if (g_ControlDevice) {
        IoDeleteDevice(g_ControlDevice);
    }
}

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    InitializeListHead(&g_VolumeList);
    KeInitializeSpinLock(&g_VolumeListLock);
    KeInitializeSpinLock(&g_NonceLock);

    GenerateRandomBytes(g_BootKeyCookie, XORFVE_KEY_SIZE);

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

    UNICODE_STRING ntName = RTL_CONSTANT_STRING(XORFVE_NT_DEVICE_NAME);
    UNICODE_STRING dosName = RTL_CONSTANT_STRING(XORFVE_DOS_DEVICE_NAME);

    NTSTATUS status = IoCreateDeviceSecure(
        DriverObject,
        sizeof(CONTROL_DEVICE_EXTENSION),
        &ntName,
        FILE_DEVICE_XORFVE,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &SDDL_DEVOBJ_SYS_ALL_ADM_ALL,
        NULL,
        &g_ControlDevice
    );
    if (!NT_SUCCESS(status)) return status;

    PCONTROL_DEVICE_EXTENSION ctrlExt = (PCONTROL_DEVICE_EXTENSION)g_ControlDevice->DeviceExtension;
    ctrlExt->Type = DevTypeControl;

    status = IoCreateSymbolicLink(&dosName, &ntName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(g_ControlDevice);
        return status;
    }

    g_ControlDevice->Flags |= DO_BUFFERED_IO;
    g_ControlDevice->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}