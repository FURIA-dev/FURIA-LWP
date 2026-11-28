#include "rsx_vertex_compact.h"
#include "rsx_commands.h"
#include "rsx_vertex_formats.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define RSX_FETCH_HAVE_STREAM 1
#else
#define RSX_FETCH_HAVE_STREAM 0
#endif

static float rsx_compact_be_f32(const u8* p)
{
    const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) |
                  ((u32)p[2] << 8) | (u32)p[3];
    float f;
    memcpy(&f, &w, sizeof(f));
    return f;
}

/* The float bits of a half: exponent 0 (zero and denormals) is a signed
 * zero, 31 (infinities, NaNs) keeps its mantissa, the rest is rebiased. One
 * expression without branches: (h & 0x7FFF) << 13 is the exponent and
 * mantissa in place, and adding 112 or (for 31) 224 to the exponent is the
 * rebias or 255. */
static inline u32 rsx_compact_f16_bits(u32 h)
{
    const u32 exp = (h >> 10) & 0x1Fu;
    const u32 bits = ((h & 0x7FFFu) << 13) +
#ifndef RSX_VERTEX_FETCH_HALF_CONTROL   /* the test's control: infinities and NaNs rebiased */
        (exp == 31u ? 224u << 23 : 112u << 23);
#else
        (112u << 23);
#endif
    return ((h & 0x8000u) << 16) | (exp ? bits : 0u);
}

static float rsx_compact_be_f16(const u8* p)
{
    const u32 out = rsx_compact_f16_bits((u32)((p[0] << 8) | p[1]));
    float f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4])
{
    if (!source || !out)
        return 0;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (u32 component = 0; component < size && component < 4;
         component++) {
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            out[component] = rsx_compact_be_f32(source + component * 4);
            break;
        case RSX_VTX_TYPE_HALF:
            out[component] = rsx_compact_be_f16(source + component * 2);
            break;
        case RSX_VTX_TYPE_UNORM8:
            out[component] = source[component] / 255.0f;
            break;
        case RSX_VTX_TYPE_UINT8:
            out[component] = (float)source[component];
            break;
        case RSX_VTX_TYPE_SNORM16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = value / 32767.0f;
            break;
        }
        case RSX_VTX_TYPE_SINT16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = (float)value;
            break;
        }
        case RSX_VTX_TYPE_CMP32: {
            const u32 word =
                ((u32)source[0] << 24) | ((u32)source[1] << 16) |
                ((u32)source[2] << 8) | (u32)source[3];
            s32 x = (s32)(word & 0x7FF);
            s32 y = (s32)((word >> 11) & 0x7FF);
            s32 z = (s32)((word >> 22) & 0x3FF);
            if (x & 0x400) x -= 0x800;
            if (y & 0x400) y -= 0x800;
            if (z & 0x200) z -= 0x400;
            out[0] = (float)x / 1023.0f;
            out[1] = (float)y / 1023.0f;
            out[2] = (float)z / 511.0f;
            out[3] = 1.0f;
            return 1;
        }
        default:
            return 0;
        }
    }
    return 1;
}

int rsx_vertex_attr_uses_default(const rsx_vertex_fetch_attr* attr)
{
    static const u8 zero[16];
    float probe[4];
    return !attr->desc.type || !attr->desc.size ||
           !rsx_vertex_decode_element(attr->desc.type, attr->desc.size, zero, probe);
}

void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask)
{
    if (!plan)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->mask = input_mask & 0xFFFFu;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++)
        plan->slot_by_attr[attr] = -1;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        if (!(plan->mask & (1u << attr)))
            continue;
        const u32 slot = plan->count++;
        plan->attrs[slot] = (u8)attr;
        plan->slot_by_attr[attr] = (s8)slot;
    }
    plan->stride = (u32)plan->count * 16u;
}

void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user)
{
    if (!plan || !rsx || !layout)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->layout = *layout;
    plan->base_offset = rsx_dsp_vertex_data_base_offset(rsx);
    plan->divider_mask = rsx_dsp_reg(rsx, 0x1FC0);
    plan->guest_ptr = guest_ptr;
    plan->guest_user = guest_user;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        rsx_dsp_get_vertex_attr(rsx, attr, &fetch->desc);
        fetch->elem_size =
            rsx_vertex_attrib_size(fetch->desc.type, fetch->desc.size);
        fetch->stride =
            fetch->desc.stride ? fetch->desc.stride : fetch->elem_size;
        rsx_dsp_vertex_default(rsx, attr, fetch->default_value);
        if (attr == 3 &&
            fetch->default_value[0] == 0.0f &&
            fetch->default_value[1] == 0.0f &&
            fetch->default_value[2] == 0.0f &&
            fetch->default_value[3] == 1.0f) {
            fetch->default_value[0] = 1.0f;
            fetch->default_value[1] = 1.0f;
            fetch->default_value[2] = 1.0f;
        }
    }
}

