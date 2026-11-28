/*
 * ps3recomp - compact CPU vertex-fetch planning for the live RSX renderer
 *
 * The legacy renderer expands every guest attribute into a 16 x float4
 * vertex.  This helper preserves the same conversion rules while allowing a
 * caller to fetch only the attributes statically read by the active vertex
 * program.  It is D3D12-independent so format/bounds behavior can be tested
 * without creating a device.
 */
#ifndef PS3RECOMP_RSX_VERTEX_COMPACT_H
#define PS3RECOMP_RSX_VERTEX_COMPACT_H

#include "rsx_dispatch.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef const u8* (*rsx_vertex_guest_ptr_fn)(
    void* user, u32 location, u32 offset, u32 min_bytes);

typedef struct rsx_vertex_layout_plan {
    u32 mask;
    u32 stride;
    u8 count;
    u8 attrs[RSX_DSP_NUM_VERTEX_ATTR];
    s8 slot_by_attr[RSX_DSP_NUM_VERTEX_ATTR];
} rsx_vertex_layout_plan;

typedef struct rsx_vertex_ref {
    u32 vertex_id;
    u32 base_index;
} rsx_vertex_ref;

typedef struct rsx_vertex_remap_slot {
    u64 key;
    u32 value;
    u32 generation;
} rsx_vertex_remap_slot;

typedef struct rsx_vertex_remap {
    u32* occurrence_to_unique;
    u32 occurrence_capacity;
    rsx_vertex_remap_slot* slots;
    u32 slot_capacity;
    u32 generation;
} rsx_vertex_remap;

typedef struct rsx_vertex_fetch_attr {
    rsx_dsp_vertex_attr desc;
    u32 elem_size;
    u32 stride;
    float default_value[4];
    const u8* stable_base;
    u32 stable_first;
    u32 stable_last;
} rsx_vertex_fetch_attr;

typedef struct rsx_vertex_fetch_plan {
    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_attr attr[RSX_DSP_NUM_VERTEX_ATTR];
    u32 base_offset;
    u32 divider_mask;
    rsx_vertex_guest_ptr_fn guest_ptr;
    void* guest_user;
    /* INLINE_ARRAY source: when set, the vertices came down the FIFO and the
     * array offsets/locations mean nothing -- every attribute is read out of
     * this stream instead. See rsx_vertex_inline_layout. */
    const u8* inline_data;
    u32 inline_bytes;
    u32 inline_off[RSX_DSP_NUM_VERTEX_ATTR]; /* byte offset within a vertex */
    u32 inline_stride;                       /* decoded once, at _init      */
} rsx_vertex_fetch_plan;

/* Deterministic ascending-register layout; each selected register remains a
 * float4 and retains its original ATTR semantic index. */
void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask);

/* Byte offset of each attribute within one INLINE_ARRAY vertex, and the
 * vertex size as the return value.
 *
 * An inline stream carries no per-array offset registers -- the only thing
 * that says where an attribute sits is the VTXFMT declaration, and the
 * hardware rule is that the ENABLED attributes pack in ascending register
 * order. The declared stride wins over the packed size when the two differ
 * (a format may pad); the packed size is the fallback when no enabled array
 * declares a stride. Shared so the hoisted, legacy and reference fetch paths
 * cannot drift on it. */
u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR]);

/* Point a plan at an INLINE_ARRAY stream instead of guest memory. Call
 * between _init and _prepare; a NULL `data` leaves the plan reading guest
 * memory, so an ordinary draw can call it unconditionally and pay nothing. */
void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes);

/* Decode all 16 descriptors/defaults once for a draw. */
void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user);

/* Attempt one bounds-checked contiguous mapping per used attribute.  Any
 * attribute whose complete span is not contiguous safely falls back to the
 * legacy per-element resolver in rsx_vertex_fetch_one. */
void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count);

/* A DRAW_ARRAYS batch: vertex ids first .. first + count - 1, base index 0. */
typedef struct rsx_vertex_id_run {
    u32 first, count;
} rsx_vertex_id_run;

/* rsx_vertex_fetch_plan_prepare for references that are `runs` one after
 * the other, the same stable ranges, found from the runs instead of by a
 * walk over every reference. Where the runs are not `count` references or
 * reach the 20-bit element wrap, the references are walked. */
void rsx_vertex_fetch_plan_prepare_runs(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    const rsx_vertex_id_run* runs, u32 n_runs);

/* Fetch one compact vertex in layout order.  Disabled attributes use their
 * RSX current/default value.  Enabled non-position attributes retain the
 * legacy fallback-to-default behavior on an unsupported/invalid fetch; an
 * invalid enabled ATTR0 remains fatal. */
int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out);

