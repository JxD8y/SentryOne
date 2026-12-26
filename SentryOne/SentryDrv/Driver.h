#ifndef _DRIVER_H_
#define _DRIVER_H_


#include <ntifs.h>
#include <wdmsec.h>
#include <ntstrsafe.h>
#include <ntddvol.h>
#include <ntdddisk.h>
#include <bcrypt.h>
#include "../shared.h"


extern PDEVICE_OBJECT g_ControlDevice;
extern LIST_ENTRY     g_VolumeList;
extern KSPIN_LOCK     g_VolumeListLock;
extern LONG           g_NextVolumeId;
extern volatile LONG64 g_NextSessionId;

#define SENTRYONE_POOL_TAG              '1rtS'

// Dual 4KB tail headers (primary at tailBase - 4KB, backup at tailBase - 8KB).
// Keeping headers at the END of the volume preserves logical offset 0 == physical offset 0
// so protecting an existing filesystem never corrupts its boot sector, and formatting
// a protected volume (which only sees UsableLength = tailBase - 8KB) never wipes headers.
#define SENTRYONE_HEADER_SIZE           4096
#define SENTRYONE_RESERVED_TAIL         (SENTRYONE_HEADER_SIZE * 2)
#define SENTRYONE_MIN_VOLUME_SIZE       (64ULL * 1024ULL)
#define SENTRYONE_TRANSFORM_CHUNK_SIZE  (512UL * 1024UL)
#define SENTRYONE_SECTOR_SIZE           512
#define SENTRYONE_HEADER_MAGIC          0x31305952544E4553ULL // "SENTRY01" (little-endian)
#define SENTRYONE_HEADER_VER_V3         3
#define SENTRYONE_HEADER_VER            4
#define SENTRYONE_HDR_FLAG_ENCRYPTED    0x00000001UL
#define SENTRYONE_HDR_FLAG_SPARSE       0x00000002UL
#define SENTRYONE_HDR_FLAG_HAS_RECOVERY 0x00000004UL
#define SENTRYONE_SLOT_FLAG_USED        0x00000001UL
#define SENTRYONE_SLOT_ID_PASSPHRASE    0
#define SENTRYONE_SLOT_ID_RECOVERY      1
#define SENTRYONE_SALT_SIZE             32
#define SENTRYONE_KEY_VERIFIER_SIZE     32
#define SENTRYONE_SLOT_IV_SIZE          16
#define SENTRYONE_SLOT_TAG_SIZE         32
#define SENTRYONE_PBKDF2_ITERATIONS     100000
#define SENTRYONE_MAX_PBKDF2_ITERATIONS 10000000

#pragma pack(push, 1)
// Authenticated wrapped Volume Master Key (VMK) slot (Encrypt-then-MAC via HMAC-SHA256)
typedef struct _SENTRYONE_KEY_SLOT {
    ULONG Flags;                                  // SENTRYONE_SLOT_FLAG_USED
    ULONG KdfIterations;                          // PBKDF2 iterations (0 for raw 256-bit recovery key)
    UCHAR Salt[SENTRYONE_SALT_SIZE];              // Per-slot random salt
    UCHAR Iv[SENTRYONE_SLOT_IV_SIZE];             // Per-slot random IV
    UCHAR WrappedVmk[SENTRYONE_XTS_KEY_SIZE];     // 64-byte VMK encrypted with slot keystream
    UCHAR Tag[SENTRYONE_SLOT_TAG_SIZE];           // HMAC-SHA256 tag over slot metadata & ciphertext
} SENTRYONE_KEY_SLOT, * PSENTRYONE_KEY_SLOT;

typedef struct _SENTRYONE_DISK_HEADER {
    ULONGLONG          Magic;                                    // SENTRYONE_HEADER_MAGIC
    ULONG              Version;                                  // SENTRYONE_HEADER_VER_V3 (3) or SENTRYONE_HEADER_VER (4)
    ULONG              KdfIterations;                            // PBKDF2-HMAC-SHA256 iteration count (slot 0 / v3)
    ULONG              HeaderFlags;                              // SENTRYONE_HDR_FLAG_*
    ULONG              Reserved0;                                // Must be 0
    ULONGLONG          UsableLength;                             // Bytes [0, UsableLength) encrypted
    UCHAR              Salt[SENTRYONE_SALT_SIZE];                // v3 legacy salt (zeroed in v4)
    UCHAR              KeyVerifier[SENTRYONE_KEY_VERIFIER_SIZE]; // v3 legacy verifier (zeroed in v4)
    ULONGLONG          HeaderChecksum;                           // FNV-1a 64-bit over preceding bytes [0..95]
    // --- v4 key-slot extension fields (zeroed in v3) ---
    SENTRYONE_KEY_SLOT PasswordSlot;                             // Slot 0: passphrase-wrapped VMK
    SENTRYONE_KEY_SLOT RecoverySlot;                             // Slot 1: recovery-key-wrapped VMK (optional)
    ULONGLONG          SlotsChecksum;                            // FNV-1a 64-bit over [PasswordSlot..SlotsChecksum)
    UCHAR              Reserved[SENTRYONE_HEADER_SIZE - 32 - SENTRYONE_SALT_SIZE - SENTRYONE_KEY_VERIFIER_SIZE - 8 - (sizeof(SENTRYONE_KEY_SLOT) * 2) - 8];
} SENTRYONE_DISK_HEADER, * PSENTRYONE_DISK_HEADER;
#pragma pack(pop)

C_ASSERT(sizeof(SENTRYONE_DISK_HEADER) == SENTRYONE_HEADER_SIZE);

