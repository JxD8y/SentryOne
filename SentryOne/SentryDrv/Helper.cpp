#include "Helper.h"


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

static VOID ProbeOnDiskHeader(_In_ PVOLUME_FILTER_EXTENSION VolExt)
{
    if (VolExt->HeaderProbed) {
        return;
    }

    PXORFVE_DISK_HEADER hdr = (PXORFVE_DISK_HEADER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, XORFVE_HEADER_SIZE, XORFVE_POOL_TAG);
    if (hdr == NULL) {
        return;
    }

    NTSTATUS status = SyncLowerVolumeIo(
        VolExt->LowerDeviceObject,
        IRP_MJ_READ,
        hdr,
        XORFVE_HEADER_SIZE,
        0
    );

    if (!NT_SUCCESS(status)) {
        KdPrint(("XorFve: ProbeOnDiskHeader failed on %ws (status=0x%08X)\n",
            VolExt->DeviceName, status));
        ExFreePoolWithTag(hdr, XORFVE_POOL_TAG);
        return;
    }

    VolExt->HeaderProbed = TRUE;

    if (hdr->Magic == XORFVE_HEADER_MAGIC && hdr->Version == XORFVE_HEADER_VER) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&VolExt->StateLock, &oldIrql);
        VolExt->ExpectedKeyHash = hdr->ExpectedKeyHash;
        VolExt->HasKey = FALSE;
        VolExt->State = XorFveStateProtectedLocked;
        KeReleaseSpinLock(&VolExt->StateLock, oldIrql);

        KdPrint(("XorFve: Detected protected volume %ws (VolId=%lu) -> LOCKED\n",
            VolExt->DeviceName, VolExt->VolumeId));
    }

    ExFreePoolWithTag(hdr, XORFVE_POOL_TAG);
}

static NTSTATUS SyncLowerVolumeIo(
    _In_ PDEVICE_OBJECT LowerDevice,
    _In_ ULONG MajorFunction, // IRP_MJ_READ or IRP_MJ_WRITE
    _Inout_updates_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG PhysicalOffset
)
{
    KEVENT event;
    IO_STATUS_BLOCK iosb = { 0 };
    LARGE_INTEGER offset;
    offset.QuadPart = (LONGLONG)PhysicalOffset;

    KeInitializeEvent(&event, NotificationEvent, FALSE);

    PIRP irp = IoBuildSynchronousFsdRequest(
        MajorFunction,
        LowerDevice,
        Buffer,
        Length,
        &offset,
        &event,
        &iosb
    );
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = IoCallDriver(LowerDevice, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    return status;
}