#include "Crypto.h"

static BCRYPT_ALG_HANDLE g_XtsAlgHandle = NULL;
static BCRYPT_ALG_HANDLE g_HmacSha256AlgHandle = NULL;
static ULONG             g_XtsKeyObjectLength = 0;

static VOID DestroyCryptoKeyImmediate(_In_ __drv_freesMem(Mem) PSENTRYONE_CRYPTO_KEY Ctx)
{
    RtlSecureZeroMemory(Ctx->RawXtsKey, sizeof(Ctx->RawXtsKey));

    if (Ctx->KeyHandle != NULL) {
        BCryptDestroyKey(Ctx->KeyHandle);
        Ctx->KeyHandle = NULL;
    }

    if (Ctx->KeyObject != NULL) {
        RtlSecureZeroMemory(Ctx->KeyObject, Ctx->KeyObjectSize);
        ExFreePoolWithTag(Ctx->KeyObject, SENTRYONE_POOL_TAG);
        Ctx->KeyObject = NULL;
    }

    if (Ctx->DestroyWorkItem != NULL) {
        IoFreeWorkItem(Ctx->DestroyWorkItem);
        Ctx->DestroyWorkItem = NULL;
    }

    ExFreePoolWithTag(Ctx, SENTRYONE_POOL_TAG);
}

static VOID DestroyCryptoKeyWorkRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_opt_ PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    if (Context != NULL) {
        PSENTRYONE_CRYPTO_KEY ctx = (PSENTRYONE_CRYPTO_KEY)Context;
        PVOLUME_FILTER_EXTENSION volExt = ctx->HoldsRemoveLock ? ctx->VolExt : NULL;
        DestroyCryptoKeyImmediate(ctx);
        if (volExt != NULL) {
            IoReleaseRemoveLock(&volExt->RemoveLock, ctx);
        }
    }
}

NTSTATUS CryptoInit(VOID)
{
    NTSTATUS status = BCryptOpenAlgorithmProvider(
        &g_XtsAlgHandle,
        BCRYPT_XTS_AES_ALGORITHM,
        NULL,
        BCRYPT_PROV_DISPATCH
    );
    if (!NT_SUCCESS(status)) {
        KdPrint(("SentryOne: Failed to open XTS-AES provider (0x%08X)\n", status));
        return status;
    }

    ULONG cbResult = 0;
    status = BCryptGetProperty(
        g_XtsAlgHandle,
        BCRYPT_OBJECT_LENGTH,
        (PUCHAR)&g_XtsKeyObjectLength,
        sizeof(g_XtsKeyObjectLength),
        &cbResult,
        0
    );
    if (!NT_SUCCESS(status) || g_XtsKeyObjectLength == 0) {
        KdPrint(("SentryOne: Failed to query XTS-AES object length (0x%08X)\n", status));
        CryptoCleanup();
        return NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
    }

    status = BCryptOpenAlgorithmProvider(
        &g_HmacSha256AlgHandle,
        BCRYPT_SHA256_ALGORITHM,
        NULL,
        BCRYPT_ALG_HANDLE_HMAC_FLAG
    );
    if (!NT_SUCCESS(status)) {
        KdPrint(("SentryOne: Failed to open HMAC-SHA256 provider (0x%08X)\n", status));
        CryptoCleanup();
        return status;
    }

    return STATUS_SUCCESS;
}

VOID CryptoCleanup(VOID)
{
    if (g_HmacSha256AlgHandle != NULL) {
        BCryptCloseAlgorithmProvider(g_HmacSha256AlgHandle, 0);
        g_HmacSha256AlgHandle = NULL;
    }

    if (g_XtsAlgHandle != NULL) {
        BCryptCloseAlgorithmProvider(g_XtsAlgHandle, 0);
        g_XtsAlgHandle = NULL;
    }

    g_XtsKeyObjectLength = 0;
}