typedef struct _VOLUME_FILTER_EXTENSION VOLUME_FILTER_EXTENSION, * PVOLUME_FILTER_EXTENSION;

// Ref-counted AES-256-XTS key context safe for concurrent DISPATCH_LEVEL I/O
typedef struct _SENTRYONE_CRYPTO_KEY {
    volatile LONG            RefCount;
    BCRYPT_KEY_HANDLE        KeyHandle;
    PUCHAR                   KeyObject;
    ULONG                    KeyObjectSize;
    PIO_WORKITEM             DestroyWorkItem;
    PVOLUME_FILTER_EXTENSION VolExt;
    BOOLEAN                  HoldsRemoveLock;
    BOOLEAN                  SparseMode;
    UCHAR                    RawXtsKey[SENTRYONE_XTS_KEY_SIZE]; // Retained while unlocked for passphrase reset; scrubbed on destroy
} SENTRYONE_CRYPTO_KEY, * PSENTRYONE_CRYPTO_KEY;

// Per-handle session nonce context attached to FileObject->FsContext on the Control DO
typedef struct _CONTROL_HANDLE_CONTEXT {
    KSPIN_LOCK Lock;
    ULONGLONG  SessionId;
    UCHAR      Nonce[SENTRYONE_NONCE_SIZE];
    UCHAR      RecoveryNonce[SENTRYONE_RECOVERY_KEY_SIZE];
    BOOLEAN    NonceValid;
} CONTROL_HANDLE_CONTEXT, * PCONTROL_HANDLE_CONTEXT;

// Distinguish our Control Device Object (CDO) from attached Volume Filter DOs
typedef enum _DEVOBJ_TYPE {
    DevTypeControl = 1,
    DevTypeVolumeFilter = 2
} DEVOBJ_TYPE;

// Device Extension for the single Control Device (\Device\SentryOneControl)
typedef struct _CONTROL_DEVICE_EXTENSION {
    DEVOBJ_TYPE Type;
} CONTROL_DEVICE_EXTENSION, * PCONTROL_DEVICE_EXTENSION;

// Device Extension for each attached Volume Filter Device Object
struct _VOLUME_FILTER_EXTENSION {
    DEVOBJ_TYPE            Type;
    LIST_ENTRY             ListEntry;         // Linked into global g_VolumeList
    BOOLEAN                InVolumeList;      // Tracks list membership for safe removal
    IO_REMOVE_LOCK         RemoveLock;        // Synchronizes PnP removal with active IRPs
    ULONG                  VolumeId;          // Unique ID for user-mode commands
    PDEVICE_OBJECT         SelfDeviceObject;  // Our filter DO
    PDEVICE_OBJECT         LowerDeviceObject; // Next driver down (usually volmgr)
    PDEVICE_OBJECT         PhysicalDeviceObject;
    WCHAR                  DeviceName[SENTRYONE_VOL_NAME_LEN];
    WCHAR                  MountPoint[SENTRYONE_MOUNT_POINT_LEN];
    BOOLEAN                VolumeStarted;

    // Synchronization lock protecting State, CryptoKey, and header metadata.
    // Must be a KSPIN_LOCK because IRP_MJ_READ completion routines run at DISPATCH_LEVEL.
    KSPIN_LOCK             StateLock;
    SENTRYONE_VOLUME_STATE State;
    BOOLEAN                TransitionInProgress; // Serializes passive-level state/header transitions

    BOOLEAN                HasKey;
    BOOLEAN                SparseMode;
    PSENTRYONE_CRYPTO_KEY  CryptoKey;
    ULONG                  HeaderVersion;
    ULONG                  KdfIterations;
    UCHAR                  KeySalt[SENTRYONE_SALT_SIZE];
    UCHAR                  KeyVerifier[SENTRYONE_KEY_VERIFIER_SIZE];
    BOOLEAN                HasRecoveryKey;
    SENTRYONE_KEY_SLOT     PasswordSlot;
    SENTRYONE_KEY_SLOT     RecoverySlot;
    ULONGLONG              PhysicalLength;
    ULONGLONG              UsableLength;
    BOOLEAN                HeaderProbed;

    // Active chunked Protect/Unprotect session (protected by StateLock)
    BOOLEAN                TransformActive;
    BOOLEAN                TransformIsProtect;
    BOOLEAN                TransformSparseMode;
    BOOLEAN                TransformHasRecoveryKey;
    PFILE_OBJECT           TransformOwner;
    PSENTRYONE_CRYPTO_KEY  TransformKey;
    ULONGLONG              TransformPhysicalLength;
    ULONGLONG              TransformUsableLength;
    ULONG                  TransformKdfIterations;
    UCHAR                  TransformSalt[SENTRYONE_SALT_SIZE];
    UCHAR                  TransformVerifier[SENTRYONE_KEY_VERIFIER_SIZE];
    SENTRYONE_KEY_SLOT     TransformPasswordSlot;
    SENTRYONE_KEY_SLOT     TransformRecoverySlot;
};

// Context passed to our IRP_MJ_READ completion routine
typedef struct _READ_IO_CONTEXT {
    PSENTRYONE_CRYPTO_KEY CryptoKey;
} READ_IO_CONTEXT, * PREAD_IO_CONTEXT;

// Context passed to our IRP_MJ_WRITE completion routine
typedef struct _WRITE_SHADOW_CONTEXT {
    PMDL  OriginalMdl;
    PMDL  ShadowMdl;
    PVOID ShadowBuffer;
} WRITE_SHADOW_CONTEXT, * PWRITE_SHADOW_CONTEXT;


#endif