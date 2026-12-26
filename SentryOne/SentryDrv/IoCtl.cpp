#include "Ioctl.h"

static BOOLEAN IsSystemDriveVolume(_In_ PVOLUME_FILTER_EXTENSION VolExt)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    WCHAR sysDrive = SharedUserData->NtSystemRoot[0];
    if (sysDrive >= L'a' && sysDrive <= L'z') {
        sysDrive = (WCHAR)(sysDrive - L'a' + L'A');
    }
    if (sysDrive < L'A' || sysDrive > L'Z') {
        return FALSE;
    }

    WCHAR mountPoint[SENTRYONE_MOUNT_POINT_LEN] = { 0 };
    if (!NT_SUCCESS(QueryVolumeMountPoint(VolExt, mountPoint, SENTRYONE_MOUNT_POINT_LEN))) {
        return FALSE;
    }

    WCHAR volDrive = mountPoint[0];
    if (volDrive >= L'a' && volDrive <= L'z') {
        volDrive = (WCHAR)(volDrive - L'a' + L'A');
    }

    return (volDrive == sysDrive && mountPoint[1] == L':' &&
            (mountPoint[2] == L'\0' ||
             ((mountPoint[2] == L'\\' || mountPoint[2] == L'/') && mountPoint[3] == L'\0')));
}

NTSTATUS DispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ctrlExt = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;

    if (ctrlExt->Type == DevTypeVolumeFilter) {
        PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
        NTSTATUS lockStatus = IoAcquireRemoveLock(&volExt->RemoveLock, Irp);
        if (!NT_SUCCESS(lockStatus)) {
            Irp->IoStatus.Status = lockStatus;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return lockStatus;
        }

        PIO_STACK_LOCATION volSp = IoGetCurrentIrpStackLocation(Irp);
        ULONG volIoctl = volSp->Parameters.DeviceIoControl.IoControlCode;

        if (volIoctl == IOCTL_VOLUME_ONLINE) {
            KEVENT event;
            KeInitializeEvent(&event, NotificationEvent, FALSE);

            IoCopyCurrentIrpStackLocationToNext(Irp);
            IoSetCompletionRoutine(Irp, PnpStartCompletionRoutine, &event, TRUE, TRUE, TRUE);

            NTSTATUS volStatus = IoCallDriver(volExt->LowerDeviceObject, Irp);
            if (volStatus == STATUS_PENDING) {
                KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
                volStatus = Irp->IoStatus.Status;
            }

            if (NT_SUCCESS(volStatus)) {
                KIRQL startIrql;
                KeAcquireSpinLock(&volExt->StateLock, &startIrql);
                volExt->VolumeStarted = TRUE;
                KeReleaseSpinLock(&volExt->StateLock, startIrql);
                ProbeOnDiskHeader(volExt);
            }

            Irp->IoStatus.Status = volStatus;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
            return volStatus;
        }

        if (volIoctl == IOCTL_DISK_GET_LENGTH_INFO ||
            volIoctl == IOCTL_DISK_GET_PARTITION_INFO_EX ||
            volIoctl == IOCTL_DISK_GET_PARTITION_INFO ||
            volIoctl == IOCTL_DISK_GET_DRIVE_GEOMETRY_EX) {

            KIRQL oldIrql;
            SENTRYONE_VOLUME_STATE state;
            KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
            state = volExt->State;
            KeReleaseSpinLock(&volExt->StateLock, oldIrql);

            if (state != SentryOneStateUnprotected) {
                IoCopyCurrentIrpStackLocationToNext(Irp);
                IoSetCompletionRoutine(Irp, VolumeLengthCompletionRoutine, NULL, TRUE, TRUE, TRUE);
                return IoCallDriver(volExt->LowerDeviceObject, Irp);
            }
        }

        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, RemoveLockCompletionRoutine, NULL, TRUE, TRUE, TRUE);
        return IoCallDriver(volExt->LowerDeviceObject, Irp);
    }

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG ioctl = irpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = irpSp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID sysBuf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    switch (ioctl) {

    case IOCTL_SENTRYONE_QUERY_VOLUMES: {
        if (outLen < sizeof(SENTRYONE_QUERY_RESPONSE) || sysBuf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_QUERY_RESPONSE resp = (PSENTRYONE_QUERY_RESPONSE)sysBuf;
        RtlZeroMemory(resp, sizeof(SENTRYONE_QUERY_RESPONSE));

        // Snapshot up to 2x max volumes so unmounted system partitions (EFI/MSR/Recovery)
        // don't crowd out real mounted block drives.
        const ULONG maxSnapshots = SENTRYONE_MAX_VOLUMES * 2;
        PVOLUME_FILTER_EXTENSION snapshot[SENTRYONE_MAX_VOLUMES * 2];
        ULONG snapshotCount = 0;

        KIRQL oldIrql;
        KeAcquireSpinLock(&g_VolumeListLock, &oldIrql);
        for (PLIST_ENTRY e = g_VolumeList.Flink; e != &g_VolumeList && snapshotCount < maxSnapshots; e = e->Flink) {
            PVOLUME_FILTER_EXTENSION v = CONTAINING_RECORD(e, VOLUME_FILTER_EXTENSION, ListEntry);

            // Only consider writable block devices (skip CD/DVD/network/non-disk)
            if (v->PhysicalDeviceObject == NULL) {
                continue;
            }
            DEVICE_TYPE devType = v->PhysicalDeviceObject->DeviceType;
            if ((devType != FILE_DEVICE_DISK && devType != FILE_DEVICE_MASS_STORAGE) ||
                (v->PhysicalDeviceObject->Characteristics & FILE_READ_ONLY_DEVICE) != 0) {
                continue;
            }

            if (!NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, Irp))) {
                continue;
            }

            snapshot[snapshotCount++] = v;
        }
        KeReleaseSpinLock(&g_VolumeListLock, oldIrql);

        // Fetch live DOS mount points at PASSIVE_LEVEL and emit ONLY mounted drives
        ULONG outCount = 0;
        for (ULONG i = 0; i < snapshotCount; i++) {
            PVOLUME_FILTER_EXTENSION v = snapshot[i];
            WCHAR mountPoint[SENTRYONE_MOUNT_POINT_LEN] = { 0 };

            NTSTATUS mpStatus = QueryVolumeMountPoint(v, mountPoint, SENTRYONE_MOUNT_POINT_LEN);
            BOOLEAN hasMount = (NT_SUCCESS(mpStatus) || mpStatus == STATUS_BUFFER_OVERFLOW) &&
                               (mountPoint[0] != L'\0');

            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (hasMount) {
                RtlStringCchCopyW(v->MountPoint, SENTRYONE_MOUNT_POINT_LEN, mountPoint);
            }
            else {
                v->MountPoint[0] = L'\0';
            }
            SENTRYONE_VOLUME_STATE state = v->State;
            BOOLEAN hasKey = v->HasKey;
            BOOLEAN hasRecoveryKey = v->HasRecoveryKey;
            BOOLEAN supportsReset = (v->HeaderVersion == SENTRYONE_HEADER_VER);
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (hasMount && outCount < SENTRYONE_MAX_VOLUMES) {
                PSENTRYONE_VOLUME_INFO slot = &resp->Volumes[outCount++];
                slot->VolumeId = v->VolumeId;
                RtlStringCchCopyW(slot->DeviceName, SENTRYONE_VOL_NAME_LEN, v->DeviceName);
                RtlStringCchCopyW(slot->MountPoint, SENTRYONE_MOUNT_POINT_LEN, mountPoint);
                slot->State = state;
                slot->HasKeyLoaded = hasKey;
                slot->HasRecoveryKey = hasRecoveryKey;
                slot->SupportsPassphraseReset = supportsReset;
            }

            IoReleaseRemoveLock(&v->RemoveLock, Irp);
        }

        resp->Count = outCount;
        info = sizeof(SENTRYONE_QUERY_RESPONSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SENTRYONE_GET_SESSION_NONCE: {
        if (outLen < sizeof(SENTRYONE_NONCE_RESPONSE) || sysBuf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        PCONTROL_HANDLE_CONTEXT handleCtx = (irpSp->FileObject != NULL)
            ? (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext
            : NULL;
        if (handleCtx == NULL) {
            status = STATUS_INVALID_HANDLE;
            break;
        }

        UCHAR tempNonce[SENTRYONE_NONCE_SIZE];
        UCHAR tempRecNonce[SENTRYONE_RECOVERY_KEY_SIZE];
        status = GenerateRandomBytes(tempNonce, SENTRYONE_NONCE_SIZE);
        if (NT_SUCCESS(status)) {
            status = GenerateRandomBytes(tempRecNonce, SENTRYONE_RECOVERY_KEY_SIZE);
        }
        if (!NT_SUCCESS(status)) {
            RtlSecureZeroMemory(tempNonce, sizeof(tempNonce));
            RtlSecureZeroMemory(tempRecNonce, sizeof(tempRecNonce));
            break;
        }

        ULONGLONG sessionId = (ULONGLONG)InterlockedIncrement64(&g_NextSessionId);
        if (sessionId == 0) {
            sessionId = (ULONGLONG)InterlockedIncrement64(&g_NextSessionId);
        }

        PSENTRYONE_NONCE_RESPONSE resp = (PSENTRYONE_NONCE_RESPONSE)sysBuf;
        KIRQL oldIrql;

        KeAcquireSpinLock(&handleCtx->Lock, &oldIrql);
        handleCtx->SessionId = sessionId;
        RtlCopyMemory(handleCtx->Nonce, tempNonce, SENTRYONE_NONCE_SIZE);
        RtlCopyMemory(handleCtx->RecoveryNonce, tempRecNonce, SENTRYONE_RECOVERY_KEY_SIZE);
        handleCtx->NonceValid = TRUE;

        resp->SessionId = sessionId;
        RtlCopyMemory(resp->Nonce, handleCtx->Nonce, SENTRYONE_NONCE_SIZE);
        RtlCopyMemory(resp->RecoveryNonce, handleCtx->RecoveryNonce, SENTRYONE_RECOVERY_KEY_SIZE);
        KeReleaseSpinLock(&handleCtx->Lock, oldIrql);

        RtlSecureZeroMemory(tempNonce, sizeof(tempNonce));
        RtlSecureZeroMemory(tempRecNonce, sizeof(tempRecNonce));

        info = sizeof(SENTRYONE_NONCE_RESPONSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SENTRYONE_PROTECT_VOLUME: {
        if (inLen < sizeof(SENTRYONE_KEY_REQUEST) || sysBuf == NULL) {
            if (sysBuf != NULL && inLen > 0) {
                RtlSecureZeroMemory(sysBuf, inLen);
            }
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_KEY_REQUEST req = (PSENTRYONE_KEY_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) {
            RtlSecureZeroMemory(sysBuf, inLen);
            status = STATUS_NOT_FOUND;
            break;
        }

        UCHAR passphrase[SENTRYONE_MAX_PASSPHRASE_LEN];
        ULONG passphraseLen = 0;
        PCONTROL_HANDLE_CONTEXT handleCtx = (irpSp->FileObject != NULL)
            ? (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext
            : NULL;
        status = UnmaskAndConsumeSessionPassphrase(handleCtx, req, passphrase, &passphraseLen);
        RtlSecureZeroMemory(sysBuf, inLen);

        if (NT_SUCCESS(status) && IsSystemDriveVolume(v)) {
            RtlSecureZeroMemory(passphrase, sizeof(passphrase));
            status = STATUS_ACCESS_DENIED;
        }

        if (NT_SUCCESS(status)) {
            KIRQL oldIrql;
            BOOLEAN transitionStarted = FALSE;

            // Validate state and claim exclusive transition ownership BEFORE touching disk
            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->State != SentryOneStateUnprotected) {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            else if (v->TransitionInProgress) {
                status = STATUS_DEVICE_BUSY;
            }
            else {
                v->TransitionInProgress = TRUE;
                transitionStarted = TRUE;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (transitionStarted) {
                UCHAR vmk[SENTRYONE_XTS_KEY_SIZE] = { 0 };
                SENTRYONE_KEY_SLOT passwordSlot = { 0 };
                PSENTRYONE_CRYPTO_KEY newKeyCtx = NULL;
                ULONGLONG physicalLength = 0;
                ULONGLONG usableLength = 0;
                ULONGLONG backupOffset = 0;
                ULONGLONG primaryOffset = 0;

                status = SyncQueryLowerVolumeLength(v->LowerDeviceObject, &physicalLength);
                if (NT_SUCCESS(status) && physicalLength < SENTRYONE_MIN_VOLUME_SIZE) {
                    status = STATUS_INVALID_DEVICE_STATE;
                }
                if (NT_SUCCESS(status)) {
                    ComputeTailLayout(physicalLength, &usableLength, &backupOffset, &primaryOffset);
                    status = GenerateRandomBytes(vmk, sizeof(vmk));
                }
                if (NT_SUCCESS(status)) {
                    status = WrapVmkWithPassphrase(
                        passphrase, passphraseLen,
                        SENTRYONE_PBKDF2_ITERATIONS,
                        vmk,
                        &passwordSlot
                    );
                }
                if (NT_SUCCESS(status)) {
                    status = CreateCryptoKeyContext(v->SelfDeviceObject, vmk, TRUE, &newKeyCtx);
                }
                if (NT_SUCCESS(status)) {
                    // Encrypt existing non-zero sectors [0, usableLength) in-place (zero offset shift).
                    // If any chunk fails, roll back [0, transformed) so the filesystem is never left half-encrypted.
                    ULONGLONG transformed = 0;
                    status = TransformVolumeInPlace(v, newKeyCtx, usableLength, TRUE, TRUE, &transformed);
                    if (!NT_SUCCESS(status) && transformed > 0) {
                        ULONGLONG rolledBack = 0;
                        TransformVolumeInPlace(v, newKeyCtx, transformed, FALSE, TRUE, &rolledBack);
                    }
                }
                if (NT_SUCCESS(status)) {
                    // Write dual checksummed v4 tail headers (backup then primary) only after full encryption succeeds
                    status = WriteOnDiskHeaderV4(
                        v,
                        physicalLength,
                        usableLength,
                        SENTRYONE_HDR_FLAG_ENCRYPTED | SENTRYONE_HDR_FLAG_SPARSE,
                        &passwordSlot,
                        NULL
                    );
                    if (!NT_SUCCESS(status)) {
                        // Roll back encryption if header persistence failed
                        ULONGLONG rolledBack = 0;
                        TransformVolumeInPlace(v, newKeyCtx, usableLength, FALSE, TRUE, &rolledBack);
                    }
                }

                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (NT_SUCCESS(status)) {
                    v->CryptoKey = newKeyCtx;
                    newKeyCtx = NULL;
                    v->PhysicalLength = physicalLength;
                    v->UsableLength = usableLength;
                    v->HeaderVersion = SENTRYONE_HEADER_VER;
                    v->KdfIterations = passwordSlot.KdfIterations;
                    RtlZeroMemory(v->KeySalt, sizeof(v->KeySalt));
                    RtlZeroMemory(v->KeyVerifier, sizeof(v->KeyVerifier));
                    RtlCopyMemory(&v->PasswordSlot, &passwordSlot, sizeof(SENTRYONE_KEY_SLOT));
                    RtlZeroMemory(&v->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                    v->HasRecoveryKey = FALSE;
                    v->HasKey = TRUE;
                    v->SparseMode = TRUE;
                    v->HeaderProbed = TRUE;
                    v->State = SentryOneStateProtectedUnlocked;
                }
                v->TransitionInProgress = FALSE;
                KeReleaseSpinLock(&v->StateLock, oldIrql);

                if (newKeyCtx != NULL) {
                    ReleaseCryptoKey(newKeyCtx);
                }
                RtlSecureZeroMemory(vmk, sizeof(vmk));
                RtlSecureZeroMemory(&passwordSlot, sizeof(passwordSlot));
            }
            RtlSecureZeroMemory(passphrase, sizeof(passphrase));
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_UNLOCK_VOLUME: {
        if (inLen < sizeof(SENTRYONE_KEY_REQUEST) || sysBuf == NULL) {
            if (sysBuf != NULL && inLen > 0) {
                RtlSecureZeroMemory(sysBuf, inLen);
            }
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_KEY_REQUEST req = (PSENTRYONE_KEY_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) {
            RtlSecureZeroMemory(sysBuf, inLen);
            status = STATUS_NOT_FOUND;
            break;
        }

        UCHAR passphrase[SENTRYONE_MAX_PASSPHRASE_LEN];
        ULONG passphraseLen = 0;
        PCONTROL_HANDLE_CONTEXT handleCtx = (irpSp->FileObject != NULL)
            ? (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext
            : NULL;
        status = UnmaskAndConsumeSessionPassphrase(handleCtx, req, passphrase, &passphraseLen);
        RtlSecureZeroMemory(sysBuf, inLen);

        if (NT_SUCCESS(status)) {
            ULONG headerVersion = 0;
            ULONG iterations = 0;
            BOOLEAN sparseMode = FALSE;
            UCHAR salt[SENTRYONE_SALT_SIZE] = { 0 };
            UCHAR expectedVerifier[SENTRYONE_KEY_VERIFIER_SIZE] = { 0 };
            SENTRYONE_KEY_SLOT passwordSlot = { 0 };
            BOOLEAN transitionStarted = FALSE;
            KIRQL oldIrql;

            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->State != SentryOneStateProtectedLocked) {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            else if (v->TransitionInProgress) {
                status = STATUS_DEVICE_BUSY;
            }
            else {
                headerVersion = v->HeaderVersion;
                iterations = v->KdfIterations;
                sparseMode = v->SparseMode;
                if (headerVersion == SENTRYONE_HEADER_VER) {
                    RtlCopyMemory(&passwordSlot, &v->PasswordSlot, sizeof(SENTRYONE_KEY_SLOT));
                }
                else {
                    RtlCopyMemory(salt, v->KeySalt, SENTRYONE_SALT_SIZE);
                    RtlCopyMemory(expectedVerifier, v->KeyVerifier, SENTRYONE_KEY_VERIFIER_SIZE);
                }
                v->TransitionInProgress = TRUE;
                transitionStarted = TRUE;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (transitionStarted) {
                UCHAR xtsKey[SENTRYONE_XTS_KEY_SIZE] = { 0 };
                UCHAR candidateVerifier[SENTRYONE_KEY_VERIFIER_SIZE] = { 0 };
                PSENTRYONE_CRYPTO_KEY newKeyCtx = NULL;

                if (headerVersion == SENTRYONE_HEADER_VER) {
                    status = UnwrapVmkWithPassphrase(passphrase, passphraseLen, &passwordSlot, xtsKey);
                }
                else {
                    status = DeriveVolumeKeyAndVerifier(
                        passphrase, passphraseLen,
                        salt, sizeof(salt),
                        iterations,
                        xtsKey, candidateVerifier
                    );
                    if (NT_SUCCESS(status) && !ConstantTimeEqual(candidateVerifier, expectedVerifier, SENTRYONE_KEY_VERIFIER_SIZE)) {
                        status = STATUS_WRONG_PASSWORD;
                    }
                }
                if (NT_SUCCESS(status)) {
                    status = CreateCryptoKeyContext(v->SelfDeviceObject, xtsKey, sparseMode, &newKeyCtx);
                }

                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (NT_SUCCESS(status)) {
                    v->CryptoKey = newKeyCtx;
                    newKeyCtx = NULL;
                    v->HasKey = TRUE;
                    v->State = SentryOneStateProtectedUnlocked;
                }
                v->TransitionInProgress = FALSE;
                KeReleaseSpinLock(&v->StateLock, oldIrql);

                if (newKeyCtx != NULL) {
                    ReleaseCryptoKey(newKeyCtx);
                }
                RtlSecureZeroMemory(salt, sizeof(salt));
                RtlSecureZeroMemory(expectedVerifier, sizeof(expectedVerifier));
                RtlSecureZeroMemory(&passwordSlot, sizeof(passwordSlot));
                RtlSecureZeroMemory(xtsKey, sizeof(xtsKey));
                RtlSecureZeroMemory(candidateVerifier, sizeof(candidateVerifier));
            }
            RtlSecureZeroMemory(passphrase, sizeof(passphrase));
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_UNLOCK_WITH_RECOVERY: {
        if (inLen < sizeof(SENTRYONE_RECOVERY_UNLOCK_REQUEST) || sysBuf == NULL) {
            if (sysBuf != NULL && inLen > 0) {
                RtlSecureZeroMemory(sysBuf, inLen);
            }
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_RECOVERY_UNLOCK_REQUEST req = (PSENTRYONE_RECOVERY_UNLOCK_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) {
            RtlSecureZeroMemory(sysBuf, inLen);
            status = STATUS_NOT_FOUND;
            break;
        }

        UCHAR recoveryKey[SENTRYONE_RECOVERY_KEY_SIZE] = { 0 };
        PCONTROL_HANDLE_CONTEXT handleCtx = (irpSp->FileObject != NULL)
            ? (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext
            : NULL;
        status = UnmaskAndConsumeSessionRecoveryKey(handleCtx, req->SessionId, req->MaskedRecoveryKey, recoveryKey);
        RtlSecureZeroMemory(sysBuf, inLen);

        if (NT_SUCCESS(status)) {
            SENTRYONE_KEY_SLOT recoverySlot = { 0 };
            BOOLEAN sparseMode = FALSE;
            BOOLEAN transitionStarted = FALSE;
            KIRQL oldIrql;

            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->State != SentryOneStateProtectedLocked) {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            else if (v->TransitionInProgress) {
                status = STATUS_DEVICE_BUSY;
            }
            else if (v->HeaderVersion != SENTRYONE_HEADER_VER || !v->HasRecoveryKey) {
                status = STATUS_NOT_SUPPORTED;
            }
            else {
                sparseMode = v->SparseMode;
                RtlCopyMemory(&recoverySlot, &v->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                v->TransitionInProgress = TRUE;
                transitionStarted = TRUE;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (transitionStarted) {
                UCHAR xtsKey[SENTRYONE_XTS_KEY_SIZE] = { 0 };
                PSENTRYONE_CRYPTO_KEY newKeyCtx = NULL;

                status = UnwrapVmkWithRecoveryKey(recoveryKey, &recoverySlot, xtsKey);
                if (NT_SUCCESS(status)) {
                    status = CreateCryptoKeyContext(v->SelfDeviceObject, xtsKey, sparseMode, &newKeyCtx);
                }

                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (NT_SUCCESS(status)) {
                    v->CryptoKey = newKeyCtx;
                    newKeyCtx = NULL;
                    v->HasKey = TRUE;
                    v->State = SentryOneStateProtectedUnlocked;
                }
                v->TransitionInProgress = FALSE;
                KeReleaseSpinLock(&v->StateLock, oldIrql);

                if (newKeyCtx != NULL) {
                    ReleaseCryptoKey(newKeyCtx);
                }
                RtlSecureZeroMemory(&recoverySlot, sizeof(recoverySlot));
                RtlSecureZeroMemory(xtsKey, sizeof(xtsKey));
            }
            RtlSecureZeroMemory(recoveryKey, sizeof(recoveryKey));
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_RESET_PASSPHRASE: {
        if (inLen < sizeof(SENTRYONE_KEY_REQUEST) || sysBuf == NULL) {
            if (sysBuf != NULL && inLen > 0) {
                RtlSecureZeroMemory(sysBuf, inLen);
            }
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_KEY_REQUEST req = (PSENTRYONE_KEY_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) {
            RtlSecureZeroMemory(sysBuf, inLen);
            status = STATUS_NOT_FOUND;
            break;
        }

        UCHAR newPassphrase[SENTRYONE_MAX_PASSPHRASE_LEN] = { 0 };
        ULONG newPassphraseLen = 0;
        PCONTROL_HANDLE_CONTEXT handleCtx = (irpSp->FileObject != NULL)
            ? (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext
            : NULL;
        status = UnmaskAndConsumeSessionPassphrase(handleCtx, req, newPassphrase, &newPassphraseLen);
        RtlSecureZeroMemory(sysBuf, inLen);

        if (NT_SUCCESS(status)) {
            PSENTRYONE_CRYPTO_KEY activeKey = NULL;
            ULONGLONG physicalLength = 0;
            ULONGLONG usableLength = 0;
            BOOLEAN sparseMode = FALSE;
            BOOLEAN hasRecovery = FALSE;
            SENTRYONE_KEY_SLOT recoverySlot = { 0 };
            BOOLEAN transitionStarted = FALSE;
            KIRQL oldIrql;

            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->State != SentryOneStateProtectedUnlocked) {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            else if (v->TransitionInProgress) {
                status = STATUS_DEVICE_BUSY;
            }
            else if (v->HeaderVersion != SENTRYONE_HEADER_VER || v->CryptoKey == NULL || !v->HasKey) {
                status = STATUS_NOT_SUPPORTED;
            }
            else {
                activeKey = v->CryptoKey;
                ReferenceCryptoKey(activeKey);
                physicalLength = v->PhysicalLength;
                usableLength = v->UsableLength;
                sparseMode = v->SparseMode;
                hasRecovery = v->HasRecoveryKey;
                if (hasRecovery) {
                    RtlCopyMemory(&recoverySlot, &v->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                }
                v->TransitionInProgress = TRUE;
                transitionStarted = TRUE;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (transitionStarted) {
                SENTRYONE_KEY_SLOT newPasswordSlot = { 0 };
                status = WrapVmkWithPassphrase(
                    newPassphrase,
                    newPassphraseLen,
                    SENTRYONE_PBKDF2_ITERATIONS,
                    activeKey->RawXtsKey,
                    &newPasswordSlot
                );
                if (NT_SUCCESS(status)) {
                    status = WriteOnDiskHeaderV4(
                        v,
                        physicalLength,
                        usableLength,
                        SENTRYONE_HDR_FLAG_ENCRYPTED | (sparseMode ? SENTRYONE_HDR_FLAG_SPARSE : 0),
                        &newPasswordSlot,
                        hasRecovery ? &recoverySlot : NULL
                    );
                }

                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (NT_SUCCESS(status)) {
                    v->KdfIterations = newPasswordSlot.KdfIterations;
                    RtlCopyMemory(&v->PasswordSlot, &newPasswordSlot, sizeof(SENTRYONE_KEY_SLOT));
                }
                v->TransitionInProgress = FALSE;
                KeReleaseSpinLock(&v->StateLock, oldIrql);

                ReleaseCryptoKey(activeKey);
                RtlSecureZeroMemory(&newPasswordSlot, sizeof(newPasswordSlot));
                RtlSecureZeroMemory(&recoverySlot, sizeof(recoverySlot));
            }
            RtlSecureZeroMemory(newPassphrase, sizeof(newPassphrase));
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_LOCK_VOLUME: {
        if (inLen < sizeof(SENTRYONE_VOLUME_OP_REQUEST) || sysBuf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_VOLUME_OP_REQUEST req = (PSENTRYONE_VOLUME_OP_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) { status = STATUS_NOT_FOUND; break; }

        if (IsSystemDriveVolume(v)) {
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            status = STATUS_ACCESS_DENIED;
            break;
        }

        PSENTRYONE_CRYPTO_KEY oldKey = NULL;
        KIRQL oldIrql;
        KeAcquireSpinLock(&v->StateLock, &oldIrql);
        if (v->State != SentryOneStateProtectedUnlocked) {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else if (v->TransitionInProgress) {
            status = STATUS_DEVICE_BUSY;
        }
        else {
            oldKey = v->CryptoKey;
            v->CryptoKey = NULL;
            v->HasKey = FALSE;
            v->State = SentryOneStateProtectedLocked;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&v->StateLock, oldIrql);

        if (oldKey != NULL) {
            ReleaseCryptoKey(oldKey);
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_UNPROTECT_VOLUME: {
        if (inLen < sizeof(SENTRYONE_VOLUME_OP_REQUEST) || sysBuf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        PSENTRYONE_VOLUME_OP_REQUEST req = (PSENTRYONE_VOLUME_OP_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) { status = STATUS_NOT_FOUND; break; }

        KIRQL oldIrql;
        BOOLEAN transitionStarted = FALSE;
        PSENTRYONE_CRYPTO_KEY activeKey = NULL;
        ULONGLONG physicalLength = 0;
        ULONGLONG usableLength = 0;

        // Validate state and claim exclusive transition ownership BEFORE decrypting volume
        KeAcquireSpinLock(&v->StateLock, &oldIrql);
        if (v->State != SentryOneStateProtectedUnlocked) {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else if (v->TransitionInProgress) {
            status = STATUS_DEVICE_BUSY;
        }
        else if (v->CryptoKey == NULL || !v->HasKey) {
            status = STATUS_ACCESS_DENIED;
        }
        else {
            v->TransitionInProgress = TRUE;
            activeKey = v->CryptoKey;
            ReferenceCryptoKey(activeKey);
            physicalLength = v->PhysicalLength;
            usableLength = v->UsableLength;
            transitionStarted = TRUE;
        }
        KeReleaseSpinLock(&v->StateLock, oldIrql);

        if (transitionStarted) {
            if (physicalLength < SENTRYONE_MIN_VOLUME_SIZE) {
                status = SyncQueryLowerVolumeLength(v->LowerDeviceObject, &physicalLength);
            }
            else {
                status = STATUS_SUCCESS;
            }

            if (NT_SUCCESS(status) && usableLength == 0) {
                ULONGLONG backupOffset = 0;
                ULONGLONG primaryOffset = 0;
                ComputeTailLayout(physicalLength, &usableLength, &backupOffset, &primaryOffset);
            }

            // Decrypt [0, usableLength) in-place first; roll back to ciphertext on failure
            if (NT_SUCCESS(status)) {
                ULONGLONG transformed = 0;
                status = TransformVolumeInPlace(v, activeKey, usableLength, FALSE, activeKey->SparseMode, &transformed);
                if (!NT_SUCCESS(status) && transformed > 0) {
                    ULONGLONG rolledBack = 0;
                    TransformVolumeInPlace(v, activeKey, transformed, TRUE, activeKey->SparseMode, &rolledBack);
                }
            }

            // Wipe both tail headers once plaintext is safely restored
            if (NT_SUCCESS(status)) {
                status = WriteOnDiskHeader(v, FALSE, physicalLength, 0, 0, 0, NULL, NULL);
                if (!NT_SUCCESS(status)) {
                    ULONGLONG rolledBack = 0;
                    TransformVolumeInPlace(v, activeKey, usableLength, TRUE, activeKey->SparseMode, &rolledBack);
                }
            }

            ReleaseCryptoKey(activeKey);

            PSENTRYONE_CRYPTO_KEY oldKey = NULL;
            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (NT_SUCCESS(status)) {
                oldKey = v->CryptoKey;
                v->CryptoKey = NULL;
                v->HasKey = FALSE;
                v->SparseMode = FALSE;
                v->HeaderVersion = 0;
                v->HasRecoveryKey = FALSE;
                v->KdfIterations = 0;
                v->UsableLength = 0;
                RtlSecureZeroMemory(v->KeySalt, sizeof(v->KeySalt));
                RtlSecureZeroMemory(v->KeyVerifier, sizeof(v->KeyVerifier));
                RtlSecureZeroMemory(&v->PasswordSlot, sizeof(v->PasswordSlot));
                RtlSecureZeroMemory(&v->RecoverySlot, sizeof(v->RecoverySlot));
                v->State = SentryOneStateUnprotected;
            }
            v->TransitionInProgress = FALSE;
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (oldKey != NULL) {
                ReleaseCryptoKey(oldKey);
            }
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_BEGIN_TRANSFORM: {
        if (inLen < sizeof(SENTRYONE_TRANSFORM_BEGIN_REQUEST) ||
            outLen < sizeof(SENTRYONE_TRANSFORM_BEGIN_RESPONSE) ||
            sysBuf == NULL) {
            if (sysBuf != NULL && inLen > 0) {
                RtlSecureZeroMemory(sysBuf, inLen);
            }
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        SENTRYONE_TRANSFORM_BEGIN_REQUEST reqCopy;
        RtlCopyMemory(&reqCopy, sysBuf, sizeof(reqCopy));
        RtlSecureZeroMemory(sysBuf, inLen);

        if (irpSp->FileObject == NULL) {
            RtlSecureZeroMemory(&reqCopy, sizeof(reqCopy));
            status = STATUS_INVALID_HANDLE;
            break;
        }

        PVOLUME_FILTER_EXTENSION v = FindVolumeById(reqCopy.VolumeId, Irp);
        if (!v) {
            RtlSecureZeroMemory(&reqCopy, sizeof(reqCopy));
            status = STATUS_NOT_FOUND;
            break;
        }

        UCHAR passphrase[SENTRYONE_MAX_PASSPHRASE_LEN] = { 0 };
        ULONG passphraseLen = 0;
        UCHAR recoveryKey[SENTRYONE_RECOVERY_KEY_SIZE] = { 0 };
        BOOLEAN isProtectReq = reqCopy.IsProtect;
        BOOLEAN hasRecoveryKey = reqCopy.HasRecoveryKey ? TRUE : FALSE;
        status = STATUS_SUCCESS;

        if (isProtectReq) {
            PCONTROL_HANDLE_CONTEXT handleCtx = (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext;
            if (handleCtx == NULL) {
                status = STATUS_INVALID_HANDLE;
            }
            else if (reqCopy.PassphraseLength == 0 || reqCopy.PassphraseLength > SENTRYONE_MAX_PASSPHRASE_LEN) {
                status = STATUS_INVALID_PARAMETER;
            }
            else {
                KIRQL nonceIrql;
                status = STATUS_ACCESS_DENIED;
                KeAcquireSpinLock(&handleCtx->Lock, &nonceIrql);
                if (handleCtx->NonceValid && reqCopy.SessionId != 0 && reqCopy.SessionId == handleCtx->SessionId) {
                    for (ULONG i = 0; i < reqCopy.PassphraseLength; i++) {
                        passphrase[i] = reqCopy.MaskedPassphrase[i] ^ handleCtx->Nonce[i];
                    }
                    passphraseLen = reqCopy.PassphraseLength;
                    if (hasRecoveryKey) {
                        for (ULONG i = 0; i < SENTRYONE_RECOVERY_KEY_SIZE; i++) {
                            recoveryKey[i] = reqCopy.MaskedRecoveryKey[i] ^ handleCtx->RecoveryNonce[i];
                        }
                    }
                    RtlSecureZeroMemory(handleCtx->Nonce, sizeof(handleCtx->Nonce));
                    RtlSecureZeroMemory(handleCtx->RecoveryNonce, sizeof(handleCtx->RecoveryNonce));
                    handleCtx->NonceValid = FALSE;
                    status = STATUS_SUCCESS;
                }
                KeReleaseSpinLock(&handleCtx->Lock, nonceIrql);
            }

            if (NT_SUCCESS(status) && IsSystemDriveVolume(v)) {
                status = STATUS_ACCESS_DENIED;
            }
        }
        RtlSecureZeroMemory(&reqCopy, sizeof(reqCopy));

        if (NT_SUCCESS(status)) {
            KIRQL oldIrql;
            BOOLEAN claimed = FALSE;
            PSENTRYONE_CRYPTO_KEY activeKey = NULL;
            ULONGLONG physicalLength = 0;
            ULONGLONG usableLength = 0;
            BOOLEAN sparseMode = TRUE;

            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (v->TransitionInProgress || v->TransformActive) {
                status = STATUS_DEVICE_BUSY;
            }
            else if (isProtectReq) {
                if (v->State != SentryOneStateUnprotected) {
                    status = STATUS_INVALID_DEVICE_STATE;
                }
                else {
                    v->TransitionInProgress = TRUE;
                    v->TransformActive = TRUE;
                    v->TransformIsProtect = TRUE;
                    v->TransformSparseMode = TRUE;
                    v->TransformHasRecoveryKey = hasRecoveryKey;
                    v->TransformOwner = irpSp->FileObject;
                    claimed = TRUE;
                }
            }
            else {
                if (v->State != SentryOneStateProtectedUnlocked) {
                    status = STATUS_INVALID_DEVICE_STATE;
                }
                else if (v->CryptoKey == NULL || !v->HasKey) {
                    status = STATUS_ACCESS_DENIED;
                }
                else {
                    activeKey = v->CryptoKey;
                    ReferenceCryptoKey(activeKey);
                    physicalLength = v->PhysicalLength;
                    usableLength = v->UsableLength;
                    sparseMode = v->SparseMode;
                    v->TransitionInProgress = TRUE;
                    v->TransformActive = TRUE;
                    v->TransformIsProtect = FALSE;
                    v->TransformSparseMode = sparseMode;
                    v->TransformHasRecoveryKey = FALSE;
                    v->TransformOwner = irpSp->FileObject;
                    claimed = TRUE;
                }
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (claimed) {
                UCHAR vmk[SENTRYONE_XTS_KEY_SIZE] = { 0 };
                SENTRYONE_KEY_SLOT passwordSlot = { 0 };
                SENTRYONE_KEY_SLOT recoverySlot = { 0 };
                PSENTRYONE_CRYPTO_KEY sessionKey = NULL;
                BOOLEAN isProtect = (activeKey == NULL);

                if (isProtect) {
                    status = SyncQueryLowerVolumeLength(v->LowerDeviceObject, &physicalLength);
                    if (NT_SUCCESS(status) && physicalLength < SENTRYONE_MIN_VOLUME_SIZE) {
                        status = STATUS_INVALID_DEVICE_STATE;
                    }
                    if (NT_SUCCESS(status)) {
                        ULONGLONG backupOffset = 0;
                        ULONGLONG primaryOffset = 0;
                        ComputeTailLayout(physicalLength, &usableLength, &backupOffset, &primaryOffset);
                        status = GenerateRandomBytes(vmk, sizeof(vmk));
                    }
                    if (NT_SUCCESS(status)) {
                        status = WrapVmkWithPassphrase(
                            passphrase, passphraseLen,
                            SENTRYONE_PBKDF2_ITERATIONS,
                            vmk,
                            &passwordSlot
                        );
                    }
                    if (NT_SUCCESS(status) && hasRecoveryKey) {
                        status = WrapVmkWithRecoveryKey(recoveryKey, vmk, &recoverySlot);
                    }
                    if (NT_SUCCESS(status)) {
                        status = CreateCryptoKeyContext(v->SelfDeviceObject, vmk, TRUE, &sessionKey);
                    }
                    sparseMode = TRUE;
                }
                else {
                    if (physicalLength < SENTRYONE_MIN_VOLUME_SIZE) {
                        status = SyncQueryLowerVolumeLength(v->LowerDeviceObject, &physicalLength);
                    }
                    else {
                        status = STATUS_SUCCESS;
                    }
                    if (NT_SUCCESS(status) && usableLength == 0) {
                        ULONGLONG backupOffset = 0;
                        ULONGLONG primaryOffset = 0;
                        ComputeTailLayout(physicalLength, &usableLength, &backupOffset, &primaryOffset);
                    }
                    sessionKey = activeKey;
                    activeKey = NULL;
                }

                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (NT_SUCCESS(status)) {
                    v->TransformKey = sessionKey;
                    sessionKey = NULL;
                    v->TransformPhysicalLength = physicalLength;
                    v->TransformUsableLength = usableLength;
                    v->TransformSparseMode = sparseMode;
                    if (isProtect) {
                        v->TransformKdfIterations = passwordSlot.KdfIterations;
                        v->TransformHasRecoveryKey = hasRecoveryKey;
                        RtlCopyMemory(&v->TransformPasswordSlot, &passwordSlot, sizeof(SENTRYONE_KEY_SLOT));
                        if (hasRecoveryKey) {
                            RtlCopyMemory(&v->TransformRecoverySlot, &recoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                        }
                        else {
                            RtlZeroMemory(&v->TransformRecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                        }
                    }
                }
                else {
                    v->TransformActive = FALSE;
                    v->TransformOwner = NULL;
                    v->TransformKey = NULL;
                    v->TransformPhysicalLength = 0;
                    v->TransformUsableLength = 0;
                    v->TransformKdfIterations = 0;
                    v->TransformHasRecoveryKey = FALSE;
                    RtlSecureZeroMemory(v->TransformSalt, sizeof(v->TransformSalt));
                    RtlSecureZeroMemory(v->TransformVerifier, sizeof(v->TransformVerifier));
                    RtlSecureZeroMemory(&v->TransformPasswordSlot, sizeof(v->TransformPasswordSlot));
                    RtlSecureZeroMemory(&v->TransformRecoverySlot, sizeof(v->TransformRecoverySlot));
                    v->TransitionInProgress = FALSE;
                }
                KeReleaseSpinLock(&v->StateLock, oldIrql);

                if (sessionKey != NULL) {
                    ReleaseCryptoKey(sessionKey);
                }
                if (activeKey != NULL) {
                    ReleaseCryptoKey(activeKey);
                }
                RtlSecureZeroMemory(vmk, sizeof(vmk));
                RtlSecureZeroMemory(&passwordSlot, sizeof(passwordSlot));
                RtlSecureZeroMemory(&recoverySlot, sizeof(recoverySlot));

                if (NT_SUCCESS(status)) {
                    PSENTRYONE_TRANSFORM_BEGIN_RESPONSE resp = (PSENTRYONE_TRANSFORM_BEGIN_RESPONSE)sysBuf;
                    RtlZeroMemory(resp, sizeof(*resp));
                    resp->PhysicalLength = physicalLength;
                    resp->UsableLength = usableLength;
                    resp->HeaderSize = SENTRYONE_HEADER_SIZE;
                    resp->ReservedTail = SENTRYONE_RESERVED_TAIL;
                    resp->SparseMode = sparseMode;
                    info = sizeof(*resp);
                }
            }
        }

        RtlSecureZeroMemory(passphrase, sizeof(passphrase));
        RtlSecureZeroMemory(recoveryKey, sizeof(recoveryKey));
        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_TRANSFORM_RANGE: {
        if (inLen < sizeof(SENTRYONE_TRANSFORM_RANGE_REQUEST) ||
            outLen < sizeof(SENTRYONE_TRANSFORM_RANGE_RESPONSE) ||
            sysBuf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        SENTRYONE_TRANSFORM_RANGE_REQUEST req;
        RtlCopyMemory(&req, sysBuf, sizeof(req));

        if (req.Length == 0 || req.Length > SENTRYONE_MAX_TRANSFORM_RANGE ||
            (req.Offset % SENTRYONE_SECTOR_SIZE) != 0 ||
            (req.Length % SENTRYONE_SECTOR_SIZE) != 0) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req.VolumeId, Irp);
        if (!v) {
            status = STATUS_NOT_FOUND;
            break;
        }

        PSENTRYONE_CRYPTO_KEY keyCtx = NULL;
        ULONGLONG usableLength = 0;
        BOOLEAN skipZeros = TRUE;
        KIRQL oldIrql;

        KeAcquireSpinLock(&v->StateLock, &oldIrql);
        if (!v->TransformActive || !v->TransitionInProgress || v->TransformKey == NULL) {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else if (v->TransformOwner != irpSp->FileObject) {
            status = STATUS_ACCESS_DENIED;
        }
        else {
            usableLength = v->TransformUsableLength;
            skipZeros = v->TransformSparseMode;
            if (req.Offset > usableLength || req.Length > usableLength - req.Offset) {
                status = STATUS_INVALID_PARAMETER;
            }
            else {
                keyCtx = v->TransformKey;
                ReferenceCryptoKey(keyCtx);
                status = STATUS_SUCCESS;
            }
        }
        KeReleaseSpinLock(&v->StateLock, oldIrql);

        if (NT_SUCCESS(status)) {
            ULONGLONG bytesRead = 0;
            ULONGLONG bytesWritten = 0;
            status = TransformRangeInPlace(
                v,
                keyCtx,
                req.Offset,
                req.Length,
                req.Encrypt,
                skipZeros,
                &bytesRead,
                &bytesWritten
            );
            ReleaseCryptoKey(keyCtx);

            if (NT_SUCCESS(status)) {
                PSENTRYONE_TRANSFORM_RANGE_RESPONSE resp = (PSENTRYONE_TRANSFORM_RANGE_RESPONSE)sysBuf;
                resp->BytesRead = bytesRead;
                resp->BytesWritten = bytesWritten;
                info = sizeof(*resp);
            }
        }

        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }

    case IOCTL_SENTRYONE_END_TRANSFORM: {
        if (inLen < sizeof(SENTRYONE_TRANSFORM_END_REQUEST) || sysBuf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        PSENTRYONE_TRANSFORM_END_REQUEST req = (PSENTRYONE_TRANSFORM_END_REQUEST)sysBuf;
        PVOLUME_FILTER_EXTENSION v = FindVolumeById(req->VolumeId, Irp);
        if (!v) {
            status = STATUS_NOT_FOUND;
            break;
        }

        BOOLEAN isProtect = FALSE;
        BOOLEAN sparseMode = FALSE;
        BOOLEAN hasRecoveryKey = FALSE;
        ULONGLONG physicalLength = 0;
        ULONGLONG usableLength = 0;
        ULONG iterations = 0;
        UCHAR salt[SENTRYONE_SALT_SIZE] = { 0 };
        UCHAR verifier[SENTRYONE_KEY_VERIFIER_SIZE] = { 0 };
        SENTRYONE_KEY_SLOT passwordSlot = { 0 };
        SENTRYONE_KEY_SLOT recoverySlot = { 0 };
        PSENTRYONE_CRYPTO_KEY transformKey = NULL;
        KIRQL oldIrql;

        KeAcquireSpinLock(&v->StateLock, &oldIrql);
        if (!v->TransformActive || !v->TransitionInProgress) {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else if (v->TransformOwner != irpSp->FileObject) {
            status = STATUS_ACCESS_DENIED;
        }
        else {
            isProtect = v->TransformIsProtect;
            sparseMode = v->TransformSparseMode;
            hasRecoveryKey = v->TransformHasRecoveryKey;
            physicalLength = v->TransformPhysicalLength;
            usableLength = v->TransformUsableLength;
            iterations = v->TransformKdfIterations;
            RtlCopyMemory(salt, v->TransformSalt, SENTRYONE_SALT_SIZE);
            RtlCopyMemory(verifier, v->TransformVerifier, SENTRYONE_KEY_VERIFIER_SIZE);
            RtlCopyMemory(&passwordSlot, &v->TransformPasswordSlot, sizeof(SENTRYONE_KEY_SLOT));
            RtlCopyMemory(&recoverySlot, &v->TransformRecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
            if (!req->Commit) {
                transformKey = v->TransformKey;
                v->TransformKey = NULL;
                v->TransformActive = FALSE;
                v->TransformOwner = NULL;
                v->TransformPhysicalLength = 0;
                v->TransformUsableLength = 0;
                v->TransformKdfIterations = 0;
                v->TransformHasRecoveryKey = FALSE;
                RtlSecureZeroMemory(v->TransformSalt, sizeof(v->TransformSalt));
                RtlSecureZeroMemory(v->TransformVerifier, sizeof(v->TransformVerifier));
                RtlSecureZeroMemory(&v->TransformPasswordSlot, sizeof(v->TransformPasswordSlot));
                RtlSecureZeroMemory(&v->TransformRecoverySlot, sizeof(v->TransformRecoverySlot));
                v->TransitionInProgress = FALSE;
            }
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&v->StateLock, oldIrql);

        if (NT_SUCCESS(status)) {
            if (!req->Commit) {
                if (transformKey != NULL) {
                    ReleaseCryptoKey(transformKey);
                }
            }
            else {
                // Commit: write (Protect) or wipe (Unprotect) dual checksummed tail headers.
                // If header I/O fails, keep the session active so user-mode can roll back and abort.
                if (isProtect) {
                    status = WriteOnDiskHeaderV4(
                        v,
                        physicalLength,
                        usableLength,
                        SENTRYONE_HDR_FLAG_ENCRYPTED | (sparseMode ? SENTRYONE_HDR_FLAG_SPARSE : 0),
                        &passwordSlot,
                        hasRecoveryKey ? &recoverySlot : NULL
                    );
                }
                else {
                    status = WriteOnDiskHeader(v, FALSE, physicalLength, 0, 0, 0, NULL, NULL);
                }

                if (NT_SUCCESS(status)) {
                    PSENTRYONE_CRYPTO_KEY keyToRelease = NULL;
                    PSENTRYONE_CRYPTO_KEY transformKeyToRelease = NULL;
                    KeAcquireSpinLock(&v->StateLock, &oldIrql);
                    if (isProtect) {
                        v->CryptoKey = v->TransformKey;
                        v->TransformKey = NULL;
                        v->PhysicalLength = physicalLength;
                        v->UsableLength = usableLength;
                        v->HeaderVersion = SENTRYONE_HEADER_VER;
                        v->KdfIterations = passwordSlot.KdfIterations;
                        RtlZeroMemory(v->KeySalt, sizeof(v->KeySalt));
                        RtlZeroMemory(v->KeyVerifier, sizeof(v->KeyVerifier));
                        RtlCopyMemory(&v->PasswordSlot, &passwordSlot, sizeof(SENTRYONE_KEY_SLOT));
                        if (hasRecoveryKey) {
                            RtlCopyMemory(&v->RecoverySlot, &recoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                            v->HasRecoveryKey = TRUE;
                        }
                        else {
                            RtlZeroMemory(&v->RecoverySlot, sizeof(SENTRYONE_KEY_SLOT));
                            v->HasRecoveryKey = FALSE;
                        }
                        v->HasKey = TRUE;
                        v->SparseMode = sparseMode;
                        v->HeaderProbed = TRUE;
                        v->State = SentryOneStateProtectedUnlocked;
                    }
                    else {
                        keyToRelease = v->CryptoKey;
                        v->CryptoKey = NULL;
                        transformKeyToRelease = v->TransformKey;
                        v->TransformKey = NULL;
                        v->HasKey = FALSE;
                        v->SparseMode = FALSE;
                        v->HeaderVersion = 0;
                        v->HasRecoveryKey = FALSE;
                        v->KdfIterations = 0;
                        v->UsableLength = 0;
                        RtlSecureZeroMemory(v->KeySalt, sizeof(v->KeySalt));
                        RtlSecureZeroMemory(v->KeyVerifier, sizeof(v->KeyVerifier));
                        RtlSecureZeroMemory(&v->PasswordSlot, sizeof(v->PasswordSlot));
                        RtlSecureZeroMemory(&v->RecoverySlot, sizeof(v->RecoverySlot));
                        v->State = SentryOneStateUnprotected;
                    }
                    v->TransformActive = FALSE;
                    v->TransformOwner = NULL;
                    v->TransformPhysicalLength = 0;
                    v->TransformUsableLength = 0;
                    v->TransformKdfIterations = 0;
                    v->TransformHasRecoveryKey = FALSE;
                    RtlSecureZeroMemory(v->TransformSalt, sizeof(v->TransformSalt));
                    RtlSecureZeroMemory(v->TransformVerifier, sizeof(v->TransformVerifier));
                    RtlSecureZeroMemory(&v->TransformPasswordSlot, sizeof(v->TransformPasswordSlot));
                    RtlSecureZeroMemory(&v->TransformRecoverySlot, sizeof(v->TransformRecoverySlot));
                    v->TransitionInProgress = FALSE;
                    KeReleaseSpinLock(&v->StateLock, oldIrql);

                    if (transformKeyToRelease != NULL) {
                        ReleaseCryptoKey(transformKeyToRelease);
                    }
                    if (keyToRelease != NULL) {
                        ReleaseCryptoKey(keyToRelease);
                    }
                }
            }
        }

        RtlSecureZeroMemory(salt, sizeof(salt));
        RtlSecureZeroMemory(verifier, sizeof(verifier));
        RtlSecureZeroMemory(&passwordSlot, sizeof(passwordSlot));
        RtlSecureZeroMemory(&recoverySlot, sizeof(recoverySlot));
        IoReleaseRemoveLock(&v->RemoveLock, Irp);
        break;
    }
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

NTSTATUS DispatchPassThrough(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ext = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (ext->Type == DevTypeControl) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    NTSTATUS lockStatus = IoAcquireRemoveLock(&volExt->RemoveLock, Irp);
    if (!NT_SUCCESS(lockStatus)) {
        Irp->IoStatus.Status = lockStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return lockStatus;
    }
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, RemoveLockCompletionRoutine, NULL, TRUE, TRUE, TRUE);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}

NTSTATUS DispatchCreateClose(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PCONTROL_DEVICE_EXTENSION ext = (PCONTROL_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    if (ext->Type == DevTypeControl) {
        PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
        NTSTATUS ctrlStatus = STATUS_SUCCESS;

        if (irpSp->MajorFunction == IRP_MJ_CREATE) {
            if (irpSp->FileObject != NULL) {
                PCONTROL_HANDLE_CONTEXT handleCtx = (PCONTROL_HANDLE_CONTEXT)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED,
                    sizeof(CONTROL_HANDLE_CONTEXT),
                    SENTRYONE_POOL_TAG
                );
                if (handleCtx == NULL) {
                    ctrlStatus = STATUS_INSUFFICIENT_RESOURCES;
                }
                else {
                    KeInitializeSpinLock(&handleCtx->Lock);
                    irpSp->FileObject->FsContext = handleCtx;
                }
            }
        }
        else if (irpSp->MajorFunction == IRP_MJ_CLOSE) {
            if (irpSp->FileObject != NULL) {
                // Release any abandoned transform session owned by this closing handle
                PFILE_OBJECT closingFo = irpSp->FileObject;
                PSENTRYONE_CRYPTO_KEY orphanedKeys[SENTRYONE_MAX_VOLUMES] = { 0 };
                ULONG orphanCount = 0;
                KIRQL listIrql;
                KeAcquireSpinLock(&g_VolumeListLock, &listIrql);
                for (PLIST_ENTRY e = g_VolumeList.Flink; e != &g_VolumeList; e = e->Flink) {
                    PVOLUME_FILTER_EXTENSION v = CONTAINING_RECORD(e, VOLUME_FILTER_EXTENSION, ListEntry);
                    KIRQL stIrql;
                    KeAcquireSpinLock(&v->StateLock, &stIrql);
                    if (v->TransformActive && v->TransformOwner == closingFo) {
                        if (v->TransformKey != NULL && orphanCount < SENTRYONE_MAX_VOLUMES) {
                            orphanedKeys[orphanCount++] = v->TransformKey;
                        }
                        v->TransformKey = NULL;
                        v->TransformActive = FALSE;
                        v->TransformOwner = NULL;
                        v->TransformPhysicalLength = 0;
                        v->TransformUsableLength = 0;
                        v->TransformKdfIterations = 0;
                        v->TransformHasRecoveryKey = FALSE;
                        RtlSecureZeroMemory(v->TransformSalt, sizeof(v->TransformSalt));
                        RtlSecureZeroMemory(v->TransformVerifier, sizeof(v->TransformVerifier));
                        RtlSecureZeroMemory(&v->TransformPasswordSlot, sizeof(v->TransformPasswordSlot));
                        RtlSecureZeroMemory(&v->TransformRecoverySlot, sizeof(v->TransformRecoverySlot));
                        v->TransitionInProgress = FALSE;
                    }
                    KeReleaseSpinLock(&v->StateLock, stIrql);
                }
                KeReleaseSpinLock(&g_VolumeListLock, listIrql);
                for (ULONG i = 0; i < orphanCount; i++) {
                    ReleaseCryptoKey(orphanedKeys[i]);
                }

                if (irpSp->FileObject->FsContext != NULL) {
                    PCONTROL_HANDLE_CONTEXT handleCtx = (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext;
                    irpSp->FileObject->FsContext = NULL;
                    RtlSecureZeroMemory(handleCtx->Nonce, sizeof(handleCtx->Nonce));
                    RtlSecureZeroMemory(handleCtx->RecoveryNonce, sizeof(handleCtx->RecoveryNonce));
                    ExFreePoolWithTag(handleCtx, SENTRYONE_POOL_TAG);
                }
            }
        }

        Irp->IoStatus.Status = ctrlStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return ctrlStatus;
    }
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    NTSTATUS lockStatus = IoAcquireRemoveLock(&volExt->RemoveLock, Irp);
    if (!NT_SUCCESS(lockStatus)) {
        Irp->IoStatus.Status = lockStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return lockStatus;
    }
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, RemoveLockCompletionRoutine, NULL, TRUE, TRUE, TRUE);
    return IoCallDriver(volExt->LowerDeviceObject, Irp);
}

NTSTATUS RemoveLockCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(Context);
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

NTSTATUS VolumeLengthCompletionRoutine(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(Context);
    PVOLUME_FILTER_EXTENSION volExt = (PVOLUME_FILTER_EXTENSION)DeviceObject->DeviceExtension;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    if (NT_SUCCESS(Irp->IoStatus.Status) && Irp->AssociatedIrp.SystemBuffer != NULL) {
        PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
        ULONG ioctl = irpSp->Parameters.DeviceIoControl.IoControlCode;
        ULONG_PTR info = Irp->IoStatus.Information;

        KIRQL oldIrql;
        ULONGLONG usableLen = 0;
        KeAcquireSpinLock(&volExt->StateLock, &oldIrql);
        usableLen = volExt->UsableLength;
        KeReleaseSpinLock(&volExt->StateLock, oldIrql);

        if (ioctl == IOCTL_DISK_GET_LENGTH_INFO && info >= sizeof(GET_LENGTH_INFORMATION)) {
            PGET_LENGTH_INFORMATION lenInfo = (PGET_LENGTH_INFORMATION)Irp->AssociatedIrp.SystemBuffer;
            if (usableLen > 0 && (ULONGLONG)lenInfo->Length.QuadPart > usableLen) {
                lenInfo->Length.QuadPart = (LONGLONG)usableLen;
            }
            else if (lenInfo->Length.QuadPart > SENTRYONE_RESERVED_TAIL) {
                lenInfo->Length.QuadPart -= SENTRYONE_RESERVED_TAIL;
            }
        }
        else if (ioctl == IOCTL_DISK_GET_PARTITION_INFO_EX && info >= sizeof(PARTITION_INFORMATION_EX)) {
            PPARTITION_INFORMATION_EX partInfo = (PPARTITION_INFORMATION_EX)Irp->AssociatedIrp.SystemBuffer;
            if (usableLen > 0 && (ULONGLONG)partInfo->PartitionLength.QuadPart > usableLen) {
                partInfo->PartitionLength.QuadPart = (LONGLONG)usableLen;
            }
            else if (partInfo->PartitionLength.QuadPart > SENTRYONE_RESERVED_TAIL) {
                partInfo->PartitionLength.QuadPart -= SENTRYONE_RESERVED_TAIL;
            }
        }
        else if (ioctl == IOCTL_DISK_GET_PARTITION_INFO && info >= sizeof(PARTITION_INFORMATION)) {
            PPARTITION_INFORMATION partInfo = (PPARTITION_INFORMATION)Irp->AssociatedIrp.SystemBuffer;
            if (usableLen > 0 && (ULONGLONG)partInfo->PartitionLength.QuadPart > usableLen) {
                partInfo->PartitionLength.QuadPart = (LONGLONG)usableLen;
            }
            else if (partInfo->PartitionLength.QuadPart > SENTRYONE_RESERVED_TAIL) {
                partInfo->PartitionLength.QuadPart -= SENTRYONE_RESERVED_TAIL;
            }
        }
        else if (ioctl == IOCTL_DISK_GET_DRIVE_GEOMETRY_EX && info >= FIELD_OFFSET(DISK_GEOMETRY_EX, Data)) {
            PDISK_GEOMETRY_EX geomEx = (PDISK_GEOMETRY_EX)Irp->AssociatedIrp.SystemBuffer;
            if (usableLen > 0 && (ULONGLONG)geomEx->DiskSize.QuadPart > usableLen) {
                geomEx->DiskSize.QuadPart = (LONGLONG)usableLen;
            }
            else if (geomEx->DiskSize.QuadPart > SENTRYONE_RESERVED_TAIL) {
                geomEx->DiskSize.QuadPart -= SENTRYONE_RESERVED_TAIL;
            }
        }
    }

    IoReleaseRemoveLock(&volExt->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

NTSTATUS UnmaskAndConsumeSessionPassphrase(
    _In_opt_ PCONTROL_HANDLE_CONTEXT HandleCtx,
    _In_ PSENTRYONE_KEY_REQUEST Req,
    _Out_writes_bytes_(SENTRYONE_MAX_PASSPHRASE_LEN) PUCHAR OutPassphrase,
    _Out_ PULONG OutPassphraseLen
)
{
    RtlZeroMemory(OutPassphrase, SENTRYONE_MAX_PASSPHRASE_LEN);
    *OutPassphraseLen = 0;

    if (HandleCtx == NULL) {
        return STATUS_INVALID_HANDLE;
    }

    if (Req->PassphraseLength == 0 || Req->PassphraseLength > SENTRYONE_MAX_PASSPHRASE_LEN) {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL oldIrql;
    NTSTATUS status = STATUS_ACCESS_DENIED;

    KeAcquireSpinLock(&HandleCtx->Lock, &oldIrql);
    if (HandleCtx->NonceValid && Req->SessionId != 0 && Req->SessionId == HandleCtx->SessionId) {
        for (ULONG i = 0; i < Req->PassphraseLength; i++) {
            OutPassphrase[i] = Req->MaskedPassphrase[i] ^ HandleCtx->Nonce[i];
        }
        *OutPassphraseLen = Req->PassphraseLength;
        RtlSecureZeroMemory(HandleCtx->Nonce, sizeof(HandleCtx->Nonce));
        RtlSecureZeroMemory(HandleCtx->RecoveryNonce, sizeof(HandleCtx->RecoveryNonce));
        HandleCtx->NonceValid = FALSE;
        status = STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&HandleCtx->Lock, oldIrql);

    return status;
}

NTSTATUS UnmaskAndConsumeSessionRecoveryKey(
    _In_opt_ PCONTROL_HANDLE_CONTEXT HandleCtx,
    _In_ ULONGLONG SessionId,
    _In_reads_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) const UCHAR* MaskedRecoveryKey,
    _Out_writes_bytes_(SENTRYONE_RECOVERY_KEY_SIZE) PUCHAR OutRecoveryKey
)
{
    RtlZeroMemory(OutRecoveryKey, SENTRYONE_RECOVERY_KEY_SIZE);

    if (HandleCtx == NULL || MaskedRecoveryKey == NULL) {
        return STATUS_INVALID_HANDLE;
    }

    KIRQL oldIrql;
    NTSTATUS status = STATUS_ACCESS_DENIED;

    KeAcquireSpinLock(&HandleCtx->Lock, &oldIrql);
    if (HandleCtx->NonceValid && SessionId != 0 && SessionId == HandleCtx->SessionId) {
        for (ULONG i = 0; i < SENTRYONE_RECOVERY_KEY_SIZE; i++) {
            OutRecoveryKey[i] = MaskedRecoveryKey[i] ^ HandleCtx->RecoveryNonce[i];
        }
        RtlSecureZeroMemory(HandleCtx->Nonce, sizeof(HandleCtx->Nonce));
        RtlSecureZeroMemory(HandleCtx->RecoveryNonce, sizeof(HandleCtx->RecoveryNonce));
        HandleCtx->NonceValid = FALSE;
        status = STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&HandleCtx->Lock, oldIrql);

    return status;
}