u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR])
{
    u32 packed = 0, declared = 0;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_dsp_vertex_attr desc;
        rsx_dsp_get_vertex_attr(rsx, attr, &desc);
        if (offsets)
            offsets[attr] = packed;
        if (!desc.type || !desc.size)
            continue;
        packed += rsx_vertex_attrib_size(desc.type, desc.size);
        if (desc.stride > declared)
            declared = desc.stride;
    }
    return declared ? declared : packed;
}

void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes)
{
    if (!plan)
        return;
    plan->inline_data = NULL;
    plan->inline_bytes = 0;
    if (!data || !bytes || !rsx)
        return;
    plan->inline_stride = rsx_vertex_inline_layout(rsx, plan->inline_off);
    plan->inline_data = data;
    plan->inline_bytes = bytes;
}

/* vertex_id / frequency (modulo: the remainder) by a multiply: with the
 * reciprocal rounded up, exact while vertex_id < 2^20 and frequency < 4096
 * (the error stays under 2^-12). `recip` 0 divides. */
static inline u32 rsx_fetch_freq_element(u32 vertex_id, u32 base_index, u32 frequency,
                                         u32 modulo, u64 recip)
{
    if (!recip || vertex_id >= 0x100000u)
        return rsx_vertex_element_index(vertex_id, base_index, frequency, modulo);
    const u32 q = (u32)(((u64)vertex_id * recip) >> 32);
    return modulo ? vertex_id - q * frequency : q;
}

static inline u64 rsx_fetch_freq_recip(u32 frequency, int plain)
{
    return !plain && frequency > 1u && frequency < 4096u
        ? (0x100000000ull + frequency - 1u) / frequency : 0;
}

/* The elements a divided attribute reads over `runs` (vertex ids first ..
 * first + count - 1 each, base index 0, every id below 2^20): exactly the
 * minimum and maximum rsx_fetch_freq_element gives over those ids. Division
 * is monotonic, so a run spans its ends' quotients. A modulo run of fewer
 * than `frequency` ids spans its remainders unless it wraps past
 * frequency - 1, and then it holds both 0 and frequency - 1, as does any
 * longer run. */
static void rsx_fetch_runs_elements(
    const rsx_vertex_id_run* runs, u32 n_runs, u32 frequency, u32 modulo,
    u32* first, u32* last)
{
    u32 lo = UINT_MAX, hi = 0;
    for (u32 r = 0; r < n_runs; r++) {
        const u32 count = runs[r].count;
        if (!count)
            continue;
        const u32 a = runs[r].first, b = a + (count - 1u);
        u32 e0, e1;
        if (!modulo) {
            e0 = a / frequency;
            e1 = b / frequency;
        } else if (count >= frequency) {
            e0 = 0;
            e1 = frequency - 1u;
        } else {
            e0 = a % frequency;
            e1 = e0 + (count - 1u);
#ifndef RSX_VERTEX_RUNS_CONTROL   /* the test's control: a wrapping run is not seen */
            if (e1 >= frequency) {
                e0 = 0;
                e1 = frequency - 1u;
            }
#endif
        }
        if (e0 < lo) lo = e0;
        if (e1 > hi) hi = e1;
    }
    *first = lo;
    *last = hi;
}

