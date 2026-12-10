#pragma once
#include "Driver.h"
#include "Pnp.h"
#include "Helper.h"
#include "DiskIO.h"
#include "Crypto.h"

static NTSTATUS DispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

static NTSTATUS DispatchPassThrough(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

static NTSTATUS DispatchCreateClose(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

static NTSTATUS VolumeLengthCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
);

static NTSTATUS UnmaskAndConsumeSessionKey(
    _In_ PXORFVE_KEY_REQUEST Req,
    _Out_writes_bytes_(XORFVE_KEY_SIZE) PUCHAR OutPlainKey
);