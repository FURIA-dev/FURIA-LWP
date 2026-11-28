/*
 * capture.h - an RRCS stream (tools/rrc_stream.py) fed command by command,
 * shared by fury_record and fury_ab.
 *
 * Memory blocks are applied before the command that names them, as RPCS3's
 * replay does. Subchannel 0 and the driver methods (0xE000+) go to the
 * caller's callback; the 2D engine's inline transfers (NV3062 + NV308A, the
 * fragment-program constant patches) are done on the memory image here;
 * other subchannels only bind objects in this title's frames and are counted.
 */
#ifndef FURY_CAPTURE_H
#define FURY_CAPTURE_H

#include "ps3emu/ps3types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- what the engine expects from the ps3recomp runtime --------------- */
u8* vm_base;
u32 ppu_vm_size;
u32 cellGcmResolveLocated(int local, u32 offset) { (void)local; return offset; }
u32 cellGcmResolveIO(u32 offset) { return offset; }
void cellGcm_replay_display_buffers_to_engine(void) {}
int (*g_vm_protect_resolve)(void* host, unsigned long long bytes, int write);   /* WCB 2 page hook; unused */

/* ---- guest memory image ----------------------------------------------- */
#define MEM_BYTES (256u << 20)
static u8* s_mem[2];   /* RSX_LOCATION_LOCAL 0, MAIN 1 */

static const u8* guest_ptr(void* user, u32 location, u32 offset, u32 min_bytes)
{
    (void)user;
    if (location > 1 || (u64)offset + min_bytes > MEM_BYTES) return NULL;
    return s_mem[location] + offset;
}

/* ---- the 2D engine's inline transfer (NV3062 surface + NV308A) ---------- */
static struct { u32 dst_loc, fmt, pitch, offset; u32 x, y, w, h, word; } s_2d;

static void method_2d(u32 m, u32 v)
{
    switch (m) {
    case 0x6188: s_2d.dst_loc = (v == 0xFEED0001u); break;   /* NV3062 SET_CONTEXT_DMA_IMAGE_DESTIN */
    case 0x6300: s_2d.fmt = v; break;                         /* SET_COLOR_FORMAT (0xB: Y32) */
    case 0x6304: s_2d.pitch = v >> 16; break;                 /* SET_PITCH: dst << 16 | src */
    case 0x630C: s_2d.offset = v; break;                      /* SET_OFFSET_DESTIN */
    case 0xA304: s_2d.x = v & 0xFFFF; s_2d.y = v >> 16; s_2d.word = 0; break;   /* NV308A SET_POINT */
    case 0xA30C: s_2d.w = v & 0xFFFF; s_2d.h = v >> 16; break;                  /* SET_SIZE_IN */
    default:
        if (m >= 0xA400 && m < 0xA400 + 0x700) {              /* COLOR[]: one 32-bit pixel each */
            const u32 x = s_2d.x + s_2d.word % (s_2d.w ? s_2d.w : 1);
            const u32 y = s_2d.y + s_2d.word / (s_2d.w ? s_2d.w : 1);
            const u64 at = (u64)s_2d.offset + (u64)y * s_2d.pitch + (u64)x * 4u;
            if (s_2d.fmt == 0xB && at + 4 <= MEM_BYTES) {
                u8* p = s_mem[s_2d.dst_loc] + at;
                p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v;
            }
            s_2d.word++;
        }
    }
}

/* ---- the stream --------------------------------------------------------- */
typedef struct { u32 loc, off, n; u8* d; } capture_block;
typedef struct {
    FILE* in;
    u32 nblocks, ncmds, other[8];
    capture_block* blocks;
} capture;

static int capture_open(capture* c, const char* path)
{
    memset(c, 0, sizeof *c);
    c->in = fopen(path, "rb");
    if (!c->in) { perror(path); return -1; }
    u32 hd[4];
    if (fread(hd, 4, 4, c->in) != 4 || memcmp(hd, "RRCS", 4) || hd[1] != 1) {
        fprintf(stderr, "%s: not a stream\n", path);
        return -1;
    }
    c->nblocks = hd[2]; c->ncmds = hd[3];
    s_mem[0] = calloc(1, MEM_BYTES); s_mem[1] = calloc(1, MEM_BYTES);
    c->blocks = calloc(c->nblocks, sizeof *c->blocks);
    for (u32 i = 0; i < c->nblocks; i++) {
        u32 b[3]; if (fread(b, 4, 3, c->in) != 3) return -1;
        c->blocks[i] = (capture_block){ b[0], b[1], b[2], malloc(b[2] ? b[2] : 1) };
        if (fread(c->blocks[i].d, 1, b[2], c->in) != b[2]) return -1;
    }
    return 0;
}

/* Feeds every command; `engine(m, v, user)` gets subchannel 0 and the driver
 * methods and returns nonzero to stop. Returns -1 on a short stream. */
static int capture_run(capture* c, int (*engine)(u32 m, u32 v, void* user), void* user)
{
    u32 method = 0, inc = 1;
    for (u32 i = 0; i < c->ncmds; i++) {
        u32 w[3]; if (fread(w, 4, 3, c->in) != 3) return -1;
        for (u32 k = 0; k < w[2]; k++) {
            u32 id; if (fread(&id, 4, 1, c->in) != 1) return -1;
            const capture_block* b = &c->blocks[id];
            if (b->loc <= 1 && (u64)b->off + b->n <= MEM_BYTES) memcpy(s_mem[b->loc] + b->off, b->d, b->n);
        }
        if (w[0]) { method = w[0] & 0xFFFCu; inc = !(w[0] & 0x40000000u); }
        else if (inc) method += 4;
        const u32 sub = (method >> 13) & 7u;
        if (method >= 0xE000u || sub == 0) {
            if (engine(method, w[1], user)) return 0;
        } else if (sub == 3 || sub == 5) {
            method_2d(method, w[1]);
        } else {
            c->other[sub]++;
        }
    }
    return 0;
}

#endif
