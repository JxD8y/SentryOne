#pragma once
#include <ntddk.h>
#include "Driver.h"

static PVOLUME_FILTER_EXTENSION FindVolumeById(_In_ ULONG VolumeId)
{
    KIRQL oldIrql;
    PVOLUME_FILTER_EXTENSION found = NULL;

    KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
    for (PLIST_ENTRY entry = g_VolumeList.Flink; entry != &g_VolumeList; entry = entry->Flink) {
        PVOLUME_FILTER_EXTENSION ext = CONTAINING_RECORD(entry, VOLUME_FILTER_EXTENSION, ListEntry);
        if (ext->VolumeId == VolumeId) {
            found = ext;
            break;
        }
    }
    KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

    return found;
}