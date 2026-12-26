#pragma once
#include "Driver.h"

NTSTATUS CryptoInit(VOID);
VOID     CryptoCleanup(VOID);

NTSTATUS GenerateRandomBytes(
    _Out_writes_bytes_(Len) PUCHAR Buffer,
    _In_ ULONG Len
);

NTSTATUS DeriveVolumeKeyAndVerifier(
    _In_reads_bytes_(PassphraseLen) const UCHAR* Passphrase,
    _In_ ULONG PassphraseLen,
    _In_reads_bytes_(SaltLen) const UCHAR* Salt,
    _In_ ULONG SaltLen,
    _In_ ULONG Iterations,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutXtsKey,
    _Out_writes_bytes_(SENTRYONE_KEY_VERIFIER_SIZE) PUCHAR OutVerifier
);

NTSTATUS WrapVmkWithPassphrase(
    _In_reads_bytes_(PassphraseLen) const UCHAR* Passphrase,
    _In_ ULONG PassphraseLen,
    _In_ ULONG Iterations,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* Vmk,
    _Out_ PSENTRYONE_KEY_SLOT OutSlot
);

NTSTATUS UnwrapVmkWithPassphrase(
    _In_reads_bytes_(PassphraseLen) const UCHAR* Passphrase,
    _In_ ULONG PassphraseLen,
    _In_ const SENTRYONE_KEY_SLOT* Slot,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutVmk
);

NTSTATUS WrapVmkWithRecoveryKey(
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* RecoveryKey,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* Vmk,
    _Out_ PSENTRYONE_KEY_SLOT OutSlot
);

NTSTATUS UnwrapVmkWithRecoveryKey(
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* RecoveryKey,
    _In_ const SENTRYONE_KEY_SLOT* Slot,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutVmk
);

BOOLEAN ConstantTimeEqual(
    _In_reads_bytes_(Len) const UCHAR* A,
    _In_reads_bytes_(Len) const UCHAR* B,
    _In_ ULONG Len
);

NTSTATUS CreateCryptoKeyContext(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* XtsKey,
    _In_ BOOLEAN SparseMode,
    _Outptr_ PSENTRYONE_CRYPTO_KEY* OutCtx
);

VOID ReferenceCryptoKey(_In_ PSENTRYONE_CRYPTO_KEY Ctx);
VOID ReleaseCryptoKey(_In_opt_ PSENTRYONE_CRYPTO_KEY Ctx);

BOOLEAN IsAllZeroSector(
    _In_reads_bytes_(SENTRYONE_SECTOR_SIZE) const UCHAR* Sector
);

NTSTATUS XtsTransformBufferEx(
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_ BOOLEAN Encrypt,
    _In_ BOOLEAN SkipZeroSectors
);

NTSTATUS XtsTransformBuffer(
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_ BOOLEAN Encrypt
);
