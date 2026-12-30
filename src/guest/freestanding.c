/*
 * Freestanding memory primitives for the AArch64 EL1 guest payload.
 * Provides both standard C symbols (for compiler-emitted calls) and EDK2
 * BaseMemoryLib symbols consumed by AuroraCsmTypes.h.
 */

#include <stddef.h>
#include <stdint.h>
#include <Library/BaseMemoryLib.h>

void *memset(void *dst, int c, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    uint8_t b = (uint8_t)c;

    while (n > 0u && (((uintptr_t)p & 7u) != 0u)) {
        *p++ = b;
        n--;
    }
    if (n >= 8u) {
        uint64_t v = (uint64_t)b;
        v |= v << 8;
        v |= v << 16;
        v |= v << 32;
        uint64_t *p64 = (uint64_t *)p;
        while (n >= 32u) {
            p64[0] = v;
            p64[1] = v;
            p64[2] = v;
            p64[3] = v;
            p64 += 4;
            n -= 32u;
        }
        while (n >= 8u) {
            *p64++ = v;
            n -= 8u;
        }
        p = (uint8_t *)p64;
    }
    while (n > 0u) {
        *p++ = b;
        n--;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    if (d == s || n == 0u) {
        return dst;
    }
    if (d < s) {
        while (n >= 8u) {
            uint64_t v;
            __builtin_memcpy(&v, s, 8u);
            __builtin_memcpy(d, &v, 8u);
            d += 8;
            s += 8;
            n -= 8u;
        }
        while (n > 0u) {
            *d++ = *s++;
            n--;
        }
    } else {
        d += n;
        s += n;
        while (n >= 8u) {
            uint64_t v;
            d -= 8;
            s -= 8;
            __builtin_memcpy(&v, s, 8u);
            __builtin_memcpy(d, &v, 8u);
            n -= 8u;
        }
        while (n > 0u) {
            *--d = *--s;
            n--;
        }
    }
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    return memmove(dst, src, n);
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n > 0u) {
        if (*pa != *pb) {
            return (int)*pa - (int)*pb;
        }
        pa++;
        pb++;
        n--;
    }
    return 0;
}

void *ZeroMem(void *dst, UINTN len) {
    return memset(dst, 0, (size_t)len);
}

void *CopyMem(void *dst, const void *src, UINTN len) {
    return memmove(dst, src, (size_t)len);
}

void *SetMem(void *dst, UINTN len, UINT8 val) {
    return memset(dst, (int)val, (size_t)len);
}

INTN CompareMem(const void *a, const void *b, UINTN len) {
    return (INTN)memcmp(a, b, (size_t)len);
}
