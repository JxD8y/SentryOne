#pragma once
#include "Driver.h"

static PVOLUME_FILTER_EXTENSION FindVolumeById(_In_ ULONG VolumeId);

static VOID ProbeOnDiskHeader(_In_ PVOLUME_FILTER_EXTENSION VolExt);