/* `runs` NULL: walk the references. */
static void rsx_vertex_fetch_plan_prepare_with(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    const rsx_vertex_id_run* runs, u32 n_runs)
{
    if (!plan)
        return;
    /* Ordinary per-vertex attributes (rsx_vertex_freq_plain) all span the same
     * elements: find them once for the draw instead of once per attribute.
     * The per-attribute walk was 2.2 ms of the RSX thread a frame in
     * inFAMOUS 2's New Marais. */
    int plain_known = 0;
    u32 plain_first = UINT_MAX, plain_last = 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        if (!refs || !count ||
            !fetch->desc.type || !fetch->desc.size || !fetch->elem_size)
            continue;

        /* INLINE_ARRAY: the stream is already one contiguous, correctly
         * strided array per attribute, which is exactly what stable_base
         * describes -- so it needs no resolver and no bounds fallback, only
         * the right base. */
        if (plan->inline_data) {
            const u32 stride =
                plan->inline_stride ? plan->inline_stride : fetch->stride;
            const u32 off = plan->inline_off[attr];
            if (!stride || off + fetch->elem_size > stride)
                continue;
            const u32 verts = plan->inline_bytes / stride;
            if (!verts)
                continue;
            fetch->stride = stride;
            fetch->stable_base = plan->inline_data + off;
            fetch->stable_first = 0;
            fetch->stable_last = verts - 1;
            continue;
        }

        if (!plan->guest_ptr)
            continue;

        u32 first = UINT_MAX;
        u32 last = 0;
        if (rsx_vertex_freq_plain(fetch->desc.frequency,
                                  (plan->divider_mask >> attr) & 1u)) {
            if (!plain_known) {
                plain_known = 1;
                if (runs) {
                    /* ids below 2^20, base index 0: the element is the id */
                    for (u32 r = 0; r < n_runs; r++) {
                        if (!runs[r].count) continue;
                        const u32 a = runs[r].first, b = a + (runs[r].count - 1u);
                        if (a < plain_first) plain_first = a;
                        if (b > plain_last) plain_last = b;
                    }
                } else {
                    for (u32 i = 0; i < count; i++) {
                        const u32 element = rsx_vertex_element_index(
                            refs[i].vertex_id, refs[i].base_index, 0, 0);
                        if (element < plain_first) plain_first = element;
                        if (element > plain_last) plain_last = element;
                    }
                }
            }
            first = plain_first;
            last = plain_last;
        } else if (runs) {
            rsx_fetch_runs_elements(runs, n_runs, fetch->desc.frequency,
                                    (plan->divider_mask >> attr) & 1u,
                                    &first, &last);
        } else {
            const u32 modulo = (plan->divider_mask >> attr) & 1u;
            const u64 recip = rsx_fetch_freq_recip(fetch->desc.frequency, 0);
            for (u32 i = 0; i < count; i++) {
                const u32 element = rsx_fetch_freq_element(
                    refs[i].vertex_id, refs[i].base_index,
                    fetch->desc.frequency, modulo, recip);
                if (element < first) first = element;
                if (element > last) last = element;
            }
        }

        const u64 prefix = rsx_dsp_resolve_vertex_offset(
            plan->base_offset, fetch->desc.offset);
        const u64 start = prefix + (u64)first * fetch->stride;
        const u64 end =
            prefix + (u64)last * fetch->stride + fetch->elem_size;
        if (start > UINT_MAX || end > 0x100000000ull || end <= start ||
            end - start > UINT_MAX)
            continue;

        const u8* base = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, (u32)start,
            (u32)(end - start));
        if (!base)
            continue;
        fetch->stable_base = base;
        fetch->stable_first = first;
        fetch->stable_last = last;
    }
}

void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count)
{
    rsx_vertex_fetch_plan_prepare_with(plan, refs, count, NULL, 0);
}

void rsx_vertex_fetch_plan_prepare_runs(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    const rsx_vertex_id_run* runs, u32 n_runs)
{
    /* Derived only where the runs are the references and every id is an
     * element as it stands (below the 20-bit wrap); otherwise walked. */
    int derive = runs != NULL;
    u64 total = 0;
    for (u32 r = 0; derive && r < n_runs; r++) {
        if (!runs[r].count) continue;
        total += runs[r].count;
        if ((u64)runs[r].first + runs[r].count - 1u > 0x000FFFFFu) derive = 0;
    }
    if (total != count) derive = 0;
    rsx_vertex_fetch_plan_prepare_with(plan, refs, count, derive ? runs : NULL, n_runs);
}

/* One attribute of one vertex, exactly as rsx_vertex_fetch_one does it. */
static int rsx_vertex_fetch_attr_value(
    const rsx_vertex_fetch_plan* plan, u32 attr,
    const rsx_vertex_ref* ref, float* value)
{
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    if (!fetch->desc.type || !fetch->desc.size) {
        memcpy(value, fetch->default_value, 16);
        return 1;
    }

    const u32 element = rsx_vertex_element_index(
        ref->vertex_id, ref->base_index, fetch->desc.frequency,
        (plan->divider_mask >> attr) & 1u);
    const u8* source = NULL;
    if (fetch->stable_base &&
        element >= fetch->stable_first && element <= fetch->stable_last) {
        source = fetch->stable_base +
            (u64)(element - fetch->stable_first) * fetch->stride;
    } else if (plan->inline_data) {
        /* An inline draw has no vertex array to fall back to: the array
         * offsets still hold whatever the last ordinary draw bound, and
         * reading them would feed this draw another mesh's vertices.
         * An attribute the stream does not supply gets its default,
         * which is what the hardware feeds. */
        source = NULL;
    } else if (plan->guest_ptr) {
        const u32 offset =
            rsx_dsp_resolve_vertex_offset(plan->base_offset,
                                          fetch->desc.offset) +
            element * fetch->stride;
        source = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, offset,
            fetch->elem_size);
    }

    if (source && rsx_vertex_decode_element(
            fetch->desc.type, fetch->desc.size, source, value))
        return 1;
    if (attr == 0)
        return 0;
    memcpy(value, fetch->default_value, 16);
    return 1;
}

int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out)
{
    if (!plan || !ref || (!out && plan->layout.stride))
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++)
        if (!rsx_vertex_fetch_attr_value(plan, plan->layout.attrs[slot], ref,
                                   (float*)(out + slot * 16u)))
            return 0;
    return 1;
}

