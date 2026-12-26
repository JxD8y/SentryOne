#pragma once

// ============================================================================
// shared.h
// Shared definitions between SentryDrv.sys (Kernel) and SentryGui.exe (User)
// ============================================================================

#ifdef _KERNEL_MODE
#include <ntifs.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

// Symbolic link exposed to user-mode applications via CreateFileW
#define SENTRYONE_USER_DEVICE_NAME     L"\\\\.\\SentryOneControl"
#define SENTRYONE_NT_DEVICE_NAME       L"\\Device\\SentryOneControl"
#define SENTRYONE_DOS_DEVICE_NAME      L"\\DosDevices\\SentryOneControl"

// Key and volume table limits
#define SENTRYONE_XTS_KEY_SIZE         64  // Two 32-byte keys for AES-256-XTS
#define SENTRYONE_RECOVERY_KEY_SIZE    32  // 256-bit raw recovery key
#define SENTRYONE_MAX_PASSPHRASE_LEN   256 // Max passphrase string length in bytes (excluding NUL)
#define SENTRYONE_NONCE_SIZE           SENTRYONE_MAX_PASSPHRASE_LEN
#define SENTRYONE_MAX_VOLUMES          32
#define SENTRYONE_VOL_NAME_LEN         64
#define SENTRYONE_MOUNT_POINT_LEN      128

// Custom device type for our control IOCTLs (values >= 0x8000 are vendor-defined)
#define FILE_DEVICE_SENTRYONE          0x8000

// ----------------------------------------------------------------------------
// IOCTL Codes
// All key-bearing IOCTLs use METHOD_BUFFERED and FILE_WRITE_ACCESS so:
//   1. The I/O Manager copies the buffer into kernel non-paged SystemBuffer.
//   2. Only callers with WRITE handle access (Admins/SYSTEM via SDDL) can invoke.
// ----------------------------------------------------------------------------

// Query all attached volumes and their current protection/lock states
#define IOCTL_SENTRYONE_QUERY_VOLUMES \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

// Request a one-time random kernel nonce to mask the passphrase during transport
#define IOCTL_SENTRYONE_GET_SESSION_NONCE \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

// Enable protection on an unprotected volume (supplies masked passphrase)
#define IOCTL_SENTRYONE_PROTECT_VOLUME \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Unlock a protected & locked volume (supplies masked passphrase)
#define IOCTL_SENTRYONE_UNLOCK_VOLUME \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Lock a protected & unlocked volume (scrubs in-memory key, blocks I/O)
#define IOCTL_SENTRYONE_LOCK_VOLUME \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Remove protection from an unlocked volume (scrubs key, returns to passthrough)
#define IOCTL_SENTRYONE_UNPROTECT_VOLUME \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x806, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Begin a chunked, progress-reported in-place Protect or Unprotect session
#define IOCTL_SENTRYONE_BEGIN_TRANSFORM \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x807, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

// Transform one sector-aligned byte range within an active session (skips zero sectors)
#define IOCTL_SENTRYONE_TRANSFORM_RANGE \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x808, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

