#pragma once

// ============================================================================
// shared.h
// Shared definitions between SentryDrv.sys (Kernel) and SentryGui.exe (User)
// XorFveShared.h
// Shared definitions between XorFveDriver.sys (Kernel) and XorFveCtl.exe (User)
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
#define SENTRYONE_MAX_PASSPHRASE_LEN   256 // Max passphrase string length in bytes (excluding NUL)
#define SENTRYONE_NONCE_SIZE           SENTRYONE_MAX_PASSPHRASE_LEN
#define SENTRYONE_MAX_VOLUMES          32
#define SENTRYONE_VOL_NAME_LEN         64
#define SENTRYONE_MOUNT_POINT_LEN      128

// Custom device type for our control IOCTLs (values >= 0x8000 are vendor-defined)
#define FILE_DEVICE_SENTRYONE          0x8000
#define XORFVE_USER_DEVICE_NAME     L"\\\\.\\XorFveControl"
#define XORFVE_NT_DEVICE_NAME       L"\\Device\\XorFveControl"
#define XORFVE_DOS_DEVICE_NAME      L"\\DosDevices\\XorFveControl"

// Fixed 32-byte (256-bit) XOR key size — matches AES-256 key length so
// migrating to CNG (BCryptEncrypt) later requires minimal struct changes.
#define XORFVE_KEY_SIZE             32
#define XORFVE_MAX_VOLUMES          32
#define XORFVE_VOL_NAME_LEN         64

// Custom device type for our control IOCTLs (values >= 0x8000 are vendor-defined)
#define FILE_DEVICE_XORFVE          0x8000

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
#define IOCTL_XORFVE_QUERY_VOLUMES \
    CTL_CODE(FILE_DEVICE_XORFVE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

// Request a one-time 32-byte kernel nonce to mask the key during transport
#define IOCTL_XORFVE_GET_SESSION_NONCE \
    CTL_CODE(FILE_DEVICE_XORFVE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

// Enable protection on an unprotected volume (supplies masked key)
#define IOCTL_XORFVE_PROTECT_VOLUME \
    CTL_CODE(FILE_DEVICE_XORFVE, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Unlock a protected & locked volume (supplies masked key)
#define IOCTL_XORFVE_UNLOCK_VOLUME \
    CTL_CODE(FILE_DEVICE_XORFVE, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Lock a protected & unlocked volume (scrubs in-memory key, blocks I/O)
#define IOCTL_XORFVE_LOCK_VOLUME \
    CTL_CODE(FILE_DEVICE_XORFVE, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Remove protection from an unlocked volume (scrubs key, returns to passthrough)
#define IOCTL_XORFVE_UNPROTECT_VOLUME \
    CTL_CODE(FILE_DEVICE_XORFVE, 0x806, METHOD_BUFFERED, FILE_WRITE_ACCESS)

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
} SENTRYONE_VOLUME_INFO, * PSENTRYONE_VOLUME_INFO;

typedef struct _SENTRYONE_QUERY_RESPONSE {
    ULONG                 Count;
    SENTRYONE_VOLUME_INFO Volumes[SENTRYONE_MAX_VOLUMES];
} SENTRYONE_QUERY_RESPONSE, * PSENTRYONE_QUERY_RESPONSE;

// Returned by IOCTL_SENTRYONE_GET_SESSION_NONCE
typedef struct _SENTRYONE_NONCE_RESPONSE {
    ULONGLONG SessionId;                   // Identifies this one-time nonce in kernel
    UCHAR     Nonce[SENTRYONE_NONCE_SIZE]; // One-time pad bytes to XOR-mask the passphrase in transit
} SENTRYONE_NONCE_RESPONSE, * PSENTRYONE_NONCE_RESPONSE;

// Sent for PROTECT and UNLOCK operations (passphrase is derived in kernel via PBKDF2-HMAC-SHA256)
typedef struct _SENTRYONE_KEY_REQUEST {
    ULONG     VolumeId;                                       // Target volume ID from QueryVolumes
    ULONGLONG SessionId;                                      // Nonce session ID from GET_SESSION_NONCE
    ULONG     PassphraseLength;                               // Length in bytes (1..SENTRYONE_MAX_PASSPHRASE_LEN)
    UCHAR     MaskedPassphrase[SENTRYONE_MAX_PASSPHRASE_LEN]; // Passphrase bytes XOR SessionNonce
} SENTRYONE_KEY_REQUEST, * PSENTRYONE_KEY_REQUEST;

// Sent for LOCK and UNPROTECT operations (no key material needed)
typedef struct _SENTRYONE_VOLUME_OP_REQUEST {
    ULONG VolumeId;
} SENTRYONE_VOLUME_OP_REQUEST, * PSENTRYONE_VOLUME_OP_REQUEST;
typedef enum _XORFVE_VOLUME_STATE {
    XorFveStateUnprotected = 0, // Plaintext passthrough (no encryption)
    XorFveStateProtectedUnlocked = 1, // Key loaded in kernel; transparent XOR on R/W
    XorFveStateProtectedLocked = 2  // Key scrubbed; R/W IRPs rejected with ACCESS_DENIED
} XORFVE_VOLUME_STATE;

// Per-volume status entry returned by IOCTL_XORFVE_QUERY_VOLUMES
typedef struct _XORFVE_VOLUME_INFO {
    ULONG               VolumeId;                      // Unique driver-assigned ID
    WCHAR               DeviceName[XORFVE_VOL_NAME_LEN]; // e.g., \Device\HarddiskVolume3
    XORFVE_VOLUME_STATE State;                         // Current state
    BOOLEAN             HasKeyLoaded;                  // TRUE only when unlocked
} XORFVE_VOLUME_INFO, * PXORFVE_VOLUME_INFO;

typedef struct _XORFVE_QUERY_RESPONSE {
    ULONG               Count;
    XORFVE_VOLUME_INFO  Volumes[XORFVE_MAX_VOLUMES];
} XORFVE_QUERY_RESPONSE, * PXORFVE_QUERY_RESPONSE;

// Returned by IOCTL_XORFVE_GET_SESSION_NONCE
typedef struct _XORFVE_NONCE_RESPONSE {
    ULONGLONG SessionId;                // Identifies this one-time nonce in kernel
    UCHAR     Nonce[XORFVE_KEY_SIZE];   // Random bytes to XOR-mask the key in transit
} XORFVE_NONCE_RESPONSE, * PXORFVE_NONCE_RESPONSE;

// Sent for PROTECT and UNLOCK operations
typedef struct _XORFVE_KEY_REQUEST {
    ULONG     VolumeId;                 // Target volume ID from QueryVolumes
    ULONGLONG SessionId;                // Nonce session ID from GET_SESSION_NONCE
    UCHAR     MaskedKey[XORFVE_KEY_SIZE]; // PlaintextKey XOR SessionNonce
    ULONG     KeyCheckHash;             // Simple FNV-1a check of plaintext key (educational)
} XORFVE_KEY_REQUEST, * PXORFVE_KEY_REQUEST;

// Sent for LOCK and UNPROTECT operations (no key material needed)
typedef struct _XORFVE_VOLUME_OP_REQUEST {
    ULONG VolumeId;
} XORFVE_VOLUME_OP_REQUEST, * PXORFVE_VOLUME_OP_REQUEST;