/* UNORM8 component values: entry i is i / 255.0f, the decoder's own
 * expression, evaluated by the compiler (IEEE division, correctly rounded at
 * compile time as at run time; test_vertex_fetch_blocks.c checks every byte
 * against the run-time division). A load instead of a conversion and a
 * division per component. */
#define RSX_U8F(i)   ((float)(i) / 255.0f)
#define RSX_U8F4(i)  RSX_U8F(i), RSX_U8F((i) + 1), RSX_U8F((i) + 2), RSX_U8F((i) + 3)
#define RSX_U8F16(i) RSX_U8F4(i), RSX_U8F4((i) + 4), RSX_U8F4((i) + 8), RSX_U8F4((i) + 12)
#define RSX_U8F64(i) RSX_U8F16(i), RSX_U8F16((i) + 16), RSX_U8F16((i) + 32), RSX_U8F16((i) + 48)
static const float rsx_unorm8_value[256] = {
    RSX_U8F64(0), RSX_U8F64(64), RSX_U8F64(128), RSX_U8F64(192)
};
#undef RSX_U8F64
#undef RSX_U8F16
#undef RSX_U8F4
#undef RSX_U8F

static inline u32 rsx_fetch_fbits(float f)
{
    u32 u;
    memcpy(&u, &f, sizeof u);
    return u;
}

/* Elements of a stable range up to this many are all decoded once, before
 * the first vertex, and each vertex copies its element's value: the
 * particle field's corner offsets (half2, modulo 4) were decoded again at
 * every vertex. */
#ifndef RSX_FETCH_TABLE
#define RSX_FETCH_TABLE 16u
#endif

/* An output of at least this many bytes is built a block at a time in a
 * buffer of the function's own and streamed to its place (stores that
 * bypass the cache): written in place, every line of it was read from
 * memory before it was written (13-17 MB a fill of WipEout HD's menu
 * particle field, far past the caches). Smaller outputs are written in
 * place and stay in the cache for the upload that follows. */
#ifndef RSX_FETCH_STREAM_BYTES
#define RSX_FETCH_STREAM_BYTES (1u << 20)
#endif

/* `bytes` (a multiple of 16) from src to dst past the cache where there
 * are such stores and dst is 16-byte aligned; otherwise memcpy. 1 when
 * streamed (the caller fences once at the end). */
static int rsx_fetch_stream(u8* dst, const u8* src, size_t bytes)
{
#if RSX_FETCH_HAVE_STREAM
    if (!((uintptr_t)dst & 15u)) {
        for (size_t i = 0; i < bytes; i += 16u)
            _mm_stream_si128((__m128i*)(void*)(dst + i),
                             _mm_loadu_si128((const __m128i*)(const void*)(src + i)));
        return 1;
    }
#endif
    memcpy(dst, src, bytes);
    return 0;
}

/* One fetched attribute of rsx_vertex_fetch_many: what its loop needs, set up
 * once per draw, the element its last vertex read and that element's value
 * (float bits). */
typedef struct {
    const u8* base;
    u32 attr, first, span, fstride, kernel, group, prev;
    int per_vertex, table;
    u32 val[4];
} rsx_fetch_slot;

/* The rule an element follows from a reference; attributes that share one
 * share the elements, computed once per block. */
typedef struct {
    u64 recip;
    u32 frequency, modulo;
    int plain;
} rsx_fetch_group;

/* One value, 16 bytes: a vector register where the compiler has the type,
 * so a repeat is one store (as four words it was four, and spills).
 * RSX_FETCH_NO_VECTOR_EXT builds the four-word form (the tests build both). */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(RSX_FETCH_NO_VECTOR_EXT)
typedef u32 rsx_fetch_q __attribute__((vector_size(16)));
#define RSX_QW(q, c) (q)[c]
#else
typedef struct { u32 w[4]; } rsx_fetch_q;
#define RSX_QW(q, c) (q).w[c]
#endif

/* The stable-range loop for one attribute and one vertex type, over the
 * block's `nb` vertices (elements `el`, output `o` on): DECODE reads `src`
 * into `val` (pre-set to 0,0,0,1, as float bits) for its components.
 * Elements outside the stable range take the one-vertex path. A vertex
 * reading the same element as the one before (a divided frequency: one
 * particle's record for its four corners) takes that vertex's value again
 * instead of decoding, from `val`, which the slot carries from block to
 * block. */
