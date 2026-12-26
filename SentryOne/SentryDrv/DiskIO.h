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
    _In_ ULONG KdfIterations,
    _In_reads_bytes_opt_(SENTRYONE_SALT_SIZE) const UCHAR* Salt,
    _In_reads_bytes_opt_(SENTRYONE_KEY_VERIFIER_SIZE) const UCHAR* KeyVerifier
);

PSENTRYONE_CRYPTO_KEY AcquireVolumeCryptoKey(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_ SENTRYONE_VOLUME_STATE* OutState,
    _Out_ BOOLEAN* OutTransitioning
);
