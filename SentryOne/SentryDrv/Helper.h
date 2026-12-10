#pragma once
#include "Driver.h"

 PVOLUME_FILTER_EXTENSION FindVolumeById(_In_ ULONG VolumeId);

 VOID ProbeOnDiskHeader(_In_ PVOLUME_FILTER_EXTENSION VolExt);

 NTSTATUS SyncLowerVolumeIo(
    _In_ PDEVICE_OBJECT LowerDevice,
    _In_ ULONG MajorFunction, // IRP_MJ_READ or IRP_MJ_WRITE
    _Inout_updates_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG PhysicalOffset
);