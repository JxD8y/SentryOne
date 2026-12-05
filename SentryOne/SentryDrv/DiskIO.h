#pragma once
#pragma once

#include <ntddk.h>
#include "Driver.h"

static NTSTATUS ReadCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
);

static NTSTATUS DispatchRead(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

static NTSTATUS WriteCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
);

static NTSTATUS DispatchWrite(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

static NTSTATUS WriteOnDiskHeader(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ BOOLEAN WriteValidHeader,
    _In_ ULONG ExpectedKeyHash
);