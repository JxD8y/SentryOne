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
    _In_ ULONGLONG PhysicalLength,
    _In_ ULONGLONG UsableLength,
    _In_ ULONG HeaderFlags,
    _In_ ULONG KdfIterations,
    _In_reads_bytes_opt_(SENTRYONE_SALT_SIZE) const UCHAR* Salt,
    _In_reads_bytes_opt_(SENTRYONE_KEY_VERIFIER_SIZE) const UCHAR* KeyVerifier
);

NTSTATUS WriteOnDiskHeaderV4(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ ULONGLONG PhysicalLength,
    _In_ ULONGLONG UsableLength,
    _In_ ULONG HeaderFlags,
    _In_ const SENTRYONE_KEY_SLOT* PasswordSlot,
    _In_opt_ const SENTRYONE_KEY_SLOT* RecoverySlot
);

NTSTATUS TransformRangeInPlace(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _In_ ULONGLONG StartOffset,
    _In_ ULONGLONG RangeLength,
    _In_ BOOLEAN Encrypt,
    _In_ BOOLEAN SkipZeroSectors,
    _Out_ PULONGLONG OutBytesRead,
    _Out_ PULONGLONG OutBytesWritten
);

NTSTATUS TransformVolumeInPlace(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _In_ ULONGLONG UsableLength,
    _In_ BOOLEAN Encrypt,
    _In_ BOOLEAN SkipZeroSectors,
    _Out_ PULONGLONG OutBytesTransformed
);

PSENTRYONE_CRYPTO_KEY AcquireVolumeCryptoKey(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_ SENTRYONE_VOLUME_STATE* OutState,
    _Out_ BOOLEAN* OutTransitioning,
    _Out_ PULONGLONG OutUsableLength
);
