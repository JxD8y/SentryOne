#pragma once 

#include "Driver.h"
#include "Helper.h"

 NTSTATUS DispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

 NTSTATUS PnpStartCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
);

 NTSTATUS AddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject);