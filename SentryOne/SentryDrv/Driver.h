#pragma once

#include <ntddk.h>
#include <ntifs.h>
#include <wdmsec.h>
#include <ntstrsafe.h>
#include <ntddvol.h>
#include <ntdddisk.h>
#include "../shared.h"


extern PDEVICE_OBJECT g_ControlDevice = NULL;
extern LIST_ENTRY     g_VolumeList;
extern KSPIN_LOCK     g_VolumeListLock;
extern LONG           g_NextVolumeId = 1;

extern UCHAR          g_BootKeyCookie[XORFVE_KEY_SIZE];

extern KSPIN_LOCK     g_NonceLock;
extern ULONGLONG      g_ActiveSessionId = 0;
extern UCHAR          g_ActiveNonce[XORFVE_KEY_SIZE];
extern BOOLEAN        g_NonceValid = FALSE;

#define XORFVE_POOL_TAG      'evFX'
#define XORFVE_KEY_SIZE             32
#define XORFVE_MAX_VOLUMES          32
#define XORFVE_VOL_NAME_LEN         64

// Custom device type for our control IOCTLs (values >= 0x8000 are vendor-defined)
#define FILE_DEVICE_XORFVE          0x8000

// 4KB header size (sector-aligned for both 512B and 4KB-native disks)
#define XORFVE_HEADER_SIZE   4096
#define XORFVE_HEADER_MAGIC  0x3130455646524F58ULL // "XORFVE01" (little-endian)
#define XORFVE_HEADER_VER    1

typedef enum _XORFVE_VOLUME_STATE {
    XorFveStateUnprotected = 0, // Plaintext passthrough (no encryption)
    XorFveStateProtectedUnlocked = 1, // Key loaded in kernel; transparent XOR on R/W
    XorFveStateProtectedLocked = 2  // Key scrubbed; R/W IRPs rejected with ACCESS_DENIED
} XORFVE_VOLUME_STATE;

#pragma pack(push, 1)
typedef struct _XORFVE_DISK_HEADER {
    ULONGLONG Magic;           // XORFVE_HEADER_MAGIC
    ULONG     Version;         // XORFVE_HEADER_VER
    ULONG     ExpectedKeyHash; // FNV-1a hash of the plaintext key
    UCHAR     Reserved[XORFVE_HEADER_SIZE - 16];
} XORFVE_DISK_HEADER, * PXORFVE_DISK_HEADER;
#pragma pack(pop)

// Distinguish our Control Device Object (CDO) from attached Volume Filter DOs
typedef enum _DEVOBJ_TYPE {
    DevTypeControl = 1,
    DevTypeVolumeFilter = 2
} DEVOBJ_TYPE;

// Device Extension for the single Control Device (\Device\XorFveControl)
typedef struct _CONTROL_DEVICE_EXTENSION {
    DEVOBJ_TYPE Type;
} CONTROL_DEVICE_EXTENSION, * PCONTROL_DEVICE_EXTENSION;

// Device Extension for each attached Volume Filter Device Object
typedef struct _VOLUME_FILTER_EXTENSION {
    DEVOBJ_TYPE         Type;
    LIST_ENTRY          ListEntry;         // Linked into global g_VolumeList
    BOOLEAN             InVolumeList;      // Tracks list membership for safe removal
    IO_REMOVE_LOCK      RemoveLock;        // Synchronizes PnP removal with active IRPs
    ULONG               VolumeId;          // Unique ID for user-mode commands
    PDEVICE_OBJECT      SelfDeviceObject;  // Our filter DO
    PDEVICE_OBJECT      LowerDeviceObject; // Next driver down (usually volmgr)
    PDEVICE_OBJECT      PhysicalDeviceObject;
    WCHAR               DeviceName[XORFVE_VOL_NAME_LEN];

    // Synchronization lock protecting State and ObfuscatedKey.
    // Must be a KSPIN_LOCK because IRP_MJ_READ completion routines run at DISPATCH_LEVEL.
    KSPIN_LOCK          StateLock;
    XORFVE_VOLUME_STATE State;

    BOOLEAN             HasKey;
    UCHAR               ObfuscatedKey[XORFVE_KEY_SIZE];
    ULONG               ExpectedKeyHash;   // Verifies unlock key matches protect key
    BOOLEAN HeaderProbed;
} VOLUME_FILTER_EXTENSION, * PVOLUME_FILTER_EXTENSION;

// Context passed to our IRP_MJ_WRITE completion routine
typedef struct _WRITE_SHADOW_CONTEXT {
    PMDL  OriginalMdl;
    PMDL  ShadowMdl;
    PVOID ShadowBuffer;
} WRITE_SHADOW_CONTEXT, * PWRITE_SHADOW_CONTEXT;