#define RSX_FETCH_LOOP(DECODE)                                                  \
    do {                                                                        \
        u32 prev = s->prev;                                                     \
        rsx_fetch_q val;                                                        \
        memcpy(&val, s->val, 16u);                                              \
        for (u32 k = 0; k < nb; k++, o += stride) {                             \
            const u32 element = el[k];                                          \
            if (element != prev) {                                              \
                prev = element;                                                 \
                if (element - first > span) {                                   \
                    if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i0 + k], \
                                                     (float*)o)) return 0;      \
                    memcpy(&val, o, 16u);                                       \
                    continue;                                                   \
                }                                                               \
                const u8* src = base + (u64)(element - first) * fstride;        \
                RSX_QW(val, 0) = RSX_QW(val, 1) = RSX_QW(val, 2) = 0u;          \
                RSX_QW(val, 3) = 0x3F800000u;                                   \
                DECODE;                                                         \
            }                                                                   \
            memcpy(o, &val, 16u);                                               \
        }                                                                       \
        s->prev = prev;                                                         \
        memcpy(s->val, &val, 16u);                                              \
    } while (0)

/* Components c < N of one element, each loop with N fixed. */
#define RSX_DEC_FLOAT(N)   for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    ((u32)src[c * 4] << 24) | ((u32)src[c * 4 + 1] << 16) | ((u32)src[c * 4 + 2] << 8) | src[c * 4 + 3]
#define RSX_DEC_HALF(N)    for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    rsx_compact_f16_bits(((u32)src[c * 2] << 8) | src[c * 2 + 1])
#ifndef RSX_VERTEX_FETCH_UNORM8_CONTROL
#define RSX_DEC_UNORM8(N)  for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    rsx_fetch_fbits(rsx_unorm8_value[src[c]])
#else   /* the test's control: one table entry an ulp off */
#define RSX_DEC_UNORM8(N)  for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    rsx_fetch_fbits(rsx_unorm8_value[src[c]]) + (src[c] == 77u)
#endif
#define RSX_DEC_UINT8(N)   for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    rsx_fetch_fbits((float)src[c])
#define RSX_DEC_SNORM16(N) for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    rsx_fetch_fbits((s16)((src[c * 2] << 8) | src[c * 2 + 1]) / 32767.0f)
#define RSX_DEC_SINT16(N)  for (u32 c = 0; c < (N); c++) RSX_QW(val, c) = \
    rsx_fetch_fbits((float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]))

/* kernel = (type - 1) * 4 + components - 1 */
#define RSX_FETCH_CASES(TYPE, DEC)                                             \
    case ((TYPE) - 1u) * 4u + 0u: RSX_FETCH_LOOP(DEC(1u)); break;              \
    case ((TYPE) - 1u) * 4u + 1u: RSX_FETCH_LOOP(DEC(2u)); break;              \
    case ((TYPE) - 1u) * 4u + 2u: RSX_FETCH_LOOP(DEC(3u)); break;              \
    case ((TYPE) - 1u) * 4u + 3u: RSX_FETCH_LOOP(DEC(4u)); break;

int rsx_vertex_fetch_many(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    if (!plan || (!refs && count) || (!out && plan->layout.stride && count))
        return 0;
    const u32 stride = plan->layout.stride;
    const u32 n_slots = plan->layout.count;
    rsx_fetch_slot slots[RSX_DSP_NUM_VERTEX_ATTR];
    rsx_fetch_group groups[RSX_DSP_NUM_VERTEX_ATTR];
    u32 n_groups = 0;
    u32 table[RSX_DSP_NUM_VERTEX_ATTR][RSX_FETCH_TABLE ? RSX_FETCH_TABLE : 1u][4];
    for (u32 slot = 0; slot < n_slots; slot++) {
        rsx_fetch_slot* s = &slots[slot];
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        const u32 type = fetch->desc.type;
        s->attr = attr;
        s->base = fetch->stable_base;
        s->prev = UINT_MAX;
        s->table = 0;
        memset(s->val, 0, sizeof s->val);
        /* No stable range, no array, or a type without a loop of its own
         * (RSX_VTX_TYPE_CMP32 is one packed word, whatever the size): the
         * one-vertex path. */
        s->per_vertex = !type || !fetch->desc.size || !s->base ||
                        type < RSX_VTX_TYPE_SNORM16 || type > RSX_VTX_TYPE_UINT8 ||
                        type == RSX_VTX_TYPE_CMP32;
        if (s->per_vertex)
            continue;
        s->first = fetch->stable_first;
        s->span = fetch->stable_last - s->first;
        s->fstride = fetch->stride;
        const u32 n = fetch->desc.size < 4 ? fetch->desc.size : 4;
        s->kernel = (type - 1u) * 4u + (n - 1u);
        rsx_fetch_group gr;
        gr.frequency = fetch->desc.frequency;
        gr.modulo = (plan->divider_mask >> attr) & 1u;
        gr.plain = rsx_vertex_freq_plain(gr.frequency, gr.modulo);
        gr.recip = rsx_fetch_freq_recip(gr.frequency, gr.plain);
        if (gr.plain) gr.frequency = gr.modulo = 0;   /* one rule, whatever the two */
        u32 g = 0;
        while (g < n_groups &&
               (groups[g].plain != gr.plain || groups[g].frequency != gr.frequency ||
#ifndef RSX_VERTEX_FETCH_GROUP_CONTROL   /* the test's control: modulo and division share */
                groups[g].modulo != gr.modulo))
#else
                0))
