// Minimal runtime for the freestanding test programs.
#include "ps5v_test_abi.h"

void* memset(void* dst, int c, u64 n) {
    unsigned char* d = dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

void* memcpy(void* dst, const void* src, u64 n) {
    unsigned char* d = dst;
    const unsigned char* s = src;
    while (n--) *d++ = *s++;
    return dst;
}
