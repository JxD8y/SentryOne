#pragma once
#include "Driver.h"
#include "Pnp.h"
#include "Helper.h"
#include "DiskIO.h"
#include "Crypto.h"

 NTSTATUS DispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

 NTSTATUS DispatchPassThrough(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

 NTSTATUS DispatchCreateClose(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

 NTSTATUS VolumeLengthCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
);

 NTSTATUS UnmaskAndConsumeSessionPassphrase(
    _In_opt_ PCONTROL_HANDLE_CONTEXT HandleCtx,
    _In_ PSENTRYONE_KEY_REQUEST Req,
    _Out_writes_bytes_(SENTRYONE_MAX_PASSPHRASE_LEN) PUCHAR OutPassphrase,
    _Out_ PULONG OutPassphraseLen
);

 NTSTATUS UnmaskAndConsumeSessionRecoveryKey(
    _In_opt_ PCONTROL_HANDLE_CONTEXT HandleCtx,
    _In_ ULONGLONG SessionId,
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* MaskedRecoveryKey,
    _Out_writes_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) PUCHAR OutRecoveryKey
);

 NTSTATUS RemoveLockCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
);