#endif
            g++;
        if (g == n_groups) groups[n_groups++] = gr;
        s->group = g;
        /* A short range: its elements decoded here, once, by the one-element
         * decoder (the values the loops give). Every element of it is in the
         * span _prepare mapped. */
        if (s->span < RSX_FETCH_TABLE) {
            s->table = 1;
            for (u32 e = 0; e <= s->span; e++) {
                float v[4];
                rsx_vertex_decode_element(type, fetch->desc.size,
                                          s->base + (u64)e * s->fstride, v);
                memcpy(table[slot][e], v, 16u);
            }
        }
    }
    /* Vertex blocks, every attribute of one block before the next: the
     * block's vertices stay in the cache while each attribute is written
     * into them, so the output is written once. One attribute after the
     * other over the whole draw read and wrote every line of it once per
     * attribute: 8-12 ms for the 13-17 MB of WipEout HD's menu particle
     * field. Each block's elements first, one array per rule, then the
     * attributes over them. */
    u32 elements[RSX_DSP_NUM_VERTEX_ATTR][RSX_VERTEX_FETCH_BLOCK];
    _Alignas(64) u8 block[RSX_VERTEX_FETCH_BLOCK * RSX_DSP_NUM_VERTEX_ATTR * 16u];
    const int stream = RSX_FETCH_HAVE_STREAM && (u64)count * stride >= RSX_FETCH_STREAM_BYTES;
    int streamed = 0;
    for (u32 i0 = 0, i1; i0 < count; i0 = i1) {
        i1 = count - i0 > RSX_VERTEX_FETCH_BLOCK ? i0 + RSX_VERTEX_FETCH_BLOCK : count;
        const u32 nb = i1 - i0;
        const rsx_vertex_ref* const r = refs + i0;
        u8* const dst = stream ? block : out + (size_t)i0 * stride;
        for (u32 g = 0; g < n_groups; g++) {
            u32* const el = elements[g];
            if (groups[g].plain) {
                for (u32 k = 0; k < nb; k++)
                    el[k] = (r[k].vertex_id + r[k].base_index) & 0x000FFFFFu;
            } else {
                const u32 frequency = groups[g].frequency, modulo = groups[g].modulo;
                const u64 recip = groups[g].recip;
                /* Every id of the block below 2^20 (their OR is): the
                 * multiply of rsx_fetch_freq_element for all of them, in a
                 * loop without a branch (recip < 2^32 here: frequency >= 2). */
                u32 any = 0;
                for (u32 k = 0; k < nb; k++) any |= r[k].vertex_id;
#ifdef RSX_VERTEX_FETCH_ELEMENT_CONTROL   /* the test's control: ids past 2^20 multiplied too */
                any = 0;
#endif
                if (recip && any < 0x100000u) {
                    const u32 rc = (u32)recip;
                    if (modulo)
                        for (u32 k = 0; k < nb; k++)
                            el[k] = r[k].vertex_id -
                                    (u32)(((u64)r[k].vertex_id * rc) >> 32) * frequency;
                    else
                        for (u32 k = 0; k < nb; k++)
                            el[k] = (u32)(((u64)r[k].vertex_id * rc) >> 32);
                } else {
                    for (u32 k = 0; k < nb; k++)
                        el[k] = rsx_fetch_freq_element(r[k].vertex_id, r[k].base_index,
                                                       frequency, modulo, recip);
                }
            }
        }
        for (u32 slot = 0; slot < n_slots; slot++) {
            rsx_fetch_slot* s = &slots[slot];
            const u32 attr = s->attr;
            u8* o = dst + slot * 16u;
            if (s->per_vertex) {
                for (u32 k = 0; k < nb; k++, o += stride)
                    if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i0 + k], (float*)o))
                        return 0;
                continue;
            }
            const u32* const el = elements[s->group];
            const u32 first = s->first, span = s->span;
            if (s->table) {
                /* No element repeats here: a copy costs what a repeat does. */
                u32 (*const tab)[4] = table[slot];
                for (u32 k = 0; k < nb; k++, o += stride) {
                    const u32 d = el[k] - first;
#ifdef RSX_VERTEX_FETCH_TABLE_CONTROL   /* the test's control: the next element's value */
                    if (d < span) { memcpy(o, tab[d + 1u], 16u); continue; }
#endif
                    if (d <= span) memcpy(o, tab[d], 16u);
                    else if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i0 + k], (float*)o))
                        return 0;
                }
                continue;
            }
            const u8* const base = s->base;
            const u32 fstride = s->fstride;
            switch (s->kernel) {
            RSX_FETCH_CASES(RSX_VTX_TYPE_SNORM16, RSX_DEC_SNORM16)
            RSX_FETCH_CASES(RSX_VTX_TYPE_FLOAT, RSX_DEC_FLOAT)
            RSX_FETCH_CASES(RSX_VTX_TYPE_HALF, RSX_DEC_HALF)
            RSX_FETCH_CASES(RSX_VTX_TYPE_UNORM8, RSX_DEC_UNORM8)
            RSX_FETCH_CASES(RSX_VTX_TYPE_SINT16, RSX_DEC_SINT16)
            RSX_FETCH_CASES(RSX_VTX_TYPE_UINT8, RSX_DEC_UINT8)
            default:
                return 0;   /* not reached: per_vertex takes every other type */
            }
        }
        if (stream)
            streamed |= rsx_fetch_stream(out + (size_t)i0 * stride, block, (size_t)nb * stride
#ifdef RSX_VERTEX_FETCH_STREAM_CONTROL   /* the test's control: a block's last 16 bytes left out */
                                         - 16u
#endif
                                         );