// Commit (write/clear tail headers & switch state) or abort an active session
#define IOCTL_SENTRYONE_END_TRANSFORM \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x809, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Unlock a protected & locked v4 volume using its 256-bit recovery key
#define IOCTL_SENTRYONE_UNLOCK_WITH_RECOVERY \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x80A, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Reset the passphrase (re-wrap Slot 0) on an already-unlocked v4 volume
#define IOCTL_SENTRYONE_RESET_PASSPHRASE \
    CTL_CODE(FILE_DEVICE_SENTRYONE, 0x80B, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Maximum range length accepted per IOCTL_SENTRYONE_TRANSFORM_RANGE call (16 MB)
#define SENTRYONE_MAX_TRANSFORM_RANGE  (16UL * 1024UL * 1024UL)

// ----------------------------------------------------------------------------
// Volume Protection State Machine
//
//   UNPROTECTED --(Protect)--> PROTECTED_UNLOCKED <--(Unlock/Lock)--> PROTECTED_LOCKED
//       ^                              |
//       +---------(Unprotect)----------+
// ----------------------------------------------------------------------------
typedef enum _SENTRYONE_VOLUME_STATE {
    SentryOneStateUnprotected = 0,       // Plaintext passthrough (no encryption)
    SentryOneStateProtectedUnlocked = 1, // Key loaded in kernel; transparent encryption on R/W
    SentryOneStateProtectedLocked = 2    // Key scrubbed; R/W IRPs rejected with ACCESS_DENIED
} SENTRYONE_VOLUME_STATE;

// Per-volume status entry returned by IOCTL_SENTRYONE_QUERY_VOLUMES
typedef struct _SENTRYONE_VOLUME_INFO {
    ULONG                  VolumeId;                              // Unique driver-assigned ID
    WCHAR                  DeviceName[SENTRYONE_VOL_NAME_LEN];    // e.g., \Device\HarddiskVolume3
    WCHAR                  MountPoint[SENTRYONE_MOUNT_POINT_LEN]; // e.g., C: or C:\Mount\Vol (empty if none)
    SENTRYONE_VOLUME_STATE State;                                 // Current state
    BOOLEAN                HasKeyLoaded;                          // TRUE only when unlocked
    BOOLEAN                HasRecoveryKey;                        // TRUE when a recovery key slot is present (v4)
    BOOLEAN                SupportsPassphraseReset;               // TRUE for v4 volumes (VMK key slots)
} SENTRYONE_VOLUME_INFO, * PSENTRYONE_VOLUME_INFO;

typedef struct _SENTRYONE_QUERY_RESPONSE {
    ULONG                 Count;
    SENTRYONE_VOLUME_INFO Volumes[SENTRYONE_MAX_VOLUMES];
} SENTRYONE_QUERY_RESPONSE, * PSENTRYONE_QUERY_RESPONSE;

// Returned by IOCTL_SENTRYONE_GET_SESSION_NONCE
typedef struct _SENTRYONE_NONCE_RESPONSE {
    ULONGLONG SessionId;                                  // Identifies this one-time nonce in kernel
    UCHAR     Nonce[SENTRYONE_NONCE_SIZE];                // One-time pad bytes to XOR-mask the passphrase in transit
    UCHAR     RecoveryNonce[SENTRYONE_RECOVERY_KEY_SIZE]; // Separate one-time pad bytes for recovery key masking
} SENTRYONE_NONCE_RESPONSE, * PSENTRYONE_NONCE_RESPONSE;

// Sent for PROTECT, UNLOCK, and RESET_PASSPHRASE operations (passphrase is derived in kernel via PBKDF2-HMAC-SHA256)
typedef struct _SENTRYONE_KEY_REQUEST {
    ULONG     VolumeId;                                       // Target volume ID from QueryVolumes
    ULONGLONG SessionId;                                      // Nonce session ID from GET_SESSION_NONCE
    ULONG     PassphraseLength;                               // Length in bytes (1..SENTRYONE_MAX_PASSPHRASE_LEN)
    UCHAR     MaskedPassphrase[SENTRYONE_MAX_PASSPHRASE_LEN]; // Passphrase bytes XOR SessionNonce
} SENTRYONE_KEY_REQUEST, * PSENTRYONE_KEY_REQUEST;

// Sent for IOCTL_SENTRYONE_UNLOCK_WITH_RECOVERY
typedef struct _SENTRYONE_RECOVERY_UNLOCK_REQUEST {
    ULONG     VolumeId;                                        // Target volume ID from QueryVolumes
    ULONGLONG SessionId;                                       // Nonce session ID from GET_SESSION_NONCE
    UCHAR     MaskedRecoveryKey[SENTRYONE_RECOVERY_KEY_SIZE];  // Raw 32-byte key XOR RecoveryNonce
} SENTRYONE_RECOVERY_UNLOCK_REQUEST, * PSENTRYONE_RECOVERY_UNLOCK_REQUEST;

// Sent for LOCK and UNPROTECT operations (no key material needed)
typedef struct _SENTRYONE_VOLUME_OP_REQUEST {
    ULONG VolumeId;
} SENTRYONE_VOLUME_OP_REQUEST, * PSENTRYONE_VOLUME_OP_REQUEST;

// Sent for IOCTL_SENTRYONE_BEGIN_TRANSFORM (passphrase/recovery fields only used when IsProtect is TRUE)
typedef struct _SENTRYONE_TRANSFORM_BEGIN_REQUEST {
    ULONG     VolumeId;
    BOOLEAN   IsProtect;
    BOOLEAN   HasRecoveryKey;
    UCHAR     Reserved[2];
    ULONGLONG SessionId;
    ULONG     PassphraseLength;
    UCHAR     MaskedPassphrase[SENTRYONE_MAX_PASSPHRASE_LEN];
    UCHAR     MaskedRecoveryKey[SENTRYONE_RECOVERY_KEY_SIZE];
} SENTRYONE_TRANSFORM_BEGIN_REQUEST, * PSENTRYONE_TRANSFORM_BEGIN_REQUEST;

// Returned by IOCTL_SENTRYONE_BEGIN_TRANSFORM
typedef struct _SENTRYONE_TRANSFORM_BEGIN_RESPONSE {
    ULONGLONG PhysicalLength;
    ULONGLONG UsableLength;
    ULONG     HeaderSize;
    ULONG     ReservedTail;
    BOOLEAN   SparseMode;
    UCHAR     Reserved[7];
} SENTRYONE_TRANSFORM_BEGIN_RESPONSE, * PSENTRYONE_TRANSFORM_BEGIN_RESPONSE;

// Sent for IOCTL_SENTRYONE_TRANSFORM_RANGE
typedef struct _SENTRYONE_TRANSFORM_RANGE_REQUEST {
    ULONG     VolumeId;
    BOOLEAN   Encrypt;
    UCHAR     Reserved[3];
    ULONGLONG Offset;
    ULONGLONG Length;
} SENTRYONE_TRANSFORM_RANGE_REQUEST, * PSENTRYONE_TRANSFORM_RANGE_REQUEST;

// Returned by IOCTL_SENTRYONE_TRANSFORM_RANGE
typedef struct _SENTRYONE_TRANSFORM_RANGE_RESPONSE {
    ULONGLONG BytesRead;
    ULONGLONG BytesWritten;
} SENTRYONE_TRANSFORM_RANGE_RESPONSE, * PSENTRYONE_TRANSFORM_RANGE_RESPONSE;

// Sent for IOCTL_SENTRYONE_END_TRANSFORM
typedef struct _SENTRYONE_TRANSFORM_END_REQUEST {
    ULONG   VolumeId;
    BOOLEAN Commit;
    UCHAR   Reserved[3];
} SENTRYONE_TRANSFORM_END_REQUEST, * PSENTRYONE_TRANSFORM_END_REQUEST;