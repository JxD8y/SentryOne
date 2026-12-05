#pragma once
#include <ntddk.h>
#include <ntifs.h>

#include "Driver.h"

static VOID GenerateRandomBytes(_Out_writes_bytes_(Len) PUCHAR Buffer, _In_ ULONG Len);

static ULONG ComputeKeyHash(_In_reads_bytes_(XORFVE_KEY_SIZE) const UCHAR* Key);

static VOID XorTransformBuffer(
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_reads_bytes_(XORFVE_KEY_SIZE) const UCHAR* Key
);