#ifdef RSX_VERTEX_FETCH_BLOCK_CONTROL   /* the test's control: a wrong block step */
        i1++;
#endif
    }
#if RSX_FETCH_HAVE_STREAM
    if (streamed)
        _mm_sfence();
#else
    (void)streamed;
#endif
    return 1;
}
#undef RSX_FETCH_CASES
#undef RSX_DEC_FLOAT
#undef RSX_DEC_HALF
#undef RSX_DEC_UNORM8
#undef RSX_DEC_UINT8
#undef RSX_DEC_SNORM16
#undef RSX_DEC_SINT16
#undef RSX_FETCH_LOOP
#undef RSX_QW

int rsx_vertex_shader_fetch_build(
    rsx_vertex_shader_fetch* out, const rsx_vertex_fetch_plan* plan,
    u32 lo, u32 hi, u32 base_index, u32 max_bytes)
{
    if (!out || !plan || plan->inline_data || !plan->guest_ptr || hi < lo)
        return 0;
    u32 hdr[4 * (1 + 3 * RSX_DSP_NUM_VERTEX_ATTR)];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = out->raw_ids ? 0u : lo;
    hdr[1] = base_index;
    struct { u32 loc, start, end, pos; } r[RSX_DSP_NUM_VERTEX_ATTR];
    u32 n = 0, at_start[RSX_DSP_NUM_VERTEX_ATTR], at_range[RSX_DSP_NUM_VERTEX_ATTR];
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        const rsx_vertex_fetch_attr* f = &plan->attr[attr];
        u32* d = hdr + 4u * (1u + 3u * attr);
        memcpy(d + 8, f->default_value, 16);
        at_range[attr] = ~0u;
        if (!(plan->layout.mask >> attr & 1u)) continue;
        if (rsx_vertex_attr_uses_default(f) || !f->elem_size) {
            if (attr == 0 && f->desc.type && f->desc.size) return 0;
            continue;
        }
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        const u32 freq = f->desc.frequency;
        u32 first, last, mode;
        if (rsx_vertex_freq_plain(freq, modulo)) {
            if ((u64)hi + base_index > 0x000FFFFFu) return 0;
            first = lo + base_index; last = hi + base_index; mode = 1;
        } else if (modulo) {
            first = 0; last = hi < freq - 1u ? hi : freq - 1u; mode = 2;
        } else {
            first = lo / freq; last = hi / freq; mode = 3;
        }
        const u64 prefix = rsx_dsp_resolve_vertex_offset(plan->base_offset, f->desc.offset);
        const u64 start = prefix + (u64)first * f->stride;
        const u64 end = prefix + (u64)last * f->stride + f->elem_size;
        if (end > 0x100000000ull) return 0;
        d[0] = 0; d[1] = first; d[2] = f->stride;
        d[3] = f->desc.type | (f->desc.size & 15u) << 4 | mode << 8;
        d[4] = freq; d[5] = last;
        at_start[attr] = (u32)start;
        /* Attributes in one buffer share one copy (interleaved arrays). */
        const u32 s4 = (u32)start & ~3u;
        u32 k = 0;
        for (; k < n; k++)
            if (r[k].loc == f->desc.location && s4 <= r[k].end && end >= r[k].start) {
                if (s4 < r[k].start) r[k].start = s4;
                if (end > r[k].end) r[k].end = (u32)end;
                break;
            }
        if (k == n) { r[n].loc = f->desc.location; r[n].start = s4; r[n].end = (u32)end; n++; }
        at_range[attr] = k;
    }
    /* Merging can join ranges that were apart when first seen. */
    for (int again = 1; again; ) {
        again = 0;
        for (u32 a = 0; a < n && !again; a++)
            for (u32 b = a + 1; b < n && !again; b++)
                if (r[a].loc == r[b].loc && r[b].start <= r[a].end && r[b].end >= r[a].start) {
                    if (r[b].start < r[a].start) r[a].start = r[b].start;
                    if (r[b].end > r[a].end) r[a].end = r[b].end;
                    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
                        if (at_range[attr] == b) at_range[attr] = a;
                        else if (at_range[attr] != ~0u && at_range[attr] > b) at_range[attr]--;
                    }
                    memmove(&r[b], &r[b + 1], (n - b - 1) * sizeof r[0]);
                    n--;
                    again = 1;
                }
    }
    u64 size = RSX_VFETCH_HEADER_BYTES;
    for (u32 k = 0; k < n; k++) {
        r[k].pos = (u32)size;
        size += ((u64)r[k].end - r[k].start + 3u) & ~3ull;
        if (size > max_bytes) return 0;
    }
    size += 8u;
    out->bytes = out->stage ? (u8*)out->stage(out->stage_user, (u32)size) : NULL;
    if (!out->bytes) {
        if (size > out->cap) {
            u8* b = (u8*)realloc(out->own, (size_t)size);
            if (!b) return 0;
            out->own = b;
            out->cap = (u32)size;
        }
        out->bytes = out->own;
    }
    for (u32 k = 0; k < n; k++) {
        const u32 bytes = r[k].end - r[k].start;
        const u8* src = plan->guest_ptr(plan->guest_user, r[k].loc, r[k].start, bytes);
        if (!src) return 0;
        memcpy(out->bytes + r[k].pos, src, bytes);
        memset(out->bytes + r[k].pos + bytes, 0, ((bytes + 3u) & ~3u) - bytes);
    }
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++)
        if (at_range[attr] != ~0u)
            hdr[4u * (1u + 3u * attr)] = r[at_range[attr]].pos + (at_start[attr] - r[at_range[attr]].start);
    memcpy(out->bytes, hdr, sizeof hdr);
    memset(out->bytes + size - 8u, 0, 8u);
    out->size = (u32)size;
    return 1;
}

