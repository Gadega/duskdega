// memcpy, memmove and memset for every SPU image (job, cull, twin, audio, and the vertex SPU from the Melee renderer):
// linked before the C library, so these are the ones used. (spu-gcc only.)
#include <spu_intrinsics.h>
#include <stdint.h>

#include <stddef.h>

// memcpy, memmove and memset by quadwords. The C library's copy a word or a byte at a time, and the SPU has no loads or
// stores smaller than a quadword: each word costs a load, a shuffle and a store. The twin job's one copy of a draw's
// constants (3664 bytes) took 3.6 us of it, 11 ms a frame in the Palace of Twilight (3000 draws). GCC turns a plain
// copy loop into a call to memcpy: not in these (no-tree-loop-distribute-patterns), which would call themselves.
#define FASTMEM __attribute__((optimize("no-tree-loop-distribute-patterns"), used))

static FASTMEM void bytes_fwd(uint8_t* d, const uint8_t* s, size_t n)
{
    while (n-- != 0) {
        *d++ = *s++;
    }
}

FASTMEM void* memcpy(void* restrict dst, const void* restrict src, size_t n)
{
    uint8_t* d = dst;
    const uint8_t* s = src;
    size_t head = (16 - ((uintptr_t) d & 15)) & 15;

    if (n < 32) {
        bytes_fwd(d, s, n);
        return dst;
    }
    // The destination aligned first: then every store is a whole quadword.
    bytes_fwd(d, s, head);
    d += head;
    s += head;
    n -= head;
    if (((uintptr_t) s & 15) == 0) {
        vec_uchar16* dq = (vec_uchar16*) d;
        const vec_uchar16* sq = (const vec_uchar16*) s;

        for (; n >= 64; n -= 64, dq += 4, sq += 4) {
            const vec_uchar16 a = sq[0], b = sq[1], c = sq[2], e = sq[3];

            dq[0] = a;
            dq[1] = b;
            dq[2] = c;
            dq[3] = e;
        }
        for (; n >= 16; n -= 16) {
            *dq++ = *sq++;
        }
        d = (uint8_t*) dq;
        s = (const uint8_t*) sq;
    } else {
        // Each quadword from the two the source straddles. (The second may lie past the source's end, never past the
        // local store's quadword it is in: reading it is harmless.)
        const uint32_t by = (uintptr_t) s & 15;
        const vec_uchar16* sq = (const vec_uchar16*) ((uintptr_t) s & ~(uintptr_t) 15);
        vec_uchar16* dq = (vec_uchar16*) d;
        vec_uchar16 lo = sq[0];

        for (; n >= 16; n -= 16, s += 16) {
            const vec_uchar16 hi = sq[1];

            *dq++ = spu_or(spu_slqwbyte(lo, by), spu_rlmaskqwbyte(hi, (int) by - 16));
            lo = hi;
            sq++;
        }
        d = (uint8_t*) dq;
    }
    bytes_fwd(d, s, n);
    return dst;
}

FASTMEM void* memmove(void* dst, const void* src, size_t n)
{
    uint8_t* d = dst;
    const uint8_t* s = src;

    if (d == s || n == 0) {
        return dst;
    }
    if (d >= s + n || s >= d + n || d + 16 <= s) {
        // Apart, or the destination at least a quadword before the source: memcpy reads each quadword before any
        // store that reaches it.
        return memcpy(dst, src, n);
    }
    if (d < s) {
        bytes_fwd(d, s, n);
        return dst;
    }
    while (n-- != 0) {
        d[n] = s[n];
    }
    return dst;
}

FASTMEM void* memset(void* dst, int c, size_t n)
{
    uint8_t* d = dst;
    const vec_uchar16 v = spu_splats((unsigned char) c);

    while (n != 0 && ((uintptr_t) d & 15) != 0) {
        *d++ = (uint8_t) c;
        n--;
    }
    for (; n >= 16; n -= 16, d += 16) {
        *(vec_uchar16*) d = v;
    }
    while (n-- != 0) {
        *d++ = (uint8_t) c;
    }
    return dst;
}

