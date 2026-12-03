// macOS/Linux port: the MSVC intrinsics the game uses, as clang/GCC builtins
#pragma once
#include <cstdint>

inline unsigned short _byteswap_ushort(unsigned short v) { return __builtin_bswap16(v); }
inline uint32_t _byteswap_ulong(uint32_t v) { return __builtin_bswap32(v); }
inline uint64_t _byteswap_uint64(uint64_t v) { return __builtin_bswap64(v); }
// Index of the highest set bit; 0 (and *index untouched) when mask is 0
// (MSVC: unsigned long* index, 32 bits there; any unsigned type here)
template <typename T>
inline unsigned char _BitScanReverse(T* index, uint32_t mask) {
    if (!mask) return 0;
    *index = T(31u - uint32_t(__builtin_clz(mask)));
    return 1;
}
template <typename T>
inline unsigned char _BitScanForward(T* index, uint32_t mask) {
    if (!mask) return 0;
    *index = T(__builtin_ctz(mask));
    return 1;
}
inline unsigned int __popcnt(unsigned int v) { return unsigned(__builtin_popcount(v)); }
inline unsigned short __popcnt16(unsigned short v) { return (unsigned short)__builtin_popcount(v); }
inline uint64_t __popcnt64(uint64_t v) { return uint64_t(__builtin_popcountll(v)); }
