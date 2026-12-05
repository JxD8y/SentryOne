#include "Crypto.h"


static VOID GenerateRandomBytes(_Out_writes_bytes_(Len) PUCHAR Buffer, _In_ ULONG Len)
{
    LARGE_INTEGER tick;
    KeQueryTickCount(&tick);
    ULONG seed = tick.LowPart ^ (ULONG)(ULONG_PTR)Buffer;

    for (ULONG i = 0; i < Len; i++) {
        Buffer[i] = (UCHAR)(RtlRandomEx(&seed) & 0xFF);
    }
}

static ULONG ComputeKeyHash(_In_reads_bytes_(XORFVE_KEY_SIZE) const UCHAR* Key)
{
    ULONG hash = 2166136261u;
    for (ULONG i = 0; i < XORFVE_KEY_SIZE; i++) {
        hash ^= Key[i];
        hash *= 16777619u;
    }
    return hash;
}

static VOID XorTransformBuffer(
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONGLONG ByteOffset,
    _In_reads_bytes_(XORFVE_KEY_SIZE) const UCHAR* Key
)
{
    for (ULONG i = 0; i < Length; i++) {
        ULONGLONG pos = ByteOffset + i;
        UCHAR keyByte = Key[pos % XORFVE_KEY_SIZE] ^ (UCHAR)((pos >> 9) & 0xFF);
        Buffer[i] ^= keyByte;
    }
}
