#pragma once
#include "Driver.h"
#include "Crypto.h"
#include "Pnp.h"

 NTSTATUS ReadCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
);

 NTSTATUS DispatchRead(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

 NTSTATUS WriteCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context
);

 NTSTATUS DispatchWrite(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp);

 NTSTATUS WriteOnDiskHeader(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ BOOLEAN WriteValidHeader,
    _In_ ULONG ExpectedKeyHash
);

 BOOLEAN TryGetVolumePlainKey(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_writes_bytes_(XORFVE_KEY_SIZE) PUCHAR OutPlainKey,
    _Out_ XORFVE_VOLUME_STATE* OutState
);