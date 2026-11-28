/*
 * ps3recomp - which vertex-program constants a decompiled vertex shader reads
 *
 * The VS constant buffer is vp_c[512] followed by the viewport transform
 * (rsx_vp_decompiler.h). A shader reads vp_c[N] directly, or vp_c[(N + aK.x)
 * & 511u] under relative addressing. A backend that copies the constant file
 * into a fresh ring slice per draw can write only the 16-constant blocks the
 * shader reads: the rest of the slice is never read.
 */
#ifndef PS3RECOMP_RSX_VS_CONST_BLOCKS_H
#define PS3RECOMP_RSX_VS_CONST_BLOCKS_H

#include <stdlib.h>
#include <string.h>
#include "ps3emu/ps3types.h"

#define RSX_VC_BLOCK_BYTES 256u           /* 16 constants */
#define RSX_VC_BYTES       (512u * 16u)   /* vp_c; the viewport transform follows */

/* Bit b: constants 16b..16b+15 are read. Relative addressing reads all. */
static inline u32 rsx_vs_const_mask(const char* hlsl)
{
    if (!hlsl) return 0xFFFFFFFFu;
    u32 m = 0;
    for (const char* p = strstr(hlsl, "vp_c["); p; p = strstr(p + 5, "vp_c[")) {
        const char* q = p + 5;
        if (*q < '0' || *q > '9') return 0xFFFFFFFFu;
        const unsigned long n = strtoul(q, NULL, 10);
        if (n < 512u) m |= 1u << (n / 16u);   /* 512: the declaration */
    }
    return m;
}

/* The first `bytes` of a constant file, `src` into `dst`: the blocks in
 * `mask` and, past vp_c, the viewport transform. */
static inline void rsx_vs_const_copy(u8* dst, const u8* src, u32 bytes, u32 mask)
{
    const u32 body = bytes < RSX_VC_BYTES ? bytes : RSX_VC_BYTES;
    for (u32 b = 0; b < 32u && (mask >> b);) {
        if (!((mask >> b) & 1u)) { b++; continue; }
        u32 e = b;
        while (e < 32u && ((mask >> e) & 1u)) e++;
        const u32 lo = b * RSX_VC_BLOCK_BYTES;
        const u32 hi = e * RSX_VC_BLOCK_BYTES < body ? e * RSX_VC_BLOCK_BYTES : body;
        if (lo < hi) memcpy(dst + lo, src + lo, hi - lo);
        b = e;
    }
    if (bytes > RSX_VC_BYTES) memcpy(dst + RSX_VC_BYTES, src + RSX_VC_BYTES, bytes - RSX_VC_BYTES);
}

/* A backend that copies the file into a ring slice per draw, and lets the
 * draws after it share that slice while the file stays the same (`*kept`):
 * the slice holds the blocks of `*slice_mask`, copied when a draw first read
 * them, and the tail. The draw's own copy (`read`: the blocks its shader
 * reads, rsx_vs_const_mask) into slice `dst`: a kept slice gets only the
 * blocks no earlier draw put there, a new one all it reads. */
static inline void rsx_vs_slice_fill(u8* dst, const u8* cpu, u32 bytes, u32 read, int keep,
                                     u32* slice_mask)
{
    const u32 need = keep ? read & ~*slice_mask : read;
    const u32 body = bytes < RSX_VC_BYTES ? bytes : RSX_VC_BYTES;   /* kept: the tail is there */
    if (!keep || need) rsx_vs_const_copy(dst, cpu, keep ? body : bytes, need);
    *slice_mask = keep ? *slice_mask | need : need;
}

/* A file that differs from the one in `cpu` only in the blocks of `blocks`
 * and, when `tail`, past the constants: those parts copied into `cpu`. The
 * kept slice stays good unless one of its blocks or the tail changed: the
 * open batch's earlier draws read those from it, and a block no draw of it
 * has read is copied from `cpu` when one first does. Returns *kept.
 * Control (test_vs_const_blocks.c): RSX_VS_KEEP_STALE keeps the slice. */
static inline int rsx_vs_const_update(u8* cpu, const u8* src, u32 bytes, u32 blocks, int tail,
                                      u32 slice_mask, int* kept)
{
    const u32 body = bytes < RSX_VC_BYTES ? bytes : RSX_VC_BYTES;
    rsx_vs_const_copy(cpu, src, body, blocks);
    if (tail && bytes > RSX_VC_BYTES) memcpy(cpu + RSX_VC_BYTES, src + RSX_VC_BYTES, bytes - RSX_VC_BYTES);
#ifndef RSX_VS_KEEP_STALE
    if (tail || (blocks & slice_mask)) *kept = 0;
#else
    (void)slice_mask;
#endif
    return *kept;
}

#endif