NTSTATUS GenerateRandomBytes(
    _Out_writes_bytes_(Len) PUCHAR Buffer,
    _In_ ULONG Len
)
{
    if (Buffer == NULL || Len == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    return BCryptGenRandom(NULL, Buffer, Len, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

NTSTATUS DeriveVolumeKeyAndVerifier(
    _In_reads_bytes_(PassphraseLen) const UCHAR* Passphrase,
    _In_ ULONG PassphraseLen,
    _In_reads_bytes_(SaltLen) const UCHAR* Salt,
    _In_ ULONG SaltLen,
    _In_ ULONG Iterations,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutXtsKey,
    _Out_writes_bytes_(SENTRYONE_KEY_VERIFIER_SIZE) PUCHAR OutVerifier
)
{
    if (g_HmacSha256AlgHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Passphrase == NULL || PassphraseLen == 0 || PassphraseLen > SENTRYONE_MAX_PASSPHRASE_LEN ||
        Salt == NULL || SaltLen == 0 || Iterations == 0 || Iterations > SENTRYONE_MAX_PBKDF2_ITERATIONS) {
        return STATUS_INVALID_PARAMETER;
    }

    UCHAR derived[SENTRYONE_XTS_KEY_SIZE + SENTRYONE_KEY_VERIFIER_SIZE];
    NTSTATUS status = BCryptDeriveKeyPBKDF2(
        g_HmacSha256AlgHandle,
        (PUCHAR)Passphrase,
        PassphraseLen,
        (PUCHAR)Salt,
        SaltLen,
        (ULONGLONG)Iterations,
        derived,
        sizeof(derived),
        0
    );

    if (NT_SUCCESS(status)) {
        RtlCopyMemory(OutXtsKey, derived, SENTRYONE_XTS_KEY_SIZE);
        RtlCopyMemory(OutVerifier, derived + SENTRYONE_XTS_KEY_SIZE, SENTRYONE_KEY_VERIFIER_SIZE);
    }

    RtlSecureZeroMemory(derived, sizeof(derived));
    return status;
}

BOOLEAN ConstantTimeEqual(
    _In_reads_bytes_(Len) const UCHAR* A,
    _In_reads_bytes_(Len) const UCHAR* B,
    _In_ ULONG Len
)
{
    UCHAR diff = 0;
    for (ULONG i = 0; i < Len; i++) {
        diff |= (UCHAR)(A[i] ^ B[i]);
    }
    return diff == 0;
}

static NTSTATUS ComputeHmacSha256(
    _In_reads_bytes_(KeyLen) const UCHAR* Key,
    _In_ ULONG KeyLen,
    _In_reads_bytes_(DataLen) const UCHAR* Data,
    _In_ ULONG DataLen,
    _Out_writes_bytes_(32) PUCHAR OutMac
)
{
    if (g_HmacSha256AlgHandle == NULL || Key == NULL || KeyLen == 0 || OutMac == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    BCRYPT_HASH_HANDLE hHash = NULL;
    NTSTATUS status = BCryptCreateHash(
        g_HmacSha256AlgHandle,
        &hHash,
        NULL,
        0,
        (PUCHAR)Key,
        KeyLen,
        0
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (Data != NULL && DataLen > 0) {
        status = BCryptHashData(hHash, (PUCHAR)Data, DataLen, 0);
    }
    if (NT_SUCCESS(status)) {
        status = BCryptFinishHash(hHash, OutMac, 32, 0);
    }

    BCryptDestroyHash(hHash);
    return status;
}

static NTSTATUS DeriveSlotWrapKeysFromRecoveryKey(
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* RecoveryKey,
    _In_reads_bytes_(SENTRYONE_SALT_SIZE) const UCHAR* Salt,
    _Out_writes_bytes_(32) PUCHAR OutEncKey,
    _Out_writes_bytes_(32) PUCHAR OutMacKey
)
{
    // HKDF-like expansion using HMAC-SHA256 with domain separation.
    // The recovery key carries 256 bits of CSPRNG entropy.
    static const UCHAR prefixEnc[] = "SentryOne-RecEnc-v4";
    static const UCHAR prefixMac[] = "SentryOne-RecMac-v4";
    UCHAR msg[sizeof(prefixEnc) - 1 + SENTRYONE_SALT_SIZE];

    RtlCopyMemory(msg, prefixEnc, sizeof(prefixEnc) - 1);
    RtlCopyMemory(msg + sizeof(prefixEnc) - 1, Salt, SENTRYONE_SALT_SIZE);
    NTSTATUS status = ComputeHmacSha256(RecoveryKey, SENTRYONE_RECOVERY_KEY_SIZE, msg, sizeof(msg), OutEncKey);

    if (NT_SUCCESS(status)) {
        RtlCopyMemory(msg, prefixMac, sizeof(prefixMac) - 1);
        RtlCopyMemory(msg + sizeof(prefixMac) - 1, Salt, SENTRYONE_SALT_SIZE);
        status = ComputeHmacSha256(RecoveryKey, SENTRYONE_RECOVERY_KEY_SIZE, msg, sizeof(msg), OutMacKey);
    }

    RtlSecureZeroMemory(msg, sizeof(msg));
    return status;
}

static NTSTATUS ComputeSlotKeystreamAndTag(
    _In_reads_bytes_(32) const UCHAR* EncKey,
    _In_reads_bytes_(32) const UCHAR* MacKey,
    _In_ ULONG SlotId,
    _In_ const SENTRYONE_KEY_SLOT* Slot,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutKeystream,
    _Out_writes_bytes_(SENTRYONE_SLOT_TAG_SIZE) PUCHAR OutTag
)
{
    static const UCHAR ksLabel[5] = { 'S', '1', '-', 'K', 'S' };
    static const UCHAR macLabel[6] = { 'S', '1', '-', 'M', 'A', 'C' };

    UCHAR ksInput[sizeof(ksLabel) + SENTRYONE_SLOT_IV_SIZE + 1];
    RtlCopyMemory(ksInput, ksLabel, sizeof(ksLabel));
    RtlCopyMemory(ksInput + sizeof(ksLabel), Slot->Iv, SENTRYONE_SLOT_IV_SIZE);

    ksInput[sizeof(ksInput) - 1] = 0x00;
    NTSTATUS status = ComputeHmacSha256(EncKey, 32, ksInput, sizeof(ksInput), OutKeystream);
    if (NT_SUCCESS(status)) {
        ksInput[sizeof(ksInput) - 1] = 0x01;
        status = ComputeHmacSha256(EncKey, 32, ksInput, sizeof(ksInput), OutKeystream + 32);
    }
    RtlSecureZeroMemory(ksInput, sizeof(ksInput));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    UCHAR macInput[sizeof(macLabel) + sizeof(ULONG) + sizeof(ULONG) + sizeof(ULONG) +
                   SENTRYONE_SALT_SIZE + SENTRYONE_SLOT_IV_SIZE + SENTRYONE_XTS_KEY_SIZE];
    ULONG pos = 0;
    RtlCopyMemory(macInput + pos, macLabel, sizeof(macLabel)); pos += sizeof(macLabel);
    RtlCopyMemory(macInput + pos, &SlotId, sizeof(SlotId)); pos += sizeof(SlotId);
    RtlCopyMemory(macInput + pos, &Slot->Flags, sizeof(Slot->Flags)); pos += sizeof(Slot->Flags);
    RtlCopyMemory(macInput + pos, &Slot->KdfIterations, sizeof(Slot->KdfIterations)); pos += sizeof(Slot->KdfIterations);
    RtlCopyMemory(macInput + pos, Slot->Salt, SENTRYONE_SALT_SIZE); pos += SENTRYONE_SALT_SIZE;
    RtlCopyMemory(macInput + pos, Slot->Iv, SENTRYONE_SLOT_IV_SIZE); pos += SENTRYONE_SLOT_IV_SIZE;
    RtlCopyMemory(macInput + pos, Slot->WrappedVmk, SENTRYONE_XTS_KEY_SIZE); pos += SENTRYONE_XTS_KEY_SIZE;

    status = ComputeHmacSha256(MacKey, 32, macInput, pos, OutTag);
    RtlSecureZeroMemory(macInput, sizeof(macInput));
    return status;
}

static NTSTATUS WrapVmkWithDerivedKeys(
    _In_reads_bytes_(32) const UCHAR* EncKey,
    _In_reads_bytes_(32) const UCHAR* MacKey,
    _In_ ULONG SlotId,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* Vmk,
    _Inout_ PSENTRYONE_KEY_SLOT Slot
)
{
    UCHAR ksInput[5 + SENTRYONE_SLOT_IV_SIZE + 1] = { 'S', '1', '-', 'K', 'S' };
    UCHAR keystream[SENTRYONE_XTS_KEY_SIZE];
    RtlCopyMemory(ksInput + 5, Slot->Iv, SENTRYONE_SLOT_IV_SIZE);

    ksInput[sizeof(ksInput) - 1] = 0x00;
    NTSTATUS status = ComputeHmacSha256(EncKey, 32, ksInput, sizeof(ksInput), keystream);
    if (NT_SUCCESS(status)) {
        ksInput[sizeof(ksInput) - 1] = 0x01;
        status = ComputeHmacSha256(EncKey, 32, ksInput, sizeof(ksInput), keystream + 32);
    }
    RtlSecureZeroMemory(ksInput, sizeof(ksInput));

    if (NT_SUCCESS(status)) {
        for (ULONG i = 0; i < SENTRYONE_XTS_KEY_SIZE; i++) {
            Slot->WrappedVmk[i] = Vmk[i] ^ keystream[i];
        }
        status = ComputeSlotKeystreamAndTag(EncKey, MacKey, SlotId, Slot, keystream, Slot->Tag);
    }

    RtlSecureZeroMemory(keystream, sizeof(keystream));
    return status;
}

NTSTATUS WrapVmkWithPassphrase(
    _In_reads_bytes_(PassphraseLen) const UCHAR* Passphrase,
    _In_ ULONG PassphraseLen,
    _In_ ULONG Iterations,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* Vmk,
    _Out_ PSENTRYONE_KEY_SLOT OutSlot
)
{
    if (g_HmacSha256AlgHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Passphrase == NULL || PassphraseLen == 0 || PassphraseLen > SENTRYONE_MAX_PASSPHRASE_LEN ||
        Iterations == 0 || Iterations > SENTRYONE_MAX_PBKDF2_ITERATIONS || Vmk == NULL || OutSlot == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(OutSlot, sizeof(*OutSlot));
    OutSlot->Flags = SENTRYONE_SLOT_FLAG_USED;
    OutSlot->KdfIterations = Iterations;

    NTSTATUS status = GenerateRandomBytes(OutSlot->Salt, SENTRYONE_SALT_SIZE);
    if (NT_SUCCESS(status)) {
        status = GenerateRandomBytes(OutSlot->Iv, SENTRYONE_SLOT_IV_SIZE);
    }

    UCHAR derived[64];
    if (NT_SUCCESS(status)) {
        status = BCryptDeriveKeyPBKDF2(
            g_HmacSha256AlgHandle,
            (PUCHAR)Passphrase,
            PassphraseLen,
            OutSlot->Salt,
            SENTRYONE_SALT_SIZE,
            (ULONGLONG)Iterations,
            derived,
            sizeof(derived),
            0
        );
    }
    if (NT_SUCCESS(status)) {
        status = WrapVmkWithDerivedKeys(derived, derived + 32, SENTRYONE_SLOT_ID_PASSPHRASE, Vmk, OutSlot);
    }

    RtlSecureZeroMemory(derived, sizeof(derived));
    if (!NT_SUCCESS(status)) {
        RtlSecureZeroMemory(OutSlot, sizeof(*OutSlot));
    }
    return status;
}

NTSTATUS UnwrapVmkWithPassphrase(
    _In_reads_bytes_(PassphraseLen) const UCHAR* Passphrase,
    _In_ ULONG PassphraseLen,
    _In_ const SENTRYONE_KEY_SLOT* Slot,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutVmk
)
{
    RtlZeroMemory(OutVmk, SENTRYONE_XTS_KEY_SIZE);

    if (g_HmacSha256AlgHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Passphrase == NULL || PassphraseLen == 0 || PassphraseLen > SENTRYONE_MAX_PASSPHRASE_LEN ||
        Slot == NULL || (Slot->Flags & SENTRYONE_SLOT_FLAG_USED) == 0 ||
        Slot->KdfIterations == 0 || Slot->KdfIterations > SENTRYONE_MAX_PBKDF2_ITERATIONS) {
        return STATUS_INVALID_PARAMETER;
    }

    UCHAR derived[64];
    UCHAR keystream[SENTRYONE_XTS_KEY_SIZE];
    UCHAR expectedTag[SENTRYONE_SLOT_TAG_SIZE];

    NTSTATUS status = BCryptDeriveKeyPBKDF2(
        g_HmacSha256AlgHandle,
        (PUCHAR)Passphrase,
        PassphraseLen,
        (PUCHAR)Slot->Salt,
        SENTRYONE_SALT_SIZE,
        (ULONGLONG)Slot->KdfIterations,
        derived,
        sizeof(derived),
        0
    );
    if (NT_SUCCESS(status)) {
        status = ComputeSlotKeystreamAndTag(
            derived, derived + 32, SENTRYONE_SLOT_ID_PASSPHRASE, Slot, keystream, expectedTag
        );
    }
    if (NT_SUCCESS(status)) {
        if (!ConstantTimeEqual(expectedTag, Slot->Tag, SENTRYONE_SLOT_TAG_SIZE)) {
            status = STATUS_WRONG_PASSWORD;
        }
        else {
            for (ULONG i = 0; i < SENTRYONE_XTS_KEY_SIZE; i++) {
                OutVmk[i] = Slot->WrappedVmk[i] ^ keystream[i];
            }
        }
    }

    RtlSecureZeroMemory(derived, sizeof(derived));
    RtlSecureZeroMemory(keystream, sizeof(keystream));
    RtlSecureZeroMemory(expectedTag, sizeof(expectedTag));
    return status;
}

NTSTATUS WrapVmkWithRecoveryKey(
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* RecoveryKey,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* Vmk,
    _Out_ PSENTRYONE_KEY_SLOT OutSlot
)
{
    if (g_HmacSha256AlgHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (RecoveryKey == NULL || Vmk == NULL || OutSlot == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(OutSlot, sizeof(*OutSlot));
    OutSlot->Flags = SENTRYONE_SLOT_FLAG_USED;
    OutSlot->KdfIterations = 0;

    NTSTATUS status = GenerateRandomBytes(OutSlot->Salt, SENTRYONE_SALT_SIZE);
    if (NT_SUCCESS(status)) {
        status = GenerateRandomBytes(OutSlot->Iv, SENTRYONE_SLOT_IV_SIZE);
    }

    UCHAR encKey[32];
    UCHAR macKey[32];
    if (NT_SUCCESS(status)) {
        status = DeriveSlotWrapKeysFromRecoveryKey(RecoveryKey, OutSlot->Salt, encKey, macKey);
    }
    if (NT_SUCCESS(status)) {
        status = WrapVmkWithDerivedKeys(encKey, macKey, SENTRYONE_SLOT_ID_RECOVERY, Vmk, OutSlot);
    }

    RtlSecureZeroMemory(encKey, sizeof(encKey));
    RtlSecureZeroMemory(macKey, sizeof(macKey));
    if (!NT_SUCCESS(status)) {
        RtlSecureZeroMemory(OutSlot, sizeof(*OutSlot));
    }
    return status;
}

NTSTATUS UnwrapVmkWithRecoveryKey(
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* RecoveryKey,
    _In_ const SENTRYONE_KEY_SLOT* Slot,
    _Out_writes_bytes_(SENTRYONE_XTS_KEY_SIZE) PUCHAR OutVmk
)
{
    RtlZeroMemory(OutVmk, SENTRYONE_XTS_KEY_SIZE);

    if (g_HmacSha256AlgHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (RecoveryKey == NULL || Slot == NULL || (Slot->Flags & SENTRYONE_SLOT_FLAG_USED) == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    UCHAR encKey[32];
    UCHAR macKey[32];
    UCHAR keystream[SENTRYONE_XTS_KEY_SIZE];
    UCHAR expectedTag[SENTRYONE_SLOT_TAG_SIZE];

    NTSTATUS status = DeriveSlotWrapKeysFromRecoveryKey(RecoveryKey, Slot->Salt, encKey, macKey);
    if (NT_SUCCESS(status)) {
        status = ComputeSlotKeystreamAndTag(
            encKey, macKey, SENTRYONE_SLOT_ID_RECOVERY, Slot, keystream, expectedTag
        );
    }
    if (NT_SUCCESS(status)) {
        if (!ConstantTimeEqual(expectedTag, Slot->Tag, SENTRYONE_SLOT_TAG_SIZE)) {
            status = STATUS_WRONG_PASSWORD;
        }
        else {
            for (ULONG i = 0; i < SENTRYONE_XTS_KEY_SIZE; i++) {
                OutVmk[i] = Slot->WrappedVmk[i] ^ keystream[i];
            }
        }
    }

    RtlSecureZeroMemory(encKey, sizeof(encKey));
    RtlSecureZeroMemory(macKey, sizeof(macKey));
    RtlSecureZeroMemory(keystream, sizeof(keystream));
    RtlSecureZeroMemory(expectedTag, sizeof(expectedTag));
    return status;
}

NTSTATUS CreateCryptoKeyContext(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_reads_bytes_(SENTRYONE_XTS_KEY_SIZE) const UCHAR* XtsKey,
    _In_ BOOLEAN SparseMode,
    _Outptr_ PSENTRYONE_CRYPTO_KEY* OutCtx
)
{
    *OutCtx = NULL;

    if (g_XtsAlgHandle == NULL || g_XtsKeyObjectLength == 0 || DeviceObject == NULL || XtsKey == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    PSENTRYONE_CRYPTO_KEY ctx = (PSENTRYONE_CRYPTO_KEY)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(SENTRYONE_CRYPTO_KEY),
        SENTRYONE_POOL_TAG
    );
    if (ctx == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->KeyObject = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        g_XtsKeyObjectLength,
        SENTRYONE_POOL_TAG
    );
    if (ctx->KeyObject == NULL) {
        ExFreePoolWithTag(ctx, SENTRYONE_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->KeyObjectSize = g_XtsKeyObjectLength;

    ctx->DestroyWorkItem = IoAllocateWorkItem(DeviceObject);
    if (ctx->DestroyWorkItem == NULL) {
        DestroyCryptoKeyImmediate(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = BCryptGenerateSymmetricKey(
        g_XtsAlgHandle,
        &ctx->KeyHandle,
        ctx->KeyObject,
        ctx->KeyObjectSize,
        (PUCHAR)XtsKey,
        SENTRYONE_XTS_KEY_SIZE,
        0
    );
    if (!NT_SUCCESS(status)) {
        KdPrint(("SentryOne: BCryptGenerateSymmetricKey failed (0x%08X)\n", status));
        DestroyCryptoKeyImmediate(ctx);
        return status;
    }

    ULONG sectorSize = SENTRYONE_SECTOR_SIZE;
    status = BCryptSetProperty(
        ctx->KeyHandle,
        BCRYPT_MESSAGE_BLOCK_LENGTH,
        (PUCHAR)&sectorSize,
        sizeof(sectorSize),
        0
    );
    if (!NT_SUCCESS(status)) {
        KdPrint(("SentryOne: BCryptSetProperty(BCRYPT_MESSAGE_BLOCK_LENGTH) failed (0x%08X)\n", status));
        DestroyCryptoKeyImmediate(ctx);
        return status;
    }

    RtlCopyMemory(ctx->RawXtsKey, XtsKey, SENTRYONE_XTS_KEY_SIZE);
    ctx->VolExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    ctx->HoldsRemoveLock = FALSE;
    ctx->SparseMode = SparseMode;
    ctx->RefCount = 1;
    *OutCtx = ctx;
    return STATUS_SUCCESS;
}

VOID ReferenceCryptoKey(_In_ PSENTRYONE_CRYPTO_KEY Ctx)
{
    InterlockedIncrement(&Ctx->RefCount);
}

VOID ReleaseCryptoKey(_In_opt_ PSENTRYONE_CRYPTO_KEY Ctx)
{
    if (Ctx == NULL) {
        return;
    }

    if (InterlockedDecrement(&Ctx->RefCount) == 0) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            DestroyCryptoKeyImmediate(Ctx);
        }
        else {
            if (Ctx->VolExt != NULL && NT_SUCCESS(IoAcquireRemoveLock(&Ctx->VolExt->RemoveLock, Ctx))) {
                Ctx->HoldsRemoveLock = TRUE;
            }
            IoQueueWorkItem(Ctx->DestroyWorkItem, DestroyCryptoKeyWorkRoutine, DelayedWorkQueue, Ctx);
        }
    }
}

BOOLEAN IsAllZeroSector(
    _In_reads_bytes_(SENTRYONE_SECTOR_SIZE) const UCHAR* Sector
)
{
    const ULONGLONG UNALIGNED* q = (const ULONGLONG UNALIGNED*)Sector;
    for (ULONG i = 0; i < (SENTRYONE_SECTOR_SIZE / sizeof(ULONGLONG)); i++) {
        if (q[i] != 0) {
            return FALSE;
        }
    }
    return TRUE;
}

NTSTATUS XtsTransformBufferEx(
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_ BOOLEAN Encrypt,
    _In_ BOOLEAN SkipZeroSectors
)
{
    if (KeyCtx == NULL || KeyCtx->KeyHandle == NULL || Buffer == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Length == 0) {
        return STATUS_SUCCESS;
    }

    if ((ByteOffset % SENTRYONE_SECTOR_SIZE) != 0 || (Length % SENTRYONE_SECTOR_SIZE) != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    for (ULONG offset = 0; offset < Length; offset += SENTRYONE_SECTOR_SIZE) {
        PUCHAR sectorPtr = Buffer + offset;
        if (SkipZeroSectors && IsAllZeroSector(sectorPtr)) {
            continue;
        }

        ULONGLONG tweak = (ByteOffset + offset) / SENTRYONE_SECTOR_SIZE;
        ULONG cbResult = 0;

        NTSTATUS status;
        if (Encrypt) {
            status = BCryptEncrypt(
                KeyCtx->KeyHandle,
                sectorPtr,
                SENTRYONE_SECTOR_SIZE,
                NULL,
                (PUCHAR)&tweak,
                sizeof(tweak),
                sectorPtr,
                SENTRYONE_SECTOR_SIZE,
                &cbResult,
                0
            );
        }
        else {
            status = BCryptDecrypt(
                KeyCtx->KeyHandle,
                sectorPtr,
                SENTRYONE_SECTOR_SIZE,
                NULL,
                (PUCHAR)&tweak,
                sizeof(tweak),
                sectorPtr,
                SENTRYONE_SECTOR_SIZE,
                &cbResult,
                0
            );
        }

        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (cbResult != SENTRYONE_SECTOR_SIZE) {
            return STATUS_INTERNAL_ERROR;
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS XtsTransformBuffer(
    _In_ PSENTRYONE_CRYPTO_KEY KeyCtx,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_ BOOLEAN Encrypt
)
{
    return XtsTransformBufferEx(KeyCtx, Buffer, Length, ByteOffset, Encrypt, FALSE);
}
