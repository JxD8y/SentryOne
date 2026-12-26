#pragma once
#include "Driver.h"

 PVOLUME_FILTER_EXTENSION FindVolumeById(_In_ ULONG VolumeId, _In_ PVOID LockTag);

 VOID ProbeOnDiskHeader(_In_ PVOLUME_FILTER_EXTENSION VolExt);

 NTSTATUS QueryVolumeMountPoint(
    _In_ PVOLUME_FILTER_EXTENSION VolExt,
    _Out_writes_(OutCch) PWCHAR OutBuf,
    _In_ ULONG OutCch
);

 NTSTATUS SyncLowerVolumeIo(
    _In_ PDEVICE_OBJECT LowerDevice,
    _In_ ULONG MajorFunction, // IRP_MJ_READ or IRP_MJ_WRITE
    _Inout_updates_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG PhysicalOffset
);

 NTSTATUS SyncQueryLowerVolumeLength(
    _In_ PDEVICE_OBJECT LowerDevice,
    _Out_ PULONGLONG OutPhysicalLength
);

 ULONGLONG ComputeHeaderChecksum(_In_ const SENTRYONE_DISK_HEADER* Hdr);

 ULONGLONG ComputeSlotsChecksum(_In_ const SENTRYONE_DISK_HEADER* Hdr);

 VOID ComputeTailLayout(
    _In_ ULONGLONG PhysicalLength,
    _Out_ PULONGLONG OutUsableLength,
    _Out_ PULONGLONG OutBackupOffset,
    _Out_ PULONGLONG OutPrimaryOffset
);