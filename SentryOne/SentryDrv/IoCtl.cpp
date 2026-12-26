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
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (hasMount && outCount < SENTRYONE_MAX_VOLUMES) {
                PSENTRYONE_VOLUME_INFO slot = &resp->Volumes[outCount++];
                slot->VolumeId = v->VolumeId;
                RtlStringCchCopyW(slot->DeviceName, SENTRYONE_VOL_NAME_LEN, v->DeviceName);
                RtlStringCchCopyW(slot->MountPoint, SENTRYONE_MOUNT_POINT_LEN, mountPoint);
                slot->State = state;
                slot->HasKeyLoaded = hasKey;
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
        status = GenerateRandomBytes(tempNonce, SENTRYONE_NONCE_SIZE);
        if (!NT_SUCCESS(status)) {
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
        handleCtx->NonceValid = TRUE;

        resp->SessionId = sessionId;
        RtlCopyMemory(resp->Nonce, handleCtx->Nonce, SENTRYONE_NONCE_SIZE);
        KeReleaseSpinLock(&handleCtx->Lock, oldIrql);

        RtlSecureZeroMemory(tempNonce, sizeof(tempNonce));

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
                UCHAR salt[SENTRYONE_SALT_SIZE];
                UCHAR xtsKey[SENTRYONE_XTS_KEY_SIZE];
                UCHAR verifier[SENTRYONE_KEY_VERIFIER_SIZE];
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
                    status = GenerateRandomBytes(salt, sizeof(salt));
                }
                if (NT_SUCCESS(status)) {
                    status = DeriveVolumeKeyAndVerifier(
                        passphrase, passphraseLen,
                        salt, sizeof(salt),
                        SENTRYONE_PBKDF2_ITERATIONS,
                        xtsKey, verifier
                    );
                }
                if (NT_SUCCESS(status)) {
                    status = CreateCryptoKeyContext(v->SelfDeviceObject, xtsKey, &newKeyCtx);
                }
                if (NT_SUCCESS(status)) {
                    // Encrypt existing plaintext sectors [0, usableLength) in-place (zero offset shift).
                    // If any chunk fails, roll back [0, transformed) so the filesystem is never left half-encrypted.
                    ULONGLONG transformed = 0;
                    status = TransformVolumeInPlace(v, newKeyCtx, usableLength, TRUE, &transformed);
                    if (!NT_SUCCESS(status) && transformed > 0) {
                        ULONGLONG rolledBack = 0;
                        TransformVolumeInPlace(v, newKeyCtx, transformed, FALSE, &rolledBack);
                    }
                }
                if (NT_SUCCESS(status)) {
                    // Write dual checksummed tail headers (backup then primary) only after full encryption succeeds
                    status = WriteOnDiskHeader(
                        v,
                        TRUE,
                        physicalLength,
                        usableLength,
                        SENTRYONE_HDR_FLAG_ENCRYPTED,
                        SENTRYONE_PBKDF2_ITERATIONS,
                        salt,
                        verifier
                    );
                    if (!NT_SUCCESS(status)) {
                        // Roll back encryption if header persistence failed
                        ULONGLONG rolledBack = 0;
                        TransformVolumeInPlace(v, newKeyCtx, usableLength, FALSE, &rolledBack);
                    }
                }

                KeAcquireSpinLock(&v->StateLock, &oldIrql);
                if (NT_SUCCESS(status)) {
                    v->CryptoKey = newKeyCtx;
                    newKeyCtx = NULL;
                    v->PhysicalLength = physicalLength;
                    v->UsableLength = usableLength;
                    v->KdfIterations = SENTRYONE_PBKDF2_ITERATIONS;
                    RtlCopyMemory(v->KeySalt, salt, SENTRYONE_SALT_SIZE);
                    RtlCopyMemory(v->KeyVerifier, verifier, SENTRYONE_KEY_VERIFIER_SIZE);
                    v->HasKey = TRUE;
                    v->HeaderProbed = TRUE;
                    v->State = SentryOneStateProtectedUnlocked;
                }
                v->TransitionInProgress = FALSE;
                KeReleaseSpinLock(&v->StateLock, oldIrql);

                if (newKeyCtx != NULL) {
                    ReleaseCryptoKey(newKeyCtx);
                }
                RtlSecureZeroMemory(salt, sizeof(salt));
                RtlSecureZeroMemory(xtsKey, sizeof(xtsKey));
                RtlSecureZeroMemory(verifier, sizeof(verifier));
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
            ULONG iterations = 0;
            UCHAR salt[SENTRYONE_SALT_SIZE];
            UCHAR expectedVerifier[SENTRYONE_KEY_VERIFIER_SIZE];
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
                iterations = v->KdfIterations;
                RtlCopyMemory(salt, v->KeySalt, SENTRYONE_SALT_SIZE);
                RtlCopyMemory(expectedVerifier, v->KeyVerifier, SENTRYONE_KEY_VERIFIER_SIZE);
                v->TransitionInProgress = TRUE;
                transitionStarted = TRUE;
            }
            KeReleaseSpinLock(&v->StateLock, oldIrql);

            if (transitionStarted) {
                UCHAR xtsKey[SENTRYONE_XTS_KEY_SIZE];
                UCHAR candidateVerifier[SENTRYONE_KEY_VERIFIER_SIZE];
                PSENTRYONE_CRYPTO_KEY newKeyCtx = NULL;

                status = DeriveVolumeKeyAndVerifier(
                    passphrase, passphraseLen,
                    salt, sizeof(salt),
                    iterations,
                    xtsKey, candidateVerifier
                );
                if (NT_SUCCESS(status) && !ConstantTimeEqual(candidateVerifier, expectedVerifier, SENTRYONE_KEY_VERIFIER_SIZE)) {
                    status = STATUS_WRONG_PASSWORD;
                }
                if (NT_SUCCESS(status)) {
                    status = CreateCryptoKeyContext(v->SelfDeviceObject, xtsKey, &newKeyCtx);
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
                RtlSecureZeroMemory(xtsKey, sizeof(xtsKey));
                RtlSecureZeroMemory(candidateVerifier, sizeof(candidateVerifier));
            }
            RtlSecureZeroMemory(passphrase, sizeof(passphrase));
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
                status = TransformVolumeInPlace(v, activeKey, usableLength, FALSE, &transformed);
                if (!NT_SUCCESS(status) && transformed > 0) {
                    ULONGLONG rolledBack = 0;
                    TransformVolumeInPlace(v, activeKey, transformed, TRUE, &rolledBack);
                }
            }

            // Wipe both tail headers once plaintext is safely restored
            if (NT_SUCCESS(status)) {
                status = WriteOnDiskHeader(v, FALSE, physicalLength, 0, 0, 0, NULL, NULL);
                if (!NT_SUCCESS(status)) {
                    ULONGLONG rolledBack = 0;
                    TransformVolumeInPlace(v, activeKey, usableLength, TRUE, &rolledBack);
                }
            }

            ReleaseCryptoKey(activeKey);

            PSENTRYONE_CRYPTO_KEY oldKey = NULL;
            KeAcquireSpinLock(&v->StateLock, &oldIrql);
            if (NT_SUCCESS(status)) {
                oldKey = v->CryptoKey;
                v->CryptoKey = NULL;
                v->HasKey = FALSE;
                v->KdfIterations = 0;
                v->UsableLength = 0;
                RtlSecureZeroMemory(v->KeySalt, sizeof(v->KeySalt));
                RtlSecureZeroMemory(v->KeyVerifier, sizeof(v->KeyVerifier));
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
            if (irpSp->FileObject != NULL && irpSp->FileObject->FsContext != NULL) {
                PCONTROL_HANDLE_CONTEXT handleCtx = (PCONTROL_HANDLE_CONTEXT)irpSp->FileObject->FsContext;
                irpSp->FileObject->FsContext = NULL;
                RtlSecureZeroMemory(handleCtx->Nonce, sizeof(handleCtx->Nonce));
                ExFreePoolWithTag(handleCtx, SENTRYONE_POOL_TAG);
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
        HandleCtx->NonceValid = FALSE;
        status = STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&HandleCtx->Lock, oldIrql);

    return status;
}