void rsx_vertex_shader_fetch_free(rsx_vertex_shader_fetch* out)
{
    if (!out) return;
    free(out->own);
    memset(out, 0, sizeof *out);
}

static u64 rsx_vertex_remap_hash(u64 value)
{
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33;
    return value;
}

int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    if (!remap || (!refs && count) || !unique_count)
        return 0;
    *unique_count = count;
    if (!count)
        return 1;

    if (count > remap->occurrence_capacity) {
        u32* occurrences = (u32*)realloc(
            remap->occurrence_to_unique, (size_t)count * sizeof(u32));
        if (!occurrences)
            return 0;
        remap->occurrence_to_unique = occurrences;
        remap->occurrence_capacity = count;
    }

    if (count > UINT_MAX / 2u)
        return 0;
    u32 slot_capacity = 16u;
    const u32 required_slots = count * 2u;
    while (slot_capacity < required_slots) {
        if (slot_capacity > UINT_MAX / 2u)
            return 0;
        slot_capacity *= 2u;
    }
    if (slot_capacity > remap->slot_capacity) {
        rsx_vertex_remap_slot* slots = (rsx_vertex_remap_slot*)realloc(
            remap->slots, (size_t)slot_capacity * sizeof(*slots));
        if (!slots)
            return 0;
        remap->slots = slots;
        remap->slot_capacity = slot_capacity;
        memset(remap->slots, 0,
               (size_t)remap->slot_capacity * sizeof(*remap->slots));
        remap->generation = 1u;
    } else {
        remap->generation++;
        if (!remap->generation) {
            memset(remap->slots, 0,
                   (size_t)remap->slot_capacity * sizeof(*remap->slots));
            remap->generation = 1u;
        }
    }

    u32 unique = 0;
    const u32 mask = remap->slot_capacity - 1u;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        const u64 key = ((u64)ref.base_index << 32) | ref.vertex_id;
        u32 slot_index = (u32)rsx_vertex_remap_hash(key) & mask;
        for (;;) {
            rsx_vertex_remap_slot* slot = &remap->slots[slot_index];
            if (slot->generation != remap->generation) {
                slot->key = key;
                slot->value = unique;
                slot->generation = remap->generation;
                refs[unique] = ref;
                remap->occurrence_to_unique[occurrence] = unique;
                unique++;
                break;
            }
            if (slot->key == key) {
                remap->occurrence_to_unique[occurrence] = slot->value;
                break;
            }
            slot_index = (slot_index + 1u) & mask;
        }
    }
    *unique_count = unique;
    return 1;
}

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence)
{
    return remap && occurrence < remap->occurrence_capacity
        ? remap->occurrence_to_unique[occurrence] : occurrence;
}

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap)
{
    if (!remap)
        return;
    free(remap->occurrence_to_unique);
    free(remap->slots);
    memset(remap, 0, sizeof(*remap));
}

int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed)
{
    if (!indexed)
        return 0;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        *indexed = refs_remapped != 0;
        return 1;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_QUADS:
        *indexed = 1;
        return 1;
    default:
        *indexed = 0;
        return 0;
    }
}
