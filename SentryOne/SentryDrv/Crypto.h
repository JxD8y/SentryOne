#pragma once
#include "Driver.h"

 VOID GenerateRandomBytes(_Out_writes_bytes_(Len) PUCHAR Buffer, _In_ ULONG Len);

 ULONG ComputeKeyHash(_In_reads_bytes_(XORFVE_KEY_SIZE) const UCHAR* Key);

 VOID XorTransformBuffer(
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_reads_bytes_(XORFVE_KEY_SIZE) const UCHAR* Key
);