/* rsx_vertex_fetch_one for refs[0..count) into consecutive compact vertices
 * at out (layout.stride apart), with the same values and the same failure:
 * 0 when some vertex's enabled ATTR0 cannot be fetched (what `out` then holds
 * is undefined). Walks blocks of RSX_VERTEX_FETCH_BLOCK vertices, attribute
 * by attribute within a block, so each vertex type decodes in a loop of its
 * own and the output is written once. Per block, the elements of each rule
 * (plain, or a frequency and mode) once for the attributes that share it; a
 * stable range of fewer than RSX_FETCH_TABLE elements is decoded once,
 * before the first vertex; an output of RSX_FETCH_STREAM_BYTES or more is
 * built a block at a time and streamed to `out` past the cache. */
int rsx_vertex_fetch_many(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out);

/* Measured on a replica of WipEout HD's menu particle field (220k vertices,
 * 5 attributes, 80-byte vertices; test_vertex_fetch_blocks.c's -DBENCH),
 * 2026-11-24: 9.5 ms attribute by attribute; in blocks of 16 5.5, of 32 5.06,
 * 64 5.08, 128 5.15, 256 5.20, 512-16384 5.3-5.6 (medians). With the shared
 * elements, tables, vector values and streaming (step 2, the game's flags,
 * alternated in one process): 5.5-6.6 -> 2.0-2.4 ms. */
#ifndef RSX_VERTEX_FETCH_BLOCK
#define RSX_VERTEX_FETCH_BLOCK 32u
#endif

/* Collapse repeated (vertex_id, base_index) references in first-use order.
 * refs is rewritten in place with the unique prefix.  The occurrence map
 * remains valid until the next call using the same remap object. */
int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count);

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence);

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap);

/* Select the live renderer's triangle topology path.  A remapped triangle
 * list must use an index buffer to reconstruct duplicate occurrences, just
 * like converted strips, fans, and quads.  Returns zero for unsupported
 * primitive classes. */
int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed);

/* Whether a fetch can feed `attr`'s default_value into the vertices when its
 * array is readable: no array (type or size 0), or a type the decoder does not
 * take. An unreadable source or an inline draw also uses the default; callers
 * that key on fetch inputs exclude those first. */
int rsx_vertex_attr_uses_default(const rsx_vertex_fetch_attr* attr);

/* Shader-side fetch: one buffer the vertex shader decodes itself
 * (rsx_vp_apply_shader_fetch), so the CPU neither collapses repeated
 * references nor converts a vertex. It is a header of
 * RSX_VFETCH_HEADER_BYTES, then the guest bytes every fetched attribute reads
 * for vertex indices [lo, hi], as they are (big-endian), padded with 8 zero
 * bytes. Header, as uint4s:
 *   [0]        lo, base_index, 0, 0
 *   [1 + 3a]   byte offset of attribute a's element `first`, first, stride,
 *              type | size << 4 | mode << 8
 *   [2 + 3a]   frequency, last, 0, 0
 *   [3 + 3a]   the default value, float bits
 * mode 0 reads the default, 1 is an ordinary array, 2 modulo, 3 division
 * (rsx_vertex_element_index). A host index i is vertex index i + lo. */
#define RSX_VFETCH_HEADER_BYTES (16u * (1u + 3u * RSX_DSP_NUM_VERTEX_ATTR))

typedef struct rsx_vertex_shader_fetch {
    u8* bytes;                 /* the result: `own`, or what `stage` returned */
    u32 size, cap;
    u8* own;                   /* this struct's buffer, `cap` bytes */
    /* Optional: room for `bytes` bytes the result is built in directly (a
     * backend's upload ring), or NULL to build in `own`. Asked once per
     * build, when the size is known. */
    void* (*stage)(void* user, u32 bytes);
    void* stage_user;
    /* Set: the header's lo is 0, so a host index is the vertex index itself
     * (the caller hands the guest's indices over as they are). */
    int raw_ids;
} rsx_vertex_shader_fetch;

/* Fill `out` for `plan` (after _init, not inline) and vertex indices
 * [lo, hi] with `base_index`. 0 when the draw needs the CPU fetch instead:
 * a range that is not readable in one piece, more than `max_bytes` of
 * source, an ordinary element past 2^20, or an ATTR0 the decoder does not
 * take. */
int rsx_vertex_shader_fetch_build(
    rsx_vertex_shader_fetch* out, const rsx_vertex_fetch_plan* plan,
    u32 lo, u32 hi, u32 base_index, u32 max_bytes);

void rsx_vertex_shader_fetch_free(rsx_vertex_shader_fetch* out);

/* Public for focused format/endian tests. */
int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4]);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VERTEX_COMPACT_H */
