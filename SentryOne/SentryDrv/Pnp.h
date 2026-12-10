#pragma once 

#include <ntddk.h>
#include "Driver.h"
#include "Helper.h"

static NTSTATUS DispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

static NTSTATUS PnpStartCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
);
static NTSTATUS SyncLowerVolumeIo(
    _In_ PDEVICE_OBJECT LowerDevice,
    _In_ ULONG MajorFunction, // IRP_MJ_READ or IRP_MJ_WRITE
    _Inout_updates_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG PhysicalOffset
);

static NTSTATUS AddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject);