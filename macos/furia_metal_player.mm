// Pure native Metal Player for macOS (furia_metal_player.h).
//
// Translates the RSX HLSL stored inside data/*.rec directly into Metal Shading
// Language (MSL) at runtime, builds Metal render pipelines, and executes each
// frame in a single MTLCommandBuffer with:
//   - clear folding (MTLLoadActionClear directly into the consuming draw),
//   - automatic render pass coalescing (501 glitch strips, band + scanlines, etc.),
//   - dead depth attachment elimination (draw 1),
//   - zero-copy ping-pong texture swaps (trail snapshot 0x6<->0xa, glow carry 0xc<->0x10),
//   - zero-copy mip-slice texture views for glitch chain COPY_TARGETs,
//   - lazy allocation of optional glitch / start-effect chain targets,
//   - full Apple Silicon lossless framebuffer compression (no unnecessary
//     MTLTextureUsagePixelFormatView on targets without sRGB views).
#import "furia_metal_player.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "../tools/recorder/fury_rec.h"

#include <mach/mach.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

// ---- FURY_MEM_LOG & FURY_TIME_LOG hooks (matching src/player.cpp) -----------

FILE* fury_mem_log()
{
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        if (const char* p = getenv("FURY_MEM_LOG")) f = fopen(p, "a");
    }
    return f;
}

size_t fury_private_bytes()
{
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return (size_t)info.phys_footprint;
}

double fury_dedicated_bytes() { return -1; }

void fury_mem_stage(const char* what)
{
    FILE* f = fury_mem_log();
    if (!f) return;
    static size_t last = 0;
    const size_t now = fury_private_bytes();
    fprintf(f, "stage %-52s private %8.1f MB (%+7.1f)\n", what, now / 1048576.0,
            ((double)now - (double)last) / 1048576.0);
    fflush(f);
    last = now;
}

void (*fury_time_mark)(const char* what, bool step) = nullptr;

static FILE* fury_time_log()
{
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        if (const char* p = getenv("FURY_TIME_LOG")) f = fopen(p, "a");
    }
    return f;
}

bool fury_time_on() { return fury_time_mark || fury_time_log(); }

static std::chrono::steady_clock::time_point g_time_last = std::chrono::steady_clock::now();

void fury_time_stage(const char* what)
{
    if (fury_time_mark) { fury_time_mark(what, true); return; }
    FILE* f = fury_time_log();
    if (!f) return;
    const auto now = std::chrono::steady_clock::now();
    fprintf(f, "time %8.2f ms  %s\n",
            std::chrono::duration<double, std::milli>(now - g_time_last).count(), what);
    fflush(f);
    g_time_last = std::chrono::steady_clock::now();
}

void fury_time_note(const char* what)
{
    if (fury_time_mark) { fury_time_mark(what, false); return; }
    FILE* f = fury_time_log();
    if (!f) return;
    const auto t0 = std::chrono::steady_clock::now();
    fprintf(f, "              %s\n", what);
    fflush(f);
    g_time_last += std::chrono::steady_clock::now() - t0;
}

// ---- Gpu (Metal device + queue + optional binary archive) -------------------

bool Gpu::init(bool want_surface, std::string& err)
{
    (void)want_surface;
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        // Prefer discrete or Apple Silicon GPU over a slow integrated fallback when multiple exist.
        NSArray<id<MTLDevice>>* all = MTLCopyAllDevices();
        for (id<MTLDevice> d in all) {
            if (!d.isHeadless && !d.isLowPower) { dev = d; break; }
        }
        if (!dev) dev = MTLCreateSystemDefaultDevice();
        if (!dev && all.count > 0) dev = all[0];
        if (!dev) {
            err = "no Metal GPU device available";
            return false;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            err = "failed to create Metal command queue";
            return false;
        }
        device = (__bridge_retained void*)dev;
        queue = (__bridge_retained void*)q;
        device_name = dev.name ? dev.name.UTF8String : "Metal GPU";
        is_low_power = dev.isLowPower;
        is_removable = dev.isRemovable;
        if (@available(macOS 10.15, *)) {
            has_unified_memory = dev.hasUnifiedMemory;
            is_apple_silicon = [dev supportsFamily:MTLGPUFamilyApple1];
        } else {
            has_unified_memory = dev.isLowPower;
            is_apple_silicon = false;
        }
        return true;
    }
}

void Gpu::open_binary_cache(const std::string& path)
{
    bin_archive_path = path;
    bin_archive_dirty = false;
    if (@available(macOS 11.0, *)) {
        @autoreleasepool {
            id<MTLDevice> dev = (__bridge id<MTLDevice>)device;
            if (!dev) return;
            MTLBinaryArchiveDescriptor* desc = [[MTLBinaryArchiveDescriptor alloc] init];
            NSString* ns = [NSString stringWithUTF8String:path.c_str()];
            if ([[NSFileManager defaultManager] fileExistsAtPath:ns]) {
                desc.url = [NSURL fileURLWithPath:ns];
            }
            NSError* err = nil;
            id<MTLBinaryArchive> arch = [dev newBinaryArchiveWithDescriptor:desc error:&err];
            if (!arch && desc.url) {
                desc.url = nil;
                arch = [dev newBinaryArchiveWithDescriptor:desc error:&err];
            }
            if (arch) bin_archive = (__bridge_retained void*)arch;
        }
    }
}

void Gpu::save_binary_cache()
{
    if (!bin_archive || !bin_archive_dirty || bin_archive_path.empty()) return;
    if (@available(macOS 11.0, *)) {
        @autoreleasepool {
            id<MTLBinaryArchive> arch = (__bridge id<MTLBinaryArchive>)bin_archive;
            NSString* ns = [NSString stringWithUTF8String:bin_archive_path.c_str()];
            NSError* err = nil;
            if ([arch serializeToURL:[NSURL fileURLWithPath:ns] error:&err]) {
                bin_archive_dirty = false;
            }
        }
    }
}

void Gpu::destroy()
{
    save_binary_cache();
    if (bin_archive) { CFRelease(bin_archive); bin_archive = nullptr; }
    if (queue) { CFRelease(queue); queue = nullptr; }
    if (device) { CFRelease(device); device = nullptr; }
}

// ---- RSX render state enums & Metal mappings --------------------------------

namespace {

enum {
    RS_ALPHA_TEST, RS_ALPHA_FUNC, RS_ALPHA_REF, RS_ALPHA_REF_FMT, RS_BLEND, RS_SF_RGB, RS_DF_RGB,
    RS_SF_A, RS_DF_A, RS_EQ_RGB, RS_EQ_A, RS_DEPTH_TEST, RS_DEPTH_WRITE, RS_DEPTH_FUNC, RS_CULL,
    RS_CULL_FACE, RS_FRONT_FACE, RS_COLOR_MASK, RS_COLOR_MASK_MRT, RS_BLEND_MRT, RS_RT_FP16,
    RS_STENCIL, RS_STENCIL2, RS_DEPTH_BOUNDS, RS_S_FUNC, RS_S_FUNC_MASK, RS_S_WRITE_MASK, RS_S_FAIL,
    RS_S_ZFAIL, RS_S_ZPASS, RS_BS_FUNC, RS_BS_FAIL, RS_BS_ZFAIL, RS_BS_ZPASS
};

MTLBlendFactor gcm_blend_factor(uint32_t f)
{
    switch (f) {
    case 0x0000: return MTLBlendFactorZero;
    case 0x0001: return MTLBlendFactorOne;
    case 0x0300: return MTLBlendFactorSourceColor;
    case 0x0301: return MTLBlendFactorOneMinusSourceColor;
    case 0x0302: return MTLBlendFactorSourceAlpha;
    case 0x0303: return MTLBlendFactorOneMinusSourceAlpha;
    case 0x0304: return MTLBlendFactorDestinationAlpha;
    case 0x0305: return MTLBlendFactorOneMinusDestinationAlpha;
    case 0x0306: return MTLBlendFactorDestinationColor;
    case 0x0307: return MTLBlendFactorOneMinusDestinationColor;
    case 0x0308: return MTLBlendFactorSourceAlphaSaturated;
    case 0x8001: return MTLBlendFactorBlendColor;
    case 0x8002: return MTLBlendFactorOneMinusBlendColor;
    case 0x8003: return MTLBlendFactorBlendAlpha;
    case 0x8004: return MTLBlendFactorOneMinusBlendAlpha;
    default:     return MTLBlendFactorOne;
    }
}

MTLBlendOperation gcm_blend_op(uint32_t e)
{
    switch (e) {
    case 0x8007: return MTLBlendOperationMin;
    case 0x8008: return MTLBlendOperationMax;
    case 0x800A: return MTLBlendOperationSubtract;
    case 0x800B: return MTLBlendOperationReverseSubtract;
    default:     return MTLBlendOperationAdd;
    }
}

MTLSamplerAddressMode gcm_wrap(uint32_t w)
{
    switch (w & 0xFu) {
    case 1:  return MTLSamplerAddressModeRepeat;
    case 2:  return MTLSamplerAddressModeMirrorRepeat;
    case 4:  return MTLSamplerAddressModeClampToZero;
    default: return MTLSamplerAddressModeClampToEdge;
    }
}

MTLPixelFormat be_format(uint32_t f)
{
    switch (f) {
    case 1:  return MTLPixelFormatR8Unorm;
    case 2:  return MTLPixelFormatRG8Unorm;
    case 3:  return MTLPixelFormatRGBA8Unorm;
    case 4:  return MTLPixelFormatBC1_RGBA;
    case 5:  return MTLPixelFormatBC2_RGBA;
    case 6:  return MTLPixelFormatBC3_RGBA;
    case 7:  return MTLPixelFormatR16Unorm;
    case 8:  return MTLPixelFormatRG16Unorm;
    case 9:  return MTLPixelFormatRG16Float;
    case 10: return MTLPixelFormatRGBA16Float;
    case 11: return MTLPixelFormatR32Float;
    case 12: return MTLPixelFormatRGBA32Float;
    default: return MTLPixelFormatInvalid;
    }
}

MTLPixelFormat srgb_twin(MTLPixelFormat f)
{
    switch (f) {
    case MTLPixelFormatRGBA8Unorm: return MTLPixelFormatRGBA8Unorm_sRGB;
    case MTLPixelFormatBC1_RGBA:   return MTLPixelFormatBC1_RGBA_sRGB;
    case MTLPixelFormatBC2_RGBA:   return MTLPixelFormatBC2_RGBA_sRGB;
    case MTLPixelFormatBC3_RGBA:   return MTLPixelFormatBC3_RGBA_sRGB;
    default:                       return MTLPixelFormatInvalid;
    }
}

bool format_block(MTLPixelFormat f)
{
    return f == MTLPixelFormatBC1_RGBA || f == MTLPixelFormatBC2_RGBA || f == MTLPixelFormatBC3_RGBA ||
           f == MTLPixelFormatBC1_RGBA_sRGB || f == MTLPixelFormatBC2_RGBA_sRGB || f == MTLPixelFormatBC3_RGBA_sRGB;
}

uint32_t format_bytes(MTLPixelFormat f)
{
    switch (f) {
    case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC1_RGBA_sRGB: return 8;
    case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC2_RGBA_sRGB:
    case MTLPixelFormatBC3_RGBA: case MTLPixelFormatBC3_RGBA_sRGB: return 16;
    case MTLPixelFormatR8Unorm: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Unorm: return 2;
    case MTLPixelFormatRGBA16Float: return 8;
    case MTLPixelFormatRGBA32Float: return 16;
    default: return 4;
    }
}

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return false; }
    out.resize((size_t)sz);
    const bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

uint32_t rec_draw_kept(const uint32_t* w, uint32_t bytes)
{
    const uint64_t whole = 16 + (uint64_t)w[1] * w[2] + (uint64_t)w[3] * 4;
    const uint64_t quad = 16 + 4 * (uint64_t)w[2] + 24;
    return bytes == whole ? w[1] : (bytes == quad && w[1] >= 4 && w[3] >= 6 ? 4 : 0);
}

// ---- Exact overwrite_full geometry verifier (from src/player.cpp) -----------

struct VpOperand { char kind = 0; int idx = 0; int sw[4] = {}; };
struct VpStmt { bool pos = false; int idx = 0; bool mul = false; VpOperand a, b, c; std::string mask, swz; };

int vp_comp(char c) { return c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : -1; }

bool vp_operand(std::string s, VpOperand& o)
{
    if (s.size() > 2 && s[0] == '(' && s[1] == '(' && s.back() == ')') s = s.substr(1, s.size() - 2);
    const size_t lb = s.find('['), rb = s.find(']');
    if (s.empty() || s[0] != '(' || lb == std::string::npos || rb == std::string::npos || rb < lb + 2) return false;
    const std::string k = s.substr(1, lb - 1);
    o.kind = k == "v" ? 'v' : k == "vp_c" ? 'c' : k == "r" ? 'r' : 0;
    if (!o.kind) return false;
    o.idx = 0;
    for (size_t i = lb + 1; i < rb; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        o.idx = o.idx * 10 + (s[i] - '0');
    }
    if (s.compare(rb, 3, "]).") != 0 || s.size() != rb + 7) return false;
    for (int i = 0; i < 4; i++)
        if ((o.sw[i] = vp_comp(s[rb + 3 + i])) < 0) return false;
    return (o.kind != 'v' || o.idx < 16) && (o.kind != 'c' || o.idx < 514) && (o.kind != 'r' || o.idx < 32);
}

size_t vp_close(const std::string& s, size_t at)
{
    int depth = 0;
    for (size_t i = at; i < s.size(); i++) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')' && --depth == 0) return i;
    }
    return std::string::npos;
}

bool vp_expr(const std::string& e, VpStmt& st)
{
    if (e.compare(0, 7, "vp_mul(") == 0) {
        const size_t close = vp_close(e, 6);
        if (close == std::string::npos || e.compare(close, 2, ")+") != 0) return false;
        size_t comma = std::string::npos;
        int depth = 0;
        for (size_t i = 7; i < close; i++) {
            if (e[i] == '(') depth++;
            else if (e[i] == ')') depth--;
            else if (e[i] == ',' && depth == 0) { comma = i; break; }
        }
        if (comma == std::string::npos) return false;
        st.mul = true;
        return vp_operand(e.substr(7, comma - 7), st.a) && vp_operand(e.substr(comma + 1, close - comma - 1), st.b) &&
               vp_operand(e.substr(close + 2), st.c);
    }
    st.mul = false;
    return vp_operand(e, st.a);
}

bool vp_position_program(const std::string& hlsl, std::vector<VpStmt>& out)
{
    const std::string head = "cc[1] = (float4)0;", tail = "VSOutput Out;";
    size_t at = hlsl.find(head);
    const size_t end = at == std::string::npos ? at : hlsl.find(tail, at);
    if (end == std::string::npos) return false;
    if (hlsl.find("float4 _p = o[0];", end) == std::string::npos ||
        hlsl.find("Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);", end) == std::string::npos)
        return false;
    at += head.size();
    auto ws = [&] { while (at < end && (hlsl[at] == ' ' || hlsl[at] == '\n' || hlsl[at] == '\r' || hlsl[at] == '\t')) at++; };
    auto lit = [&](const char* s) { const size_t n = strlen(s); if (hlsl.compare(at, n, s) != 0) return false; at += n; return true; };
    for (;;) {
        ws();
        if (at >= end) break;
        const size_t open = at + strlen("{ float4 _v = (float4)");
        if (!lit("{ float4 _v = (float4)(")) return false;
        const size_t close = vp_close(hlsl, open);
        if (close == std::string::npos || close > end) return false;
        const std::string expr = hlsl.substr(open + 1, close - open - 1);
        at = close + 1;
        if (!lit(";")) return false;
        ws();
        VpStmt st;
        const bool o = hlsl.compare(at, 2, "o[") == 0, r = hlsl.compare(at, 2, "r[") == 0;
        if (!o && !r) return false;
        at += 2;
        int idx = 0, digits = 0;
        while (at < end && hlsl[at] >= '0' && hlsl[at] <= '9') { idx = idx * 10 + (hlsl[at++] - '0'); digits++; }
        if (!digits || !lit("].")) return false;
        while (at < end && vp_comp(hlsl[at]) >= 0) st.mask += hlsl[at++];
        if (!lit(" = _v.")) return false;
        while (at < end && vp_comp(hlsl[at]) >= 0) st.swz += hlsl[at++];
        if (!lit(";")) return false;
        ws();
        if (!lit("}")) return false;
        if (st.mask.empty() || st.mask.size() != st.swz.size()) return false;
        if (o && idx != 0) continue;
        if (r && idx >= 32) return false;
        st.pos = o; st.idx = idx;
        if (!vp_expr(expr, st)) return false;
        out.push_back(st);
    }
    return true;
}

bool check_overwrite_full(const rec_pipeline& r, const std::string& hlsl,
                          const uint8_t* verts, uint32_t nv, uint32_t stride, uint32_t ni,
                          const uint8_t* vs, uint32_t vs_n,
                          float vpx, float vpy, float vpw, float vph, uint32_t rw, uint32_t rh)
{
    std::vector<VpStmt> prog;
    if (!vp_position_program(hlsl, prog)) return false;
    if (!vs || vs_n < 514 * 16) return false;
    if (ni != 6 || nv < 4 || stride < 16 || stride % 4) return false;
    if (!(vpw > 0.0f && vph > 0.0f)) return false;
    int slot_of[16];
    for (int k = 0; k < 16; k++) {
        slot_of[k] = -1;
        if (hlsl.find("v[" + std::to_string(k) + "]=input.a" + std::to_string(k) + ";") == std::string::npos) continue;
        for (uint32_t s = 0; s < r.layout_count && s < 16; s++)
            if (r.layout_attrs[s] == (uint8_t)k) slot_of[k] = (int)s;
        if (slot_of[k] < 0 || (uint32_t)slot_of[k] * 16 + 16 > stride) return false;
    }
    const float (*c)[4] = (const float (*)[4])vs;
    const uint32_t* idx = (const uint32_t*)(verts + (size_t)nv * stride);
    double wx[6], wy[6];
    for (int i = 0; i < 6; i++) {
        const uint32_t k = idx[i];
        if (k >= nv) return false;
        float v[16][4], R[32][4] = {}, o0[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        for (int a = 0; a < 16; a++) {
            v[a][0] = v[a][1] = v[a][2] = 0.0f; v[a][3] = 1.0f;
            if (slot_of[a] >= 0) memcpy(v[a], verts + (size_t)k * stride + slot_of[a] * 16, 16);
        }
        auto get = [&](const VpOperand& op, float out[4]) {
            const float* src = op.kind == 'v' ? v[op.idx] : op.kind == 'c' ? c[op.idx] : R[op.idx];
            for (int j = 0; j < 4; j++) out[j] = src[op.sw[j]];
        };
        for (const VpStmt& st : prog) {
            float val[4], b[4], d[4];
            get(st.a, val);
            if (st.mul) {
                get(st.b, b); get(st.c, d);
                for (int j = 0; j < 4; j++) {
                    const float m = (val[j] == 0.0f || b[j] == 0.0f) ? 0.0f : val[j] * b[j];
                    val[j] = m + d[j];
                }
            }
            float* dst = st.pos ? o0 : R[st.idx];
            for (size_t j = 0; j < st.mask.size(); j++) dst[vp_comp(st.mask[j])] = val[vp_comp(st.swz[j])];
        }
        const float w = o0[3];
        float X[3];
        for (int j = 0; j < 3; j++) X[j] = o0[j] * c[512][j] + w * c[513][j];
        if (!(w > 0.0f) || !(X[2] >= 0.0f && X[2] <= w) || !std::isfinite(X[0]) || !std::isfinite(X[1])) return false;
        wx[i] = vpx + ((double)X[0] / w + 1.0) * vpw * 0.5;
        wy[i] = vpy + ((double)X[1] / w + 1.0) * vph * 0.5;
    }
    double xs[2], ys[2];
    int nx = 0, ny = 0;
    for (int i = 0; i < 6; i++) {
        bool seen = false;
        for (int j = 0; j < nx; j++) seen |= xs[j] == wx[i];
        if (!seen) { if (nx == 2) return false; xs[nx++] = wx[i]; }
        seen = false;
        for (int j = 0; j < ny; j++) seen |= ys[j] == wy[i];
        if (!seen) { if (ny == 2) return false; ys[ny++] = wy[i]; }
    }
    if (nx != 2 || ny != 2) return false;
    auto corner = [&](int i) { return (wx[i] == xs[1] ? 1 : 0) | (wy[i] == ys[1] ? 2 : 0); };
    int t0 = 0, t1 = 0;
    for (int i = 0; i < 3; i++) { t0 |= 1 << corner(i); t1 |= 1 << corner(3 + i); }
    auto bits = [](int m) { int n = 0; for (; m; m &= m - 1) n++; return n; };
    const int shared = t0 & t1;
    if (bits(t0) != 3 || bits(t1) != 3 || (t0 | t1) != 0xF || !(shared == 0x9 || shared == 0x6)) return false;
    const double m = 1.0 / 64.0;
    const double x0 = std::min(xs[0], xs[1]), x1 = std::max(xs[0], xs[1]);
    const double y0 = std::min(ys[0], ys[1]), y1 = std::max(ys[0], ys[1]);
    return x0 <= m && y0 <= m && x1 >= rw - m && y1 >= rh - m;
}

// ---- Deterministic linear-time RSX HLSL -> Metal Shading Language -----------

bool is_ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

void replace_all(std::string& s, const std::string& from, const std::string& to)
{
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

// Replaces `<prefix>[<digits>]` (when not preceded by an identifier char) with
// `<prefix>_<digits>` and records every seen integer index into `used`.
void scalarize_array(std::string& s, const char* prefix, std::set<int>& used)
{
    const size_t plen = strlen(prefix);
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (i + plen + 2 < s.size() && s.compare(i, plen, prefix) == 0 && s[i + plen] == '[' &&
            (i == 0 || !is_ident_char(s[i - 1]))) {
            size_t j = i + plen + 1;
            int val = 0;
            size_t ndig = 0;
            while (j < s.size() && s[j] >= '0' && s[j] <= '9') {
                val = val * 10 + (s[j] - '0');
                j++;
                ndig++;
            }
            if (ndig > 0 && j < s.size() && s[j] == ']') {
                used.insert(val);
                out.append(prefix);
                out.push_back('_');
                out.append(std::to_string(val));
                i = j + 1;
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    s.swap(out);
}

// Replaces C-style vector casts `(float4)(expr)` -> `float4(expr)` and
// `(float4)1.25` -> `float4(1.25)` for float4/float3/float2/int4/uint4.
void rewrite_vector_casts(std::string& s)
{
    static const char* kTypes[] = { "float4", "float3", "float2", "int4", "uint4" };
    for (const char* ty : kTypes) {
        const std::string pat = std::string("(") + ty + ")";
        size_t pos = 0;
        while ((pos = s.find(pat, pos)) != std::string::npos) {
            size_t after = pos + pat.size();
            while (after < s.size() && s[after] == ' ') after++;
            if (after < s.size() && s[after] == '(') {
                s.replace(pos, after - pos, ty);
                pos += strlen(ty);
            } else if (after < s.size() && (s[after] >= '0' && s[after] <= '9')) {
                size_t end = after;
                while (end < s.size() && ((s[end] >= '0' && s[end] <= '9') || s[end] == '.' || s[end] == 'f' || s[end] == 'u'))
                    end++;
                const std::string num = s.substr(after, end - after);
                const std::string rep = std::string(ty) + "(" + num + ")";
                s.replace(pos, end - pos, rep);
                pos += rep.size();
            } else {
                pos += pat.size();
            }
        }
    }
}

// Rewrites `rsx_tex[U].Sample(rsx_samp[S],` -> `rsx_tex_U.sample(rsx_samp_S,`
// and records bit U in `tex_mask`.
void rewrite_tex_samples(std::string& s, uint16_t& tex_mask)
{
    const std::string pat = "rsx_tex[";
    size_t pos = 0;
    while ((pos = s.find(pat, pos)) != std::string::npos) {
        size_t j = pos + pat.size();
        int u = 0, nd = 0;
        while (j < s.size() && s[j] >= '0' && s[j] <= '9') { u = u * 10 + (s[j] - '0'); j++; nd++; }
        const std::string mid = "].Sample(rsx_samp[";
        if (nd > 0 && u < 16 && s.compare(j, mid.size(), mid) == 0) {
            size_t k = j + mid.size();
            int su = 0, nsd = 0;
            while (k < s.size() && s[k] >= '0' && s[k] <= '9') { su = su * 10 + (s[k] - '0'); k++; nsd++; }
            if (nsd > 0 && su < 16 && k + 1 < s.size() && s[k] == ']' && s[k + 1] == ',') {
                tex_mask |= (uint16_t)(1u << u);
                const std::string rep = "rsx_tex_" + std::to_string(u) + ".sample(rsx_samp_" + std::to_string(su) + ",";
                s.replace(pos, (k + 2) - pos, rep);
                pos += rep.size();
                continue;
            }
        }
        pos += pat.size();
    }
}

// Rewrites vector ternary statements `<lhs> = (<cond>) ? <tval> : <fval>;`
// into `<lhs> = select(<fval>, <tval>, <cond>);`.
void rewrite_vector_ternaries(std::string& s)
{
    replace_all(s, "(_o == _o) ? _o : float4(0)", "select(float4(0.0f), _o, _o == _o)");
    // Line-by-line scan for remaining `X = (COND) ? A : B;`
    std::string out;
    out.reserve(s.size() + 64);
    size_t start = 0;
    while (start < s.size()) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) nl = s.size();
        std::string line = s.substr(start, nl - start);
        const size_t qm = line.find(") ? ");
        if (qm != std::string::npos) {
            const size_t eq = line.find(" = (");
            const size_t col = line.find(" : ", qm + 4);
            const size_t semi = line.rfind(';');
            if (eq != std::string::npos && eq < qm && col != std::string::npos && semi != std::string::npos && semi > col) {
                const std::string lhs = line.substr(0, eq);
                const std::string cond = line.substr(eq + 4, qm - (eq + 4));
                const std::string tval = line.substr(qm + 4, col - (qm + 4));
                const std::string fval = line.substr(col + 3, semi - (col + 3));
                line = lhs + " = select(" + fval + ", " + tval + ", " + cond + ");";
            }
        }
        out.append(line);
        if (nl < s.size()) out.push_back('\n');
        start = nl + 1;
    }
    s.swap(out);
}

// Rewrites `_rsx_gamma_input(<expr>, 7u)` -> `_rsx_gamma_input7(<expr>)` so RGB-only
// gamma decodes skip the unused alpha pow() and all 4 runtime bitmask branches.
void rewrite_gamma_input7(std::string& s)
{
    const std::string pat = "_rsx_gamma_input(";
    size_t pos = 0;
    while ((pos = s.find(pat, pos)) != std::string::npos) {
        const size_t open = pos + pat.size() - 1;
        const size_t close = vp_close(s, open);
        if (close == std::string::npos) break;
        if (close >= open + 5 && s.compare(close - 4, 4, ", 7u") == 0) {
            const std::string inner = s.substr(open + 1, (close - 4) - (open + 1));
            const std::string rep = "_rsx_gamma_input7(" + inner + ")";
            s.replace(pos, (close + 1) - pos, rep);
            pos += rep.size();
        } else {
            pos = open + 1;
        }
    }
}

// Component-wise taint check: proves whether vertex shader output `o[1]` (col0) is
// completely independent of per-vertex attribute `v[3]` (billboard corner offset).
bool vs_o1_independent_of_v3(const std::string& hlsl)
{
    const size_t mpos = hlsl.find("main(");
    if (mpos == std::string::npos) return false;
    const size_t end = hlsl.find("VSOutput Out;", mpos);
    if (end == std::string::npos) return false;

    // Bitmask of tainted xyzw components (bits 0..3) for v[0..15], r[0..31], o[0..15], cc[0..1].
    uint8_t tv[16]{}, tr[32]{}, to[16]{}, tcc[2]{};
    tv[3] = 0xFu;

    auto slot_mask = [&](char kind, int idx) -> uint8_t* {
        if (kind == 'v' && idx >= 0 && idx < 16) return &tv[idx];
        if (kind == 'r' && idx >= 0 && idx < 32) return &tr[idx];
        if (kind == 'o' && idx >= 0 && idx < 16) return &to[idx];
        if (kind == 'c' && idx >= 0 && idx < 2) return &tcc[idx];
        return nullptr;
    };

    size_t pos = hlsl.find("{ float4 _v = ", mpos);
    int stmts = 0;
    while (pos != std::string::npos && pos < end) {
        const size_t semi = hlsl.find(';', pos);
        if (semi == std::string::npos || semi > end) return false;
        const std::string expr = hlsl.substr(pos + 14, semi - (pos + 14));
        const size_t block_end = hlsl.find('}', semi);
        if (block_end == std::string::npos || block_end > end) return false;

        const bool scalar_op =
            expr.find("vp_dot") != std::string::npos || expr.find("exp2(") != std::string::npos ||
            expr.find("log2(") != std::string::npos || expr.find("rsqrt(") != std::string::npos ||
            expr.find("sin(") != std::string::npos || expr.find("cos(") != std::string::npos;

        uint8_t v_taint = 0;
        for (size_t i = 0; i < expr.size(); i++) {
            char k = 0;
            size_t j = i;
            if (expr.compare(i, 2, "v[") == 0 && (i == 0 || !is_ident_char(expr[i - 1]))) { k = 'v'; j = i + 2; }
            else if (expr.compare(i, 2, "r[") == 0 && (i == 0 || !is_ident_char(expr[i - 1]))) { k = 'r'; j = i + 2; }
            else if (expr.compare(i, 2, "o[") == 0 && (i == 0 || !is_ident_char(expr[i - 1]))) { k = 'o'; j = i + 2; }
            else if (expr.compare(i, 3, "cc[") == 0 && (i == 0 || !is_ident_char(expr[i - 1]))) { k = 'c'; j = i + 3; }
            if (!k) continue;
            int idx = 0, nd = 0;
            while (j < expr.size() && expr[j] >= '0' && expr[j] <= '9') { idx = idx * 10 + (expr[j++] - '0'); nd++; }
            if (!nd || j >= expr.size() || expr[j] != ']') continue;
            uint8_t* m = slot_mask(k, idx);
            if (!m || *m == 0) continue;
            // Expect `]).<4-char swizzle>`
            if (j + 6 < expr.size() && expr.compare(j, 3, "]).") == 0) {
                for (int lane = 0; lane < 4; lane++) {
                    const int c = vp_comp(expr[j + 3 + lane]);
                    if (c >= 0 && ((*m >> c) & 1u)) {
                        if (scalar_op) v_taint = 0xFu;
                        else v_taint |= (uint8_t)(1u << lane);
                    }
                }
            } else {
                v_taint = 0xFu;   // conservative fallback
            }
        }

        // Parse destination write(s) in `[semi+1 .. block_end]`
        const std::string tail = hlsl.substr(semi + 1, block_end - (semi + 1));
        size_t tp = 0;
        while (tp < tail.size()) {
            char dk = 0;
            size_t dj = tp;
            if (tail.compare(tp, 2, "o[") == 0 && (tp == 0 || !is_ident_char(tail[tp - 1]))) { dk = 'o'; dj = tp + 2; }
            else if (tail.compare(tp, 2, "r[") == 0 && (tp == 0 || !is_ident_char(tail[tp - 1]))) { dk = 'r'; dj = tp + 2; }
            else if (tail.compare(tp, 3, "cc[") == 0 && (tp == 0 || !is_ident_char(tail[tp - 1]))) { dk = 'c'; dj = tp + 3; }
            if (!dk) { tp++; continue; }
            int didx = 0, nd = 0;
            while (dj < tail.size() && tail[dj] >= '0' && tail[dj] <= '9') { didx = didx * 10 + (tail[dj++] - '0'); nd++; }
            if (!nd || dj + 2 >= tail.size() || tail[dj] != ']' || tail[dj + 1] != '.') { tp++; continue; }
            dj += 2;
            std::string dmask;
            while (dj < tail.size() && vp_comp(tail[dj]) >= 0) dmask += tail[dj++];
            while (dj < tail.size() && tail[dj] == ' ') dj++;
            if (dj >= tail.size() || tail[dj] != '=') { tp = dj; continue; }
            dj++;
            while (dj < tail.size() && tail[dj] == ' ') dj++;
            uint8_t* dm = slot_mask(dk, didx);
            if (dm) {
                if (tail.compare(dj, 3, "_v.") == 0) {
                    dj += 3;
                    std::string sswz;
                    while (dj < tail.size() && vp_comp(tail[dj]) >= 0) sswz += tail[dj++];
                    if (dmask.size() == sswz.size()) {
                        for (size_t k = 0; k < dmask.size(); k++) {
                            const int dc = vp_comp(dmask[k]), sc = vp_comp(sswz[k]);
                            if ((v_taint >> sc) & 1u) *dm |= (uint8_t)(1u << dc);
                            else *dm &= (uint8_t)~(1u << dc);
                        }
                    } else {
                        for (char ch : dmask) *dm |= (uint8_t)(1u << vp_comp(ch));
                    }
                } else {
                    // Predicated/other write: conservatively propagate any taint
                    for (char ch : dmask) if (v_taint) *dm |= (uint8_t)(1u << vp_comp(ch));
                }
            }
            tp = dj;
        }
        stmts++;
        pos = hlsl.find("{ float4 _v = ", block_end);
    }
    return stmts > 0 && to[1] == 0;
}

// Detects the exact particle sprite PS:
//   r[0] = _rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], tc0.xy), 7u);
//   h[0] = saturate(input.col0) * r[0];
//   _rsx_srgb_output -> _rsx_rop_round -> alpha test discard (!= fp_alpha.x)
bool is_sprite_multiply_ps(const std::string& hlsl)
{
    size_t nblocks = 0;
    for (size_t p = 0; (p = hlsl.find("{ float4 _v =", p)) != std::string::npos; p += 13) nblocks++;
    if (nblocks != 2) return false;
    return hlsl.find("{ float4 _v = (float4)(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 7u)); r[0].xyzw = _v.xyzw; }") != std::string::npos &&
           hlsl.find("{ float4 _v = (float4)(((saturate(input.col0)).xyzw) * ((r[0]).xyzw)); h[0].xyzw = _v.xyzw; }") != std::string::npos &&
           hlsl.find("_rsx_color_out = _rsx_srgb_output(_rsx_color_out);") != std::string::npos &&
           hlsl.find("_rsx_rop_out = _rsx_rop_round(_rsx_rop_out);") != std::string::npos &&
           hlsl.find("if (!(_rsx_out.a != _rsx_alpha_ref)) discard;") != std::string::npos;
}

// Detects pure RGB passthrough copy/downsample PS where sRGB decode -> linear -> sRGB encode
// performs zero RGB arithmetic (Form A: 2 blocks, Form B: 5 blocks with UV scale + alpha copy).
bool is_pure_passthrough_ps(const std::string& hlsl, bool* is_uv_scaled_out = nullptr)
{
    if (is_uv_scaled_out) *is_uv_scaled_out = false;
    if (hlsl.find("_rsx_color_out = _rsx_srgb_output(_rsx_color_out);") == std::string::npos ||
        hlsl.find("discard;") != std::string::npos)
        return false;
    size_t nblocks = 0;
    for (size_t p = 0; (p = hlsl.find("{ float4 _v =", p)) != std::string::npos; p += 13) nblocks++;
    if (nblocks == 2 &&
        hlsl.find("{ float4 _v = (float4)(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 7u)); r[0].xyzw = _v.xyzw; }") != std::string::npos &&
        hlsl.find("{ float4 _v = (float4)((r[0]).xyzw); h[0].xyzw = _v.xyzw; }") != std::string::npos) {
        return true;
    }
    if (nblocks == 5 &&
        hlsl.find("{ float4 _v = (float4)((input.tc0).xyzw); r[0].xy = _v.xy; }") != std::string::npos &&
        hlsl.find("{ float4 _v = (float4)(((r[0]).xyzw) * ((fp_constants[0]).zzzz) + ((fp_constants[0]).xxxx)); r[0].xy = _v.xy; }") != std::string::npos &&
        hlsl.find("{ float4 _v = (float4)(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((r[0]).xyzw).xy), 7u)); r[0].xyzw = _v.xyzw; }") != std::string::npos &&
        hlsl.find("{ float4 _v = (float4)((r[0]).xyzw); h[0].xyz = _v.xyz; }") != std::string::npos &&
        hlsl.find("h[0].w = _v.w; }") != std::string::npos) {
        if (is_uv_scaled_out) *is_uv_scaled_out = true;
        return true;
    }
    return false;
}

// Bitmask of PS inputs referenced in `hlsl`:
//   bit 0: col0, bit 1: col1, bit 2: fog, bits 3..10: tc0..tc7
uint32_t ps_used_inputs(const std::string& hlsl)
{
    uint32_t m = 0;
    const size_t mp = hlsl.find("main(");
    const std::string sub = (mp == std::string::npos) ? hlsl : hlsl.substr(mp);
    if (sub.find("input.col0") != std::string::npos) m |= (1u << 0);
    if (sub.find("input.col1") != std::string::npos) m |= (1u << 1);
    if (sub.find("input.fog")  != std::string::npos) m |= (1u << 2);
    for (int i = 0; i < 8; i++) {
        if (sub.find("input.tc" + std::to_string(i)) != std::string::npos) m |= (1u << (3 + i));
    }
    return m;
}

std::string emit_io_struct(uint32_t mask)
{
    std::string s = "struct IO_" + std::to_string(mask) + " {\n    float4 pos [[position]];\n";
    if (mask & (1u << 0)) s += "    float4 col0 [[user(loc0)]];\n";
    if (mask & (1u << 1)) s += "    float4 col1 [[user(loc1)]];\n";
    if (mask & (1u << 2)) s += "    float4 fog  [[user(loc2)]];\n";
    for (int i = 0; i < 8; i++) {
        if (mask & (1u << (3 + i)))
            s += "    float4 tc" + std::to_string(i) + " [[user(loc" + std::to_string(3 + i) + ")]];\n";
    }
    s += "};\n";
    return s;
}

struct TranslatedShader {
    std::string fn_name;
    std::string msl;
    uint16_t ps_tex_mask = 0;
    uint32_t ps_fc_count = 1;
    uint32_t ps_in_mask = 0;
    bool flat_sprite = false;
};

bool translate_vs_hlsl(const std::string& hlsl, const rec_pipeline& r, const std::string& fn_name,
                       uint32_t ps_in_mask, bool flat_sprite, TranslatedShader& out)
{
    out = TranslatedShader{};
    out.fn_name = fn_name;
    out.ps_in_mask = ps_in_mask;
    out.flat_sprite = flat_sprite;
    const size_t mpos = hlsl.find("main(");
    if (mpos == std::string::npos) return false;
    const size_t ob = hlsl.find('{', mpos);
    const size_t cb = hlsl.rfind('}');
    if (ob == std::string::npos || cb == std::string::npos || cb <= ob) return false;

    // Parse VSInput attributes `float4 aK:ATTRK;`
    std::vector<int> attrs;
    {
        size_t p = 0;
        while ((p = hlsl.find(":ATTR", p)) != std::string::npos && p < mpos) {
            size_t j = p + 5;
            int a = 0, nd = 0;
            while (j < mpos && hlsl[j] >= '0' && hlsl[j] <= '9') { a = a * 10 + (hlsl[j] - '0'); j++; nd++; }
            if (nd > 0) attrs.push_back(a);
            p = j;
        }
    }

    std::string body = hlsl.substr(ob + 1, cb - ob - 1);
    // Replace the bloated 13-varying VSOutput epilogue with the minimal IO_<mask> (or IO_SpriteFlat) epilogue!
    const size_t epi = body.find("VSOutput Out;");
    const bool slim_io = (epi != std::string::npos);
    if (slim_io) {
        body.resize(epi);
    }

    // Strip original array declarations and unrolled zero-init loops.
    auto strip_line_containing = [&](const char* needle) {
        size_t p = body.find(needle);
        while (p != std::string::npos) {
            size_t ls = body.rfind('\n', p);
            ls = (ls == std::string::npos) ? 0 : ls + 1;
            size_t le = body.find('\n', p);
            le = (le == std::string::npos) ? body.size() : le + 1;
            body.erase(ls, le - ls);
            p = body.find(needle);
        }
    };
    strip_line_containing("float4 v[16];");
    strip_line_containing("v[_k]=float4(0,0,0,1);");
    strip_line_containing("float4 r[32]; float4 o[16];");
    strip_line_containing("r[_i]=(float4)0;");
    strip_line_containing("o[_j]=float4(0,0,0,1);");
    strip_line_containing("int4 a0 = (int4)0;");
    replace_all(body, "float4 cc[2]; cc[0] = (float4)0; cc[1] = (float4)0;",
                "float4 cc_0 = float4(0.0f); float4 cc_1 = float4(0.0f); (void)cc_0; (void)cc_1;");

    std::set<int> v_used, r_used, o_used, cc_used;
    scalarize_array(body, "v", v_used);
    scalarize_array(body, "r", r_used);
    scalarize_array(body, "o", o_used);
    scalarize_array(body, "cc", cc_used);

    if (slim_io) {
        o_used.insert(0);
        if (flat_sprite) {
            o_used.insert(1);
            o_used.insert(7);
        } else {
            if (ps_in_mask & (1u << 0)) o_used.insert(1);
            if (ps_in_mask & (1u << 1)) o_used.insert(2);
            if (ps_in_mask & (1u << 2)) o_used.insert(5);
            for (int i = 0; i < 8; i++)
                if (ps_in_mask & (1u << (3 + i))) o_used.insert(7 + i);
        }
    }

    replace_all(body, "vp_c[", "_vp.vp_c[");
    replace_all(body, "vp_posscale", "_vp.vp_posscale");
    replace_all(body, "vp_posoffset", "_vp.vp_posoffset");
    replace_all(body, "frac(", "fract(");
    rewrite_vector_casts(body);
    rewrite_vector_ternaries(body);

    const std::string ret_ty = slim_io ? (flat_sprite ? "IO_SpriteFlat" : ("IO_" + std::to_string(ps_in_mask))) : "VSOutput";
    std::string msl;
    msl.reserve(body.size() + 1024);
    msl += "struct " + fn_name + "_In {\n";
    for (int a : attrs) {
        int slot = -1;
        for (uint32_t s = 0; s < r.layout_count && s < 16; s++)
            if (r.layout_attrs[s] == (uint8_t)a) { slot = (int)s; break; }
        if (slot < 0) return false;
        msl += "    float4 a" + std::to_string(a) + " [[attribute(" + std::to_string(slot) + ")]];\n";
    }
    msl += "};\n";
    msl += "vertex " + ret_ty + " " + fn_name + "(" + fn_name + "_In input [[stage_in]], constant VPConst& _vp [[buffer(3)]]) {\n";
    for (int i : v_used) msl += "    float4 v_" + std::to_string(i) + " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    for (int i : r_used) msl += "    float4 r_" + std::to_string(i) + " = float4(0.0f);\n";
    for (int i : o_used) msl += "    float4 o_" + std::to_string(i) + " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    msl += body;
    if (slim_io) {
        msl += "    " + ret_ty + " Out;\n";
        msl += "    float4 _p = o_0;\n";
        msl += "    Out.pos = float4(_p.xyz * _vp.vp_posscale.xyz + _p.w * _vp.vp_posoffset.xyz, _p.w);\n";
        if (flat_sprite) {
            // Hoist sRGB encode + ROP rounding out of the millions of particle fragments into VS!
            msl += "    float4 _c0 = saturate(o_1);\n";
            msl += "    float4 _c0_ok = select(float4(0.0f), _c0, _c0 == _c0);\n";
            msl += "    float4 _c0_srgb = _rsx_rop_round(_rsx_srgb_output(_c0_ok));\n";
            msl += "    Out.col0 = float4(_c0_srgb.rgb, _c0_ok.a);\n";
            msl += "    Out.tc0 = o_7.xy;\n";
        } else {
            if (ps_in_mask & (1u << 0)) msl += "    Out.col0 = o_1;\n";
            if (ps_in_mask & (1u << 1)) msl += "    Out.col1 = o_2;\n";
            if (ps_in_mask & (1u << 2)) msl += "    Out.fog = o_5.xxxx;\n";
            for (int i = 0; i < 8; i++)
                if (ps_in_mask & (1u << (3 + i)))
                    msl += "    Out.tc" + std::to_string(i) + " = o_" + std::to_string(7 + i) + ";\n";
        }
        msl += "    return Out;\n";
    }
    msl += "}\n";
    out.msl = std::move(msl);
    return true;
}

bool translate_ps_hlsl(const std::string& hlsl, const std::string& fn_name, bool flat_sprite, TranslatedShader& out)
{
    out = TranslatedShader{};
    out.fn_name = fn_name;
    out.flat_sprite = flat_sprite;
    const size_t mpos = hlsl.find("main(");
    if (mpos == std::string::npos) return false;
    const size_t ob = hlsl.find('{', mpos);
    const size_t cb = hlsl.rfind('}');
    if (ob == std::string::npos || cb == std::string::npos || cb <= ob) return false;

    // Extract fp_constants[N] size
    uint32_t fc_n = 1;
    const size_t fcp = hlsl.find("fp_constants[");
    if (fcp != std::string::npos && fcp < mpos) {
        size_t j = fcp + 13;
        uint32_t v = 0;
        while (j < mpos && hlsl[j] >= '0' && hlsl[j] <= '9') v = v * 10 + (uint32_t)(hlsl[j++] - '0');
        if (v > 0) fc_n = v;
    }
    out.ps_fc_count = fc_n;
    out.ps_in_mask = ps_used_inputs(hlsl);

    if (flat_sprite) {
        out.ps_tex_mask = 1u;
        std::string msl;
        msl += "fragment float4 " + fn_name + "(IO_SpriteFlat input [[stage_in]], constant PSConst_" +
               std::to_string(fc_n) + "& _ps [[buffer(0)]], texture2d<float> rsx_tex_0 [[texture(0)]], sampler rsx_samp_0 [[sampler(0)]]) {\n";
        msl += "    float a = input.col0.a * rsx_tex_0.sample(rsx_samp_0, input.tc0).a;\n";
        msl += "    float ar = _rsx_rop_round1(a);\n";
        msl += "    if (ar == _ps.fp_alpha.x) discard_fragment();\n";
        msl += "    return float4(input.col0.rgb, ar);\n";
        msl += "}\n";
        out.msl = std::move(msl);
        return true;
    }

    const bool passthrough = is_pure_passthrough_ps(hlsl);

    std::string body = hlsl.substr(ob + 1, cb - ob - 1);
    auto strip_line_containing = [&](const char* needle) {
        size_t p = body.find(needle);
        while (p != std::string::npos) {
            size_t ls = body.rfind('\n', p);
            ls = (ls == std::string::npos) ? 0 : ls + 1;
            size_t le = body.find('\n', p);
            le = (le == std::string::npos) ? body.size() : le + 1;
            body.erase(ls, le - ls);
            p = body.find(needle);
        }
    };
    strip_line_containing("float4 r[48]; float4 h[48];");
    strip_line_containing("r[_i] = (float4)0;");
    replace_all(body, "float4 cc0 = (float4)0; float4 cc1 = (float4)0;",
                "float4 cc0 = float4(0.0f); float4 cc1 = float4(0.0f); (void)cc0; (void)cc1;");

    std::set<int> r_used, h_used;
    scalarize_array(body, "r", r_used);
    scalarize_array(body, "h", h_used);

    replace_all(body, "fp_constants[", "_ps.fp_constants[");
    replace_all(body, "fp_alpha", "_ps.fp_alpha");
    replace_all(body, "frac(", "fract(");
    replace_all(body, "discard;", "discard_fragment();");
    rewrite_tex_samples(body, out.ps_tex_mask);
    rewrite_vector_casts(body);
    rewrite_vector_ternaries(body);
    rewrite_gamma_input7(body);

    if (passthrough) {
        // sRGB -> linear -> (zero RGB math) -> sRGB is identity on [0, 1]!
        replace_all(body, "_rsx_gamma_input7(", "(");
        replace_all(body, "_rsx_color_out = _rsx_srgb_output(_rsx_color_out);",
                    "_rsx_color_out = float4(saturate(_rsx_color_out.rgb), _rsx_color_out.a);");
    }

    const std::string in_ty = "IO_" + std::to_string(out.ps_in_mask);
    std::string msl;
    msl.reserve(body.size() + 1024);
    msl += "fragment float4 " + fn_name + "(" + in_ty + " input [[stage_in]], constant PSConst_" + std::to_string(fc_n) + "& _ps [[buffer(0)]]";
    for (int u = 0; u < 16; u++) {
        if (out.ps_tex_mask & (1u << u)) {
            msl += ", texture2d<float> rsx_tex_" + std::to_string(u) + " [[texture(" + std::to_string(u) + ")]]";
            msl += ", sampler rsx_samp_" + std::to_string(u) + " [[sampler(" + std::to_string(u) + ")]]";
        }
    }
    msl += ") {\n";
    for (int i : r_used) msl += "    float4 r_" + std::to_string(i) + " = float4(0.0f);\n";
    for (int i : h_used) msl += "    float4 h_" + std::to_string(i) + " = float4(0.0f);\n";
    msl += body;
    msl += "}\n";
    out.msl = std::move(msl);
    return true;
}

static const char* const kMslPreamble = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VPConst {
    float4 vp_c[512];
    float4 vp_posscale;
    float4 vp_posoffset;
};

struct VSOutput {
    float4 pos [[position]];
    float4 col0 [[user(loc0)]];
    float4 col1 [[user(loc1)]];
    float4 fog  [[user(loc2)]];
    float4 t0 [[user(loc3)]];  float4 t1 [[user(loc4)]];  float4 t2 [[user(loc5)]];  float4 t3 [[user(loc6)]];
    float4 t4 [[user(loc7)]];  float4 t5 [[user(loc8)]];  float4 t6 [[user(loc9)]];  float4 t7 [[user(loc10)]];
    float4 t8 [[user(loc11)]]; float4 t9 [[user(loc12)]];
};

struct IO_SpriteFlat {
    float4 pos [[position]];
    float4 col0 [[user(loc0), flat]];
    float2 tc0  [[user(loc3)]];
};

inline float vp_mul1(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }
inline float4 vp_mul(float4 a, float4 b) {
    return float4(vp_mul1(a.x, b.x), vp_mul1(a.y, b.y), vp_mul1(a.z, b.z), vp_mul1(a.w, b.w));
}
inline float vp_dot3(float4 a, float4 b) { float4 m = vp_mul(a, b); return m.x + m.y + m.z; }
inline float vp_dot4(float4 a, float4 b) { float4 m = vp_mul(a, b); return m.x + m.y + m.z + m.w; }

inline float _rsx_rop_round1(float v) {
    v = as_type<float>(as_type<uint>(v) & 0xFFFFF000u);
    return max(floor(v * 255.0f + 0.5f), 0.0f) * (1.0f / 255.0f);
}

inline float4 _rsx_rop_round(float4 v) {
    v = as_type<float4>(as_type<uint4>(v) & 0xFFFFF000u);
    return max(floor(v * 255.0f + 0.5f), float4(0.0f)) * (1.0f / 255.0f);
}

inline uchar4 _rsx_rop_round_u8(float4 v) {
    v = as_type<float4>(as_type<uint4>(v) & 0xFFFFF000u);
    return uchar4(clamp(floor(v * 255.0f + 0.5f), float4(0.0f), float4(255.0f)));
}

inline float4 _rsx_srgb_output(float4 v) {
    float3 rgb = v.rgb;
    float3 lo = rgb * 12.92f;
    float3 hi = 1.055f * powr(max(rgb, float3(0.0f)), 1.0f / 2.4f) - 0.055f;
    return float4(saturate(select(hi, lo, rgb < 0.0031308f)), v.a);
}

inline float4 _rsx_gamma_input7(float4 v) {
    float3 rgb = v.rgb;
    float3 lo = rgb * (1.0f / 12.92f);
    float3 hi = powr(max((rgb + 0.055f) * (1.0f / 1.055f), float3(0.0f)), 2.4f);
    return float4(select(lo, hi, rgb > 0.04045f), v.a);
}

inline float4 _rsx_gamma_input(float4 v, uint mask) {
    float4 lo = v * (1.0f / 12.92f);
    float4 hi = powr(max((v + 0.055f) * (1.0f / 1.055f), float4(0.0f)), 2.4f);
    float4 decoded = select(lo, hi, v > 0.04045f);
    return float4((mask & 1u) ? decoded.r : v.r,
                  (mask & 2u) ? decoded.g : v.g,
                  (mask & 4u) ? decoded.b : v.b,
                  (mask & 8u) ? decoded.a : v.a);
}

// Antialiasing twin <-> grid conversion shaders (2x1 and 2x2)
struct MsOut { float4 pos [[position]]; };
vertex MsOut ms_vs(uint vid [[vertex_id]]) {
    MsOut o;
    o.pos = float4(float((vid << 1) & 2u) * 2.0f - 1.0f, float(vid & 2u) * 2.0f - 1.0f, 0.0f, 1.0f);
    return o;
}
fragment float4 ms_cres_2x1(MsOut in [[stage_in]], texture2d_ms<float> src [[texture(0)]]) {
    uint2 g = uint2(in.pos.xy);
    return src.read(uint2(g.x >> 1u, g.y), g.x & 1u);
}
fragment float4 ms_cunres_2x1(MsOut in [[stage_in]], uint s [[sample_id]], texture2d<float> src [[texture(0)]]) {
    uint2 p = uint2(in.pos.xy);
    return src.read(uint2((p.x << 1u) + (s & 1u), p.y), 0);
}
fragment float4 ms_cres_2x2(MsOut in [[stage_in]], texture2d_ms<float> src [[texture(0)]]) {
    uint2 g = uint2(in.pos.xy);
    return src.read(uint2(g.x >> 1u, g.y >> 1u), (g.x & 1u) + ((g.y & 1u) << 1u));
}
fragment float4 ms_cunres_2x2(MsOut in [[stage_in]], uint s [[sample_id]], texture2d<float> src [[texture(0)]]) {
    uint2 p = uint2(in.pos.xy);
    return src.read(uint2((p.x << 1u) + (s & 1u), (p.y << 1u) + (s >> 1u)), 0);
}

// Single-pass compute exposure ladder (replaces 9-10 sequential TBDR render passes + blit!)
struct ExpoStep {
    uint dst_w, dst_h;
    uint src_w, src_h;
    uint src_tex_w, src_tex_h;
    uint pad0, pad1;
    float u0, v0, du, dv;
};
struct ExpoParams {
    uint num_steps, read_w, read_h, pad;
    ExpoStep steps[16];
};

inline uchar4 _expo_bilerp_dev(const device uchar4* src, uint2 tid, constant ExpoStep& s) {
    float u = s.u0 + (float(tid.x) + 0.5f) / float(s.dst_w) * s.du;
    float v = s.v0 + (float(tid.y) + 0.5f) / float(s.dst_h) * s.dv;
    float sx = u * float(s.src_tex_w) - 0.5f;
    float sy = v * float(s.src_tex_h) - 0.5f;
    int x0 = int(floor(sx)), y0 = int(floor(sy));
    float tx = sx - float(x0), ty = sy - float(y0);
    int cx0 = clamp(x0, 0, int(s.src_w) - 1);
    int cx1 = clamp(x0 + 1, 0, int(s.src_w) - 1);
    int cy0 = clamp(y0, 0, int(s.src_h) - 1);
    int cy1 = clamp(y0 + 1, 0, int(s.src_h) - 1);
    float4 c00 = float4(src[cy0 * int(s.src_w) + cx0]) * (1.0f / 255.0f);
    float4 c10 = float4(src[cy0 * int(s.src_w) + cx1]) * (1.0f / 255.0f);
    float4 c01 = float4(src[cy1 * int(s.src_w) + cx0]) * (1.0f / 255.0f);
    float4 c11 = float4(src[cy1 * int(s.src_w) + cx1]) * (1.0f / 255.0f);
    return _rsx_rop_round_u8(mix(mix(c00, c10, tx), mix(c01, c11, tx), ty));
}

inline uchar4 _expo_bilerp_tg(const threadgroup uchar4* src, uint2 tid, constant ExpoStep& s) {
    float u = s.u0 + (float(tid.x) + 0.5f) / float(s.dst_w) * s.du;
    float v = s.v0 + (float(tid.y) + 0.5f) / float(s.dst_h) * s.dv;
    float sx = u * float(s.src_tex_w) - 0.5f;
    float sy = v * float(s.src_tex_h) - 0.5f;
    int x0 = int(floor(sx)), y0 = int(floor(sy));
    float tx = sx - float(x0), ty = sy - float(y0);
    int cx0 = clamp(x0, 0, int(s.src_w) - 1);
    int cx1 = clamp(x0 + 1, 0, int(s.src_w) - 1);
    int cy0 = clamp(y0, 0, int(s.src_h) - 1);
    int cy1 = clamp(y0 + 1, 0, int(s.src_h) - 1);
    float4 c00 = float4(src[cy0 * int(s.src_w) + cx0]) * (1.0f / 255.0f);
    float4 c10 = float4(src[cy0 * int(s.src_w) + cx1]) * (1.0f / 255.0f);
    float4 c01 = float4(src[cy1 * int(s.src_w) + cx0]) * (1.0f / 255.0f);
    float4 c11 = float4(src[cy1 * int(s.src_w) + cx1]) * (1.0f / 255.0f);
    return _rsx_rop_round_u8(mix(mix(c00, c10, tx), mix(c01, c11, tx), ty));
}

kernel void expo_step0(texture2d<float, access::sample> in_tex [[texture(0)]],
                       device uchar4* buf_a [[buffer(0)]],
                       constant ExpoParams& P [[buffer(1)]],
                       uint2 gid [[thread_position_in_grid]]) {
    constant ExpoStep& s = P.steps[0];
    if (gid.x >= s.dst_w || gid.y >= s.dst_h) return;
    constexpr sampler smp(coord::normalized, filter::linear, address::clamp_to_edge);
    float u = s.u0 + (float(gid.x) + 0.5f) / float(s.dst_w) * s.du;
    float v = s.v0 + (float(gid.y) + 0.5f) / float(s.dst_h) * s.dv;
    buf_a[gid.y * s.dst_w + gid.x] = _rsx_rop_round_u8(in_tex.sample(smp, float2(u, v)));
}

kernel void expo_step1(const device uchar4* buf_a [[buffer(0)]],
                       device uchar4* buf_b [[buffer(1)]],
                       constant ExpoParams& P [[buffer(2)]],
                       uint2 gid [[thread_position_in_grid]]) {
    constant ExpoStep& s = P.steps[1];
    if (gid.x >= s.dst_w || gid.y >= s.dst_h) return;
    buf_b[gid.y * s.dst_w + gid.x] = _expo_bilerp_dev(buf_a, gid, s);
}

kernel void expo_tail(const device uchar4* buf_b [[buffer(0)]],
                      device uchar4* out_buf [[buffer(1)]],
                      constant ExpoParams& P [[buffer(2)]],
                      uint lid [[thread_index_in_threadgroup]]) {
    threadgroup uchar4 tile0[2048];
    threadgroup uchar4 tile1[1024];
    {
        constant ExpoStep& s = P.steps[2];
        const uint total = s.dst_w * s.dst_h;
        for (uint idx = lid; idx < total; idx += 256u) {
            uint2 tid = uint2(idx % s.dst_w, idx / s.dst_w);
            tile0[idx] = _expo_bilerp_dev(buf_b, tid, s);
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint k = 3u; k < P.num_steps; k++) {
        constant ExpoStep& s = P.steps[k];
        const uint total = s.dst_w * s.dst_h;
        const bool from0 = ((k & 1u) == 1u);
        const bool last = (k + 1u == P.num_steps);
        for (uint idx = lid; idx < total; idx += 256u) {
            uint2 tid = uint2(idx % s.dst_w, idx / s.dst_w);
            uchar4 px = _expo_bilerp_tg(from0 ? tile0 : tile1, tid, s);
            if (last) out_buf[idx] = px;
            else if (from0) tile1[idx] = px;
            else tile0[idx] = px;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
}
)MSL";

// CPU-side RGBA8 channel swizzle for static textures with non-identity RSX crossbar
// (e.g. draw 1's 32x32 sprite texture with sel = (2, 3, 0, 1)). Works on macOS 10.14+.
void swizzle_rgba8_rows(const uint8_t* src, uint32_t src_row_bytes, uint8_t* dst,
                        uint32_t w, uint32_t h, const uint32_t sel[4])
{
    // sel = {A, R, G, B} outputs; channels 0..3 = R, G, B, A, 4 = ZERO, 5 = ONE
    const uint32_t map[4] = { sel[1], sel[2], sel[3], sel[0] };
    auto pick = [](const uint8_t* px, uint32_t c) -> uint8_t {
        if (c < 4) return px[c];
        return c == REC_SEL_ONE ? 255u : 0u;
    };
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* srow = src + (size_t)y * src_row_bytes;
        uint8_t* drow = dst + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t* px = srow + x * 4;
            uint8_t* out = drow + x * 4;
            out[0] = pick(px, map[0]);
            out[1] = pick(px, map[1]);
            out[2] = pick(px, map[2]);
            out[3] = pick(px, map[3]);
        }
    }
}

bool is_identity_sel(const uint32_t sel[4])
{
    return sel[0] == 3 && sel[1] == 0 && sel[2] == 1 && sel[3] == 2;
}

uint32_t ms_key_of(uint32_t si, uint32_t aa)
{
    const uint32_t a2c = (aa & 0x11u) == 0x11u ? 0x10u : 0u;
    const uint32_t a2one = aa & 0x100u;
    return si ? (si | a2c | a2one | (aa & 0xFFFF0000u)) : (a2c | a2one);
}

// ---- Compiled execution ops for a Metal frame -------------------------------

enum class OpKind : uint8_t {
    ClearColor,
    Draw,
    DrawInstanced,
    DrawBlend,
    BlitCopy,
    SwapSlots,
    ComputeExposure,
};

struct ExpoStep {
    uint32_t dst_w = 0, dst_h = 0;
    uint32_t src_w = 0, src_h = 0;
    uint32_t src_tex_w = 0, src_tex_h = 0;
    uint32_t pad0 = 0, pad1 = 0;
    float u0 = 0, v0 = 0, du = 0, dv = 0;
};

struct ExpoParams {
    uint32_t num_steps = 0, read_w = 0, read_h = 0, pad = 0;
    ExpoStep steps[16]{};
};

struct Op {
    OpKind kind = OpKind::Draw;
    uint32_t draw_id = 0;

    // Targets (up to 4; in practice always 1)
    uint32_t ntargets = 0;
    uint32_t target_slots[4]{};
    bool target_ms = false;
    uint32_t sx = 1, sy = 1;
    uint32_t rw = 0, rh = 0;
    bool load_dont_care = false;

    // Clear color
    float clear_rgba[4]{};

    // Blit / Swap / ComputeExposure (src_slot = ladder input texture, dst_mip = read_buf offset)
    uint32_t src_slot = 0, dst_slot = 0;
    uint32_t dst_mip = 0;
    uint32_t copy_w = 0, copy_h = 0;

    // Draw state
    uint32_t pso_idx = 0;       // index into Impl::psos
    uint32_t pipe_id = 0;       // FREC pipeline id (used during prepare() passes)
    uint16_t ps_tex_mask = 0;   // bits 0..15 of textures actually read by PS
    uint32_t tex_slots[16]{};
    bool tex_srgb[16]{};
    uint32_t samp_idx[16]{};

    // Buffers: buf_sel 0 = static, 1 = dyn
    uint8_t vs_buf = 0, ps_buf = 0, vb_buf = 0, ib_buf = 0;
    uint32_t vs_off = 0, ps_off = 0, vb_off = 0, ib_off = 0;
    uint32_t nv = 0, ni = 0;

    MTLViewport vp{};
    MTLScissorRect sc{};
    float blend[4]{};
};

struct TexSlot {
    uint32_t obj_id = 0;
    int kind = 0;   // 1 texture, 2 target, 4 depth
    MTLPixelFormat fmt = MTLPixelFormatInvalid;
    uint32_t w = 0, h = 0, mips = 1;
    uint32_t rec_w = 0, rec_h = 0;   // original recorded dimensions (for viewport/scissor scaling)
    uint32_t sel[4]{ 3, 0, 1, 2 };
    bool needs_rt = false;
    bool needs_srgb = false;
    bool lazy = false;

    // Mip-slice alias: this target is a zero-copy view of `alias_parent`'s mip `alias_mip`.
    int alias_parent = -1;
    uint32_t alias_mip = 0;

    // Antialiased twin (e.g. 720p 2x1 MSAA)
    uint32_t sx = 1, sy = 1;
    bool has_ms = false;
    int ms_state = 0;   // 0 = GRID, 1 = TWIN, 2 = SYNC

    id<MTLTexture> tex = nil;
    id<MTLTexture> srgb_tex = nil;
    id<MTLTexture> ms_tex = nil;

    // Pending clear folded into the next render pass
    bool pending_clear = false;
    float clear_rgba[4]{};
};

// Releases a texture slot's backing allocations AND immediately marks physical GPU pages
// purgeable-empty so macOS IOGPU returns the memory without holding it in Metal's pool.
inline void purge_tex_slot(TexSlot& s)
{
    @autoreleasepool {
        s.srgb_tex = nil;
        if (s.tex) {
            if (s.alias_parent < 0) {
                [s.tex setPurgeableState:MTLPurgeableStateEmpty];
            }
            s.tex = nil;
        }
        if (s.ms_tex) {
            [s.ms_tex setPurgeableState:MTLPurgeableStateEmpty];
            s.ms_tex = nil;
        }
    }
}

struct InstVariantInfo {
    uint32_t mark = 0;
    uint32_t pso_idx = 0;
    uint32_t vs_off = 0;
    uint32_t ps_off = 0;
    bool has_b = false;
};

struct SamplerKey {
    uint64_t lo;
    uint32_t bias;
    bool operator==(const SamplerKey& o) const { return lo == o.lo && bias == o.bias; }
};
struct SamplerKeyHash {
    size_t operator()(const SamplerKey& k) const {
        return std::hash<uint64_t>()(k.lo ^ ((uint64_t)k.bias * 0x9E3779B97F4A7C15ull));
    }
};

struct ReadOp {
    uint32_t src_slot = 0;
    uint32_t x = 0, y = 0, w = 0, h = 0;
    uint32_t dst_off = 0;
};

}   // namespace

// ---- Player::Impl -----------------------------------------------------------

struct Player::Impl {
    Gpu& g;
    std::vector<uint8_t> rec;

    // Record query caches (built lazily before prepare, freed after)
    mutable std::unordered_map<uint32_t, DrawInfo> info_cache;
    mutable bool info_made = false;
    struct Bound { bool has_target = false, has_tex = false; uint32_t target = 0, mask = 0, handle[16]{}; };
    mutable std::unordered_map<uint32_t, Bound> bound_cache;
    mutable bool bound_made = false;

    // Pipeline records from FREC
    struct PipeRec {
        const uint8_t* ptr = nullptr;
        rec_pipeline hdr{};
        std::string vs_hlsl, ps_hlsl;
    };
    std::unordered_map<uint32_t, PipeRec> pipe_recs;

    // Config before prepare()
    std::vector<uint32_t> skip;
    std::vector<Segment> merge;
    std::string merge_note, depth_note, overwrite_note;
    bool drop_depth = true;
    bool twin_clear = true;
    bool dont_care = true;
    uint32_t scale_w = 0, scale_h = 0;   // optional high-resolution output target (0 = recorded 1:1)
    std::vector<uint32_t> fixed;
    uint32_t blend_draw = 0, blend_sel = 0;
    std::vector<Blend> blend_k;
    std::vector<Segment> segs;
    std::vector<PipeKey> keys;

    // Instancing
    uint32_t inst_draw = 0, inst_a = 0, inst_b = 0, inst_n = 0;
    std::vector<InstanceSource> inst_src;
    std::vector<uint64_t> inst_at;
    std::vector<uint32_t> inst_count;
    uint8_t inst_head[96]{};
    static constexpr uint64_t kInstHead = 96;
    std::vector<InstVariantInfo> inst_vars;
    uint32_t inst_var = 0;

    // Metal resources kept for live playback
    id<MTLLibrary> lib = nil;
    std::vector<id<MTLRenderPipelineState>> psos;
    std::vector<uint16_t> pso_tex_masks;
    id<MTLRenderPipelineState> ms_cres_2x1 = nil;
    id<MTLRenderPipelineState> ms_cunres_2x1 = nil;
    id<MTLRenderPipelineState> ms_cres_2x2 = nil;
    id<MTLRenderPipelineState> ms_cunres_2x2 = nil;

    // Single-pass compute exposure ladder state (when ladder collapse proves exact)
    id<MTLComputePipelineState> expo_pso0 = nil;
    id<MTLComputePipelineState> expo_pso1 = nil;
    id<MTLComputePipelineState> expo_pso_tail = nil;
    id<MTLBuffer> expo_buf_a = nil;
    id<MTLBuffer> expo_buf_b = nil;
    ExpoParams expo_params{};
    bool has_compute_expo = false;

    std::vector<id<MTLSamplerState>> samplers;
    std::unordered_map<SamplerKey, uint32_t, SamplerKeyHash> sampler_map;

    std::vector<TexSlot> slots;
    std::unordered_map<uint32_t, uint32_t> obj_to_slot;
    std::unordered_map<uint32_t, bool> obj_is_srgb;
    uint32_t dummy_slot = 0;

    id<MTLBuffer> static_buf = nil;
    id<MTLBuffer> dyn_buf = nil;
    id<MTLBuffer> inst_buf = nil;
    id<MTLBuffer> read_buf = nil;
    uint8_t* dyn_map = nullptr;
    uint8_t* read_map = nullptr;
    std::vector<uint64_t> read_at;
    std::vector<ReadOp> read_ops;

    std::unordered_map<uint32_t, Patch> patches;
    std::vector<uint32_t> written_objs;

    // Compiled op lists by section
    std::vector<Op> pre_ops;
    std::vector<Op> inst_ops;
    std::vector<Op> post_ops;
    std::vector<Op> blend_ops;
    std::vector<Op> blend_post_ops;
    std::vector<std::vector<Op>> seg_ops;
    std::vector<Op> tail_ops;
    std::vector<Op> end_ops;   // carries (swaps or blits) at frame end

    uint32_t output_slot = UINT32_MAX;
    mutable Image output_img{};

    // Track frames since lazy targets were last used so start-effect targets can be reclaimed.
    uint64_t frame_num = 0;
    std::vector<uint64_t> slot_last_used;

    explicit Impl(Gpu& gpu) : g(gpu) {}
    ~Impl()
    {
        for (TexSlot& s : slots) purge_tex_slot(s);
        if (static_buf) { [static_buf setPurgeableState:MTLPurgeableStateEmpty]; static_buf = nil; }
        if (dyn_buf)    { [dyn_buf setPurgeableState:MTLPurgeableStateEmpty];    dyn_buf = nil; }
        if (inst_buf)   { [inst_buf setPurgeableState:MTLPurgeableStateEmpty];   inst_buf = nil; }
        if (read_buf)   { [read_buf setPurgeableState:MTLPurgeableStateEmpty];   read_buf = nil; }
        if (expo_buf_a) { [expo_buf_a setPurgeableState:MTLPurgeableStateEmpty]; expo_buf_a = nil; }
        if (expo_buf_b) { [expo_buf_b setPurgeableState:MTLPurgeableStateEmpty]; expo_buf_b = nil; }
    }

    id<MTLDevice> mtl_dev() const { return (__bridge id<MTLDevice>)g.device; }
    id<MTLCommandQueue> mtl_queue() const { return (__bridge id<MTLCommandQueue>)g.queue; }

    struct InstRecorded {
        const float* verts = nullptr;
        const uint32_t* idx = nullptr;
        uint32_t nv = 0, stride = 0, ni = 0;
        int slot[6]{};
    };

    bool inst_recorded(InstRecorded& d, std::string& err) const
    {
        uint32_t draw = 0, pipe = 0;
        for (size_t o = 8; o + 8 <= rec.size();) {
            uint32_t op, bytes;
            memcpy(&op, &rec[o], 4);
            memcpy(&bytes, &rec[o + 4], 4);
            const uint32_t* w = (const uint32_t*)&rec[o + 8];
            o += 8 + bytes;
            if (op == REC_MARK) draw = w[0];
            if (op == REC_BIND_PIPELINE) pipe = w[0];
            if (op != REC_DRAW || draw != inst_draw) continue;
            auto P = pipe_recs.find(pipe);
            if (P == pipe_recs.end()) { err = "instanced draw: no pipeline"; return false; }
            const rec_pipeline& r = P->second.hdr;
            d.nv = w[1]; d.stride = w[2]; d.ni = w[3];
            d.verts = (const float*)(w + 4);
            const uint32_t kept = rec_draw_kept(w, bytes);
            if (!kept) { err = "draw " + std::to_string(inst_draw) + ": invalid payload"; return false; }
            d.idx = (const uint32_t*)((const uint8_t*)(w + 4) + (size_t)kept * d.stride);
            for (int& s : d.slot) s = -1;
            bool odd = false;
            for (uint32_t s = 0; s < r.layout_count && s < 16; s++) {
                const uint32_t a = r.layout_attrs[s];
                if (a == 4 || a > 5 || d.slot[a] >= 0) odd = true;
                else d.slot[a] = (int)s;
            }
            if (w[0] != 4 || odd || d.slot[0] < 0 || d.slot[1] < 0 || d.slot[2] < 0 || d.slot[3] < 0 ||
                d.stride != r.layout_count * 16 || d.nv % 4 || d.ni != d.nv / 4 * 6) {
                err = "draw " + std::to_string(inst_draw) + " is not a quad-per-point draw";
                return false;
            }
            return true;
        }
        err = "no draw " + std::to_string(inst_draw);
        return false;
    }

    uint32_t get_sampler(const rec_unit& u)
    {
        uint32_t lo, hi, bias = 0;
        memcpy(&lo, &u.min_lod, 4);
        memcpy(&hi, &u.max_lod, 4);
        if (u.lod_bias != 0.0f) memcpy(&bias, &u.lod_bias, 4);
        const uint64_t klo = (uint64_t)u.min_linear | ((uint64_t)u.mag_linear << 1) | ((uint64_t)u.mip_linear << 2) |
                             ((uint64_t)u.mip_present << 3) | ((uint64_t)(u.wrap_s & 0xF) << 4) |
                             ((uint64_t)(u.wrap_t & 0xF) << 8) | ((uint64_t)(u.wrap_r & 0xF) << 12) |
                             ((uint64_t)(lo >> 16) << 16) | ((uint64_t)(hi >> 16) << 32);
        const SamplerKey key{ klo, bias };
        auto it = sampler_map.find(key);
        if (it != sampler_map.end()) return it->second;

        float min_lod = u.min_lod, max_lod = u.mip_present ? u.max_lod : u.min_lod;
        if (max_lod < min_lod) max_lod = min_lod;
        MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = u.min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.magFilter = u.mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.mipFilter = u.mip_present
                           ? (u.mip_linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest)
                           : MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = gcm_wrap(u.wrap_s);
        sd.tAddressMode = gcm_wrap(u.wrap_t);
        sd.rAddressMode = gcm_wrap(u.wrap_r);
        sd.lodMinClamp = min_lod;
        sd.lodMaxClamp = max_lod;
        id<MTLSamplerState> st = [mtl_dev() newSamplerStateWithDescriptor:sd];
        const uint32_t idx = (uint32_t)samplers.size();
        samplers.push_back(st);
        sampler_map[key] = idx;
        return idx;
    }

    void ensure_slot_allocated(uint32_t idx)
    {
        if (idx >= slots.size()) return;
        TexSlot& s = slots[idx];
        if (s.tex) return;
        if (s.alias_parent >= 0) {
            ensure_slot_allocated((uint32_t)s.alias_parent);
            TexSlot& parent = slots[(uint32_t)s.alias_parent];
            if (parent.tex) {
                s.tex = [parent.tex newTextureViewWithPixelFormat:s.fmt
                                                      textureType:MTLTextureType2D
                                                           levels:NSMakeRange(s.alias_mip, 1)
                                                           slices:NSMakeRange(0, 1)];
            }
            return;
        }
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s.fmt
                                                                                      width:s.w
                                                                                     height:s.h
                                                                                  mipmapped:(s.mips > 1)];
        td.mipmapLevelCount = s.mips;
        td.storageMode = MTLStorageModePrivate;
        MTLTextureUsage usage = MTLTextureUsageShaderRead;
        if (s.needs_rt) usage |= MTLTextureUsageRenderTarget;
        if (s.needs_srgb) usage |= MTLTextureUsagePixelFormatView;
        td.usage = usage;
        s.tex = [mtl_dev() newTextureWithDescriptor:td];
        if (s.needs_srgb && s.tex) {
            const MTLPixelFormat sf = srgb_twin(s.fmt);
            if (sf != MTLPixelFormatInvalid)
                s.srgb_tex = [s.tex newTextureViewWithPixelFormat:sf];
        }
        if (s.has_ms && !s.ms_tex) {
            MTLTextureDescriptor* md = [[MTLTextureDescriptor alloc] init];
            md.textureType = MTLTextureType2DMultisample;
            md.pixelFormat = s.fmt;
            md.width = s.w / s.sx;
            md.height = s.h / s.sy;
            md.sampleCount = s.sx * s.sy;
            md.storageMode = MTLStorageModePrivate;
            md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            s.ms_tex = [mtl_dev() newTextureWithDescriptor:md];
        }
    }

    id<MTLTexture> slot_tex_for_sample(uint32_t idx, bool srgb)
    {
        ensure_slot_allocated(idx);
        TexSlot& s = slots[idx];
        if (idx < slot_last_used.size()) slot_last_used[idx] = frame_num;
        if (s.alias_parent >= 0 && (size_t)s.alias_parent < slot_last_used.size())
            slot_last_used[(size_t)s.alias_parent] = frame_num;
        if (srgb && s.srgb_tex) return s.srgb_tex;
        return s.tex;
    }

    void encode_ms_conv(id<MTLCommandBuffer> cb, TexSlot& s, bool to_twin)
    {
        if (!s.has_ms) return;
        ensure_slot_allocated((uint32_t)(&s - slots.data()));
        const bool sq = s.sy > 1;
        id<MTLRenderPipelineState> pso = to_twin ? (sq ? ms_cunres_2x2 : ms_cunres_2x1)
                                                 : (sq ? ms_cres_2x2 : ms_cres_2x1);
        id<MTLTexture> dst = to_twin ? s.ms_tex : s.tex;
        id<MTLTexture> src = to_twin ? s.tex : s.ms_tex;
        if (!pso || !dst || !src) return;

        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = dst;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:src atIndex:0];
        const MTLViewport vp = { 0.0, 0.0, (double)dst.width, (double)dst.height, 0.0, 1.0 };
        const MTLScissorRect sc = { 0, 0, dst.width, dst.height };
        [enc setViewport:vp];
        [enc setScissorRect:sc];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        s.ms_state = 2;   // MS_SYNC
    }

    void ensure_grid(id<MTLCommandBuffer> cb, uint32_t slot_idx)
    {
        if (slot_idx >= slots.size()) return;
        TexSlot& s = slots[slot_idx];
        if (s.has_ms && s.ms_state == 1) {
            encode_ms_conv(cb, s, false);
        }
    }

    void ensure_twin(id<MTLCommandBuffer> cb, uint32_t slot_idx)
    {
        if (slot_idx >= slots.size()) return;
        TexSlot& s = slots[slot_idx];
        if (s.has_ms && s.ms_state == 0) {
            encode_ms_conv(cb, s, true);
        }
    }
};

// ---- Player public methods --------------------------------------------------

Player::Player(Gpu& gpu) : d_(new Impl(gpu)) {}
Player::~Player() = default;

bool Player::load(const std::string& rec_path, const std::string& spv_path, std::string& err, VkDeviceSize ring_bytes)
{
    (void)spv_path;
    (void)ring_bytes;
    if (fury_mem_log()) fury_mem_stage("player: load (metal)");
    if (fury_time_on()) fury_time_stage("player: load (metal)");
    if (!read_file_bytes(rec_path, d_->rec) || d_->rec.size() < 8 || memcmp(d_->rec.data(), "FREC", 4)) {
        err = "cannot read " + rec_path;
        return false;
    }
    uint32_t ver = 0;
    memcpy(&ver, &d_->rec[4], 4);
    if (ver != FREC_VERSION) {
        err = rec_path + ": frame.rec version " + std::to_string(ver);
        return false;
    }
    for (size_t o = 8; o + 8 <= d_->rec.size();) {
        uint32_t op, bytes;
        memcpy(&op, &d_->rec[o], 4);
        memcpy(&bytes, &d_->rec[o + 4], 4);
        if (op == REC_PIPELINE && bytes >= sizeof(rec_pipeline)) {
            const uint8_t* p = &d_->rec[o + 8];
            rec_pipeline r;
            memcpy(&r, p, sizeof r);
            Impl::PipeRec pr;
            pr.ptr = p;
            pr.hdr = r;
            const char* vs = (const char*)p + sizeof r;
            const char* ps = vs + r.vs_bytes;
            if (r.vs_bytes) pr.vs_hlsl.assign(vs, r.vs_bytes - 1);
            if (r.ps_bytes) pr.ps_hlsl.assign(ps, r.ps_bytes - 1);
            d_->pipe_recs[r.id] = std::move(pr);
        }
        o += 8 + bytes;
    }
    if (fury_mem_log()) fury_mem_stage("player: record read");
    if (fury_time_on()) fury_time_stage("player: record read");
    return true;
}

bool Player::premake(const std::vector<PipeKey>&, unsigned) { return false; }
const std::vector<Player::PipeKey>& Player::keys() const { return d_->keys; }
const uint8_t* Player::read_data(size_t i) const
{
    return (i < d_->read_at.size() && d_->read_map) ? d_->read_map + d_->read_at[i] : nullptr;
}
uint32_t Player::frame_commands(VkCommandBuffer* out, uint32_t segments) const
{
    out[0] = (VkCommandBuffer)(uintptr_t)segments;
    return 1;
}

void Player::skip_draws(const std::vector<uint32_t>& draws) { d_->skip = draws; }
void Player::merge_runs(const std::vector<Segment>& runs) { d_->merge = runs; }
const std::string& Player::merge_note() const { return d_->merge_note; }
void Player::drop_dead_depth(bool on) { d_->drop_depth = on; }
const std::string& Player::depth_note() const { return d_->depth_note; }
void Player::twin_clear(bool on) { d_->twin_clear = on; }
void Player::dont_care_loads(bool on) { d_->dont_care = on; }
void Player::fixed_geometry(const std::vector<uint32_t>& draws) { d_->fixed = draws; }
const std::string& Player::overwrite_note() const { return d_->overwrite_note; }
void Player::set_render_scale(uint32_t out_w, uint32_t out_h) { d_->scale_w = out_w; d_->scale_h = out_h; }
void Player::blend_choices(uint32_t draw, const std::vector<Blend>& choices)
{
    d_->blend_draw = draw;
    d_->blend_k = choices;
}
void Player::select_blend(uint32_t k) { if (k < d_->blend_k.size()) d_->blend_sel = k; }
uint32_t Player::blend_choice() const { return d_->blend_sel; }

const Image* Player::output() const
{
    if (d_->output_slot >= d_->slots.size()) return nullptr;
    const TexSlot& s = d_->slots[d_->output_slot];
    d_->output_img.tex = (__bridge void*)s.tex;
    d_->output_img.w = s.w;
    d_->output_img.h = s.h;
    d_->output_img.mips = s.mips;
    d_->output_img.samples = 1;
    return &d_->output_img;
}

void* Player::output_mtl_texture() const
{
    if (d_->output_slot >= d_->slots.size()) return nullptr;
    return (__bridge void*)d_->slots[d_->output_slot].tex;
}

uint32_t Player::bound(uint32_t draw, int unit) const
{
    if (!d_->bound_made) {
        d_->bound_made = true;
        d_->bound_cache.clear();
        uint32_t at = 0;
        for (size_t o = 8; o + 8 <= d_->rec.size();) {
            uint32_t op, bytes;
            memcpy(&op, &d_->rec[o], 4);
            memcpy(&bytes, &d_->rec[o + 4], 4);
            const uint8_t* p = &d_->rec[o + 8];
            o += 8 + bytes;
            if (op == REC_MARK) { memcpy(&at, p, 4); continue; }
            if (op == REC_BIND_TARGETS) {
                auto& b = d_->bound_cache[at];
                if (!b.has_target) {
                    uint32_t n, t;
                    memcpy(&n, p, 4);
                    memcpy(&t, p + 8, 4);
                    b.target = n ? t : 0;
                    b.has_target = true;
                }
            }
            if (op == REC_BIND_TEXTURES) {
                auto& b = d_->bound_cache[at];
                if (!b.has_tex) {
                    rec_textures tx;
                    memcpy(&tx, p, sizeof tx);
                    b.mask = tx.mask;
                    for (int u = 0; u < 16; u++) b.handle[u] = tx.unit[u].handle;
                    b.has_tex = true;
                }
            }
        }
    }
    auto it = d_->bound_cache.find(draw);
    if (it == d_->bound_cache.end()) return 0;
    const auto& b = it->second;
    if (unit < 0) return b.has_target ? b.target : 0;
    if (unit < 16 && b.has_tex) return (b.mask >> unit & 1) ? b.handle[unit] : 0;
    return 0;
}

Player::DrawInfo Player::draw_info(uint32_t draw) const
{
    if (!d_->info_made) {
        d_->info_made = true;
        d_->info_cache.clear();
        struct Sz { uint32_t w, h, mips; };
        std::unordered_map<uint32_t, Sz> sz;
        std::unordered_map<uint32_t, uint32_t> owner;
        auto img = [&](uint32_t h) { for (int i = 0; i < 8 && owner.count(h); i++) h = owner.at(h); return h; };
        uint32_t at = 0, target = 0, pipe = 0;
        rec_textures tx{};
        for (size_t o = 8; o + 8 <= d_->rec.size();) {
            uint32_t op, bytes;
            memcpy(&op, &d_->rec[o], 4);
            memcpy(&bytes, &d_->rec[o + 4], 4);
            const uint8_t* p = &d_->rec[o + 8];
            const uint32_t* w = (const uint32_t*)p;
            o += 8 + bytes;
            switch (op) {
            case REC_TEXTURE_CREATE: sz[w[0]] = { w[2], w[3], w[4] ? w[4] : 1 }; break;
            case REC_TARGET_CREATE:  sz[w[0]] = { w[2], w[3], 1 }; break;
            case REC_SURFACE_VIEW: case REC_SRGB_VIEW: case REC_COLOR_SNAPSHOT: owner[w[0]] = w[1]; break;
            case REC_MARK: at = w[0]; break;
            case REC_BIND_TARGETS: target = w[0] ? w[2] : 0; break;
            case REC_BIND_PIPELINE: pipe = w[0]; break;
            case REC_BIND_TEXTURES: memcpy(&tx, p, sizeof tx); break;
            case REC_DRAW: {
                if (d_->info_cache.count(at)) break;
                DrawInfo di;
                di.nverts = w[1]; di.stride = w[2];
                if (auto it = d_->pipe_recs.find(pipe); it != d_->pipe_recs.end())
                    di.blend = it->second.hdr.rs[RS_BLEND];
                if (auto it = sz.find(img(target)); it != sz.end()) {
                    di.target_w = it->second.w; di.target_h = it->second.h;
                }
                if (tx.mask & 1) {
                    di.tex = img(tx.unit[0].handle);
                    if (auto it = sz.find(di.tex); it != sz.end()) {
                        di.tex_w = it->second.w; di.tex_h = it->second.h; di.tex_mips = it->second.mips;
                    }
                }
                d_->info_cache[at] = di;
                break;
            }
            default: break;
            }
        }
    }
    auto it = d_->info_cache.find(draw);
    return it != d_->info_cache.end() ? it->second : DrawInfo();
}

uint32_t Player::draws() const
{
    uint32_t n = 0, at = 0;
    for (size_t o = 8; o + 8 <= d_->rec.size();) {
        uint32_t op, bytes;
        memcpy(&op, &d_->rec[o], 4);
        memcpy(&bytes, &d_->rec[o + 4], 4);
        if (op == REC_MARK) memcpy(&at, &d_->rec[o + 8], 4);
        if (op == REC_DRAW && at < REC_VARIANT_MARK) n++;
        o += 8 + bytes;
    }
    return n;
}

bool Player::recorded_ps(uint32_t draw, uint32_t reg, float out[4]) const
{
    uint32_t at = 0, ps_n = 0;
    const uint8_t* ps = nullptr;
    for (size_t o = 8; o + 8 <= d_->rec.size();) {
        uint32_t op, bytes;
        memcpy(&op, &d_->rec[o], 4);
        memcpy(&bytes, &d_->rec[o + 4], 4);
        const uint8_t* p = &d_->rec[o + 8];
        o += 8 + bytes;
        if (op == REC_MARK) memcpy(&at, p, 4);
        else if (op == REC_PS_CONST) { ps = p; ps_n = bytes; }
        else if (op == REC_DRAW && at == draw) {
            if (!ps || (size_t)(reg + 1) * 16 > ps_n) return false;
            memcpy(out, ps + (size_t)reg * 16, 16);
            return true;
        }
    }
    return false;
}

std::vector<uint32_t> Player::samplers_of(uint32_t obj, uint32_t last) const
{
    std::unordered_map<uint32_t, uint32_t> owner;
    auto img = [&](uint32_t h) { for (int i = 0; i < 8 && owner.count(h); i++) h = owner.at(h); return h; };
    std::vector<uint32_t> out;
    uint32_t at = 0;
    rec_textures tx{};
    for (size_t o = 8; o + 8 <= d_->rec.size();) {
        uint32_t op, bytes;
        memcpy(&op, &d_->rec[o], 4);
        memcpy(&bytes, &d_->rec[o + 4], 4);
        const uint8_t* p = &d_->rec[o + 8];
        const uint32_t* w = (const uint32_t*)p;
        o += 8 + bytes;
        switch (op) {
        case REC_SURFACE_VIEW: case REC_SRGB_VIEW: case REC_COLOR_SNAPSHOT: owner[w[0]] = w[1]; break;
        case REC_MARK: at = w[0]; break;
        case REC_BIND_TEXTURES: memcpy(&tx, p, sizeof tx); break;
        case REC_DRAW:
            if (at > last || at >= REC_VARIANT_MARK) break;
            for (int u = 0; u < 16; u++)
                if ((tx.mask >> u & 1) && img(tx.unit[u].handle) == img(obj)) { out.push_back(at); break; }
            break;
        default: break;
        }
    }
    return out;
}

Player::Patch* Player::patch(uint32_t draw)
{
    auto it = d_->patches.find(draw);
    return it == d_->patches.end() ? nullptr : &it->second;
}

bool Player::instance(uint32_t draw, const std::vector<InstanceSource>& sources, uint32_t a, uint32_t b, std::string& err)
{
    d_->inst_draw = draw;
    Impl::InstRecorded recd;
    if (!d_->inst_recorded(recd, err)) { d_->inst_draw = 0; return false; }
    if (a >= sources.size() || b >= sources.size()) { err = "instance: no such source"; d_->inst_draw = 0; return false; }
    d_->inst_src = sources;
    d_->inst_a = a;
    d_->inst_b = b;
    return true;
}

void Player::recorded_sources(int& a, int& b) const
{
    a = b = -1;
    Impl::InstRecorded recd;
    std::string err;
    if (!d_->inst_recorded(recd, err)) return;
    if (recd.nv > 4 && (const uint8_t*)recd.idx == (const uint8_t*)recd.verts + 4 * (size_t)recd.stride) return;
    const uint32_t nq = recd.nv / 4, sf = recd.stride / 4;
    auto matches = [&](const InstanceSource& s, int slot, int first) {
        if (s.count < nq) return false;
        const float* p = (const float*)s.points;
        for (uint32_t q = 0; q < nq; q++)
            if (memcmp(recd.verts + (size_t)q * 4 * sf + slot * 4, p + (size_t)q * 12 + first * 4, 16)) return false;
        return true;
    };
    for (size_t i = 0; i < d_->inst_src.size() && a < 0; i++)
        if (matches(d_->inst_src[i], recd.slot[0], 0) && matches(d_->inst_src[i], recd.slot[1], 1) &&
            matches(d_->inst_src[i], recd.slot[2], 2))
            a = (int)i;
    for (size_t i = 0; i < d_->inst_src.size() && b < 0 && recd.slot[5] >= 0; i++)
        if (matches(d_->inst_src[i], recd.slot[5], 0)) b = (int)i;
}

bool Player::check_sources(uint32_t, uint32_t, std::string& report) const
{
    report = "not used in live Metal backend";
    return false;
}

void Player::select_sources(uint32_t a, uint32_t b)
{
    const bool live = !d_->inst_at.empty();
    const size_t n = live ? d_->inst_at.size() : d_->inst_src.size();
    if (a >= n || b >= n) return;
    d_->inst_a = a;
    d_->inst_b = b;
    if (live) d_->inst_n = std::min(d_->inst_count[a], d_->inst_count[b]);
}

uint32_t Player::instances() const { return d_->inst_n; }
uint32_t Player::variants() const { return (uint32_t)d_->inst_vars.size(); }
Player::Patch* Player::variant_patch(uint32_t k)
{
    return k < d_->inst_vars.size() ? patch(d_->inst_vars[k].mark) : nullptr;
}
bool Player::variant_has_b(uint32_t k) const { return k < d_->inst_vars.size() && d_->inst_vars[k].has_b; }
uint32_t Player::variant() const { return d_->inst_var; }

void Player::select_instanced(uint32_t variant, uint32_t a, uint32_t b)
{
    if (variant >= d_->inst_vars.size() || a >= d_->inst_at.size() || b >= d_->inst_at.size()) return;
    d_->inst_var = variant;
    d_->inst_a = a;
    d_->inst_b = b;
    d_->inst_n = std::min(d_->inst_count[a], d_->inst_count[b]);
}

// ---- Player::prepare (compile MSL, allocate lean Metal resources, build plan)

bool Player::prepare(uint32_t last_draw, std::string& err, const std::vector<uint32_t>& per_frame,
                     const std::vector<Carry>& carry, const std::vector<Segment>& segments,
                     const std::vector<Read>& reads)
{
    @autoreleasepool {
        for (size_t i = 0; i < segments.size(); i++) {
            const Segment& s = segments[i];
            if (s.first < 2 || s.last < s.first || s.last > last_draw ||
                (i && s.first != segments[i - 1].last + 1) || segments.size() > 32) {
                err = "invalid segment bounds";
                return false;
            }
        }
        d_->segs = segments;

        // Collect per-frame draws + variants of inst_draw.
        std::vector<uint32_t> pf = per_frame;
        if (d_->inst_draw) {
            uint32_t dr = 0;
            for (size_t o = 8; o + 8 <= d_->rec.size();) {
                uint32_t op, bytes;
                memcpy(&op, &d_->rec[o], 4);
                memcpy(&bytes, &d_->rec[o + 4], 4);
                if (op == REC_MARK) {
                    memcpy(&dr, &d_->rec[o + 8], 4);
                    if (dr >= REC_VARIANT_MARK && (dr & 0xFFu) == d_->inst_draw) pf.push_back(dr);
                }
                o += 8 + bytes;
            }
        }
        std::sort(pf.begin(), pf.end());
        auto is_pf = [&](uint32_t dr) { return std::binary_search(pf.begin(), pf.end(), dr); };
        auto is_skipped = [&](uint32_t dr) {
            return !d_->skip.empty() && std::find(d_->skip.begin(), d_->skip.end(), dr) != d_->skip.end();
        };
        auto is_fixed = [&](uint32_t dr) {
            return std::find(d_->fixed.begin(), d_->fixed.end(), dr) != d_->fixed.end();
        };

        // Pass 1: discover needed objects, sRGB views, mip-slice aliases, lazy segment-only targets,
        // needed pipelines, and static/dyn buffer sizes.
        std::unordered_map<uint32_t, bool> needed;
        std::unordered_map<uint32_t, bool> srgb_target;
        std::unordered_map<uint32_t, uint32_t> shows;      // view/srgb/snapshot -> source
        std::unordered_map<uint32_t, bool> sampled;        // actually sampled by non-skipped drawn draws
        std::unordered_map<uint32_t, bool> used_outside_opt_seg;
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> mip_alias;   // surf -> (tex, mip)
        std::unordered_map<uint32_t, bool> tex_is_mip_aliased;
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> tex_dims;    // id -> (w, h)
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> ms_grid_of;  // target -> (sx, sy)
        std::set<uint32_t> needed_pipes;

        // Identify which segments are "always drawn" vs optional (glitch / start_fx).
        // In FuryScene, a segment containing draws 517..536 (main_bit_) is always drawn;
        // backdrop/start chains and alternatives are optional.
        auto in_optional_seg = [&](uint32_t dr) -> bool {
            for (const Segment& s : segments) {
                if (dr >= s.first && dr <= s.last) {
                    // Main segment (band..resolve) contains at(25); heuristically detect by size:
                    // chains (5 draws), strips (501 draws), blend/level (1 draw). Main has ~20 draws.
                    const uint32_t len = s.last - s.first + 1;
                    return !(len >= 15 && len <= 30);
                }
            }
            return false;
        };

        // Track snapshot readers to prove zero-copy swap safety (e.g. trail 0xa = 0x6).
        std::unordered_map<uint32_t, uint32_t> snap_src;   // snap_id -> src_target
        std::unordered_map<uint32_t, std::vector<uint32_t>> readers_of_obj;

        // Track static RGBA8 textures whose swizzled RGB is proven 100% white (255,255,255)
        // across every uploaded mip, and pipelines only bound as instanced draws with such a texture.
        struct TexMeta { uint32_t fmt = 0; uint32_t sel[4]{ 3, 0, 1, 2 }; bool uploaded = false; bool white_rgb = true; };
        std::unordered_map<uint32_t, TexMeta> static_tex_meta;
        std::unordered_map<uint32_t, bool> pipe_white_sprite;

        uint64_t static_need = 0, dyn_need = 0;
        const uint64_t kAlign = 256;   // Metal constant buffer offset alignment (works on all Macs)
        {
            uint32_t dr = 0, pipe = 0, ntargets = 0, targets[4]{}, sx = 1, sy = 1;
            uint32_t vs_n = 0, ps_n = 0;
            rec_textures tx{};
            for (size_t o = 8; o + 8 <= d_->rec.size();) {
                uint32_t op, bytes;
                memcpy(&op, &d_->rec[o], 4);
                memcpy(&bytes, &d_->rec[o + 4], 4);
                const uint8_t* p = &d_->rec[o + 8];
                const uint32_t* w = (const uint32_t*)p;
                o += 8 + bytes;
                if (op == REC_MARK) dr = w[0];
                else if (op == REC_TEXTURE_CREATE) {
                    tex_dims[w[0]] = { w[2], w[3] };
                    TexMeta tm;
                    tm.fmt = w[1];
                    tm.sel[0] = w[8]; tm.sel[1] = w[9]; tm.sel[2] = w[10]; tm.sel[3] = w[11];
                    tm.white_rgb = (w[1] == 3);
                    static_tex_meta[w[0]] = tm;
                } else if (op == REC_TEXTURE_UPLOAD) {
                    auto it = static_tex_meta.find(w[0]);
                    if (it != static_tex_meta.end() && it->second.white_rgb) {
                        it->second.uploaded = true;
                        const uint32_t uw = w[3], uh = w[4], rb = w[5];
                        const uint8_t* rows = p + 28;
                        const uint32_t map[3] = { it->second.sel[1], it->second.sel[2], it->second.sel[3] };
                        for (uint32_t y = 0; y < uh && it->second.white_rgb; y++) {
                            const uint8_t* row = rows + (size_t)y * rb;
                            for (uint32_t x = 0; x < uw; x++) {
                                const uint8_t* px = row + x * 4;
                                for (int c = 0; c < 3; c++) {
                                    const uint8_t v = (map[c] < 4) ? px[map[c]] : (map[c] == REC_SEL_ONE ? 255u : 0u);
                                    if (v != 255u) { it->second.white_rgb = false; break; }
                                }
                                if (!it->second.white_rgb) break;
                            }
                        }
                    }
                }
                else if (op == REC_TARGET_CREATE) tex_dims[w[0]] = { w[2], w[3] };
                else if (op == REC_SURFACE_VIEW) shows[w[0]] = w[1];
                else if (op == REC_SRGB_VIEW) { shows[w[0]] = w[1]; srgb_target[w[1]] = true; }
                else if (op == REC_COLOR_SNAPSHOT) { shows[w[0]] = w[1]; snap_src[w[0]] = w[1]; }
                else if (op == REC_BIND_PIPELINE) pipe = w[0];
                else if (op == REC_BIND_TARGETS) {
                    ntargets = std::min(w[0], 4u);
                    for (uint32_t i = 0; i < ntargets; i++) targets[i] = w[2 + i];
                } else if (op == REC_BIND_TEXTURES) memcpy(&tx, w, sizeof tx);
                else if (op == REC_SAMPLE_GRID) { sx = w[0] ? w[0] : 1; sy = w[1] ? w[1] : 1; }
                else if (op == REC_VS_CONST) vs_n = bytes;
                else if (op == REC_PS_CONST) ps_n = bytes;
                else if (op == REC_COPY_TARGET && dr <= last_draw) {
                    const uint32_t tex_id = w[0], mip = w[1], surf_id = w[2], cw = w[3], ch = w[4];
                    needed[tex_id] = true;
                    needed[surf_id] = true;
                    if (!in_optional_seg(dr)) {
                        used_outside_opt_seg[tex_id] = true;
                        used_outside_opt_seg[surf_id] = true;
                    }
                    auto td = tex_dims.find(tex_id);
                    if (td != tex_dims.end()) {
                        const uint32_t mw = std::max(1u, td->second.first >> mip);
                        const uint32_t mh = std::max(1u, td->second.second >> mip);
                        if (mw == cw && mh == ch) {
                            mip_alias[surf_id] = { tex_id, mip };
                            tex_is_mip_aliased[tex_id] = true;
                        }
                    }
                } else if (op == REC_DRAW) {
                    const bool variant = dr >= REC_VARIANT_MARK;
                    if (!variant && (dr > last_draw || is_skipped(dr))) continue;
                    if (variant && (!d_->inst_draw || (dr & 0xFFu) != d_->inst_draw)) continue;
                    needed_pipes.insert(pipe);
                    const bool is_inst = (dr == d_->inst_draw) || variant;
                    bool ok_ws = false;
                    if (is_inst && (tx.mask & 1u)) {
                        uint32_t h0 = tx.unit[0].handle;
                        for (int k = 0; k < 6 && shows.count(h0); k++) h0 = shows[h0];
                        auto tm = static_tex_meta.find(h0);
                        if (tm != static_tex_meta.end() && tm->second.uploaded && tm->second.white_rgb)
                            ok_ws = true;
                    }
                    auto wsit = pipe_white_sprite.find(pipe);
                    if (wsit == pipe_white_sprite.end()) pipe_white_sprite[pipe] = ok_ws;
                    else wsit->second = wsit->second && ok_ws;
                    const bool opt = !variant && in_optional_seg(dr);
                    for (uint32_t i = 0; i < ntargets; i++) {
                        needed[targets[i]] = true;
                        if (!opt) used_outside_opt_seg[targets[i]] = true;
                        if (sx * sy > 1) ms_grid_of[targets[i]] = { sx, sy };
                    }
                    for (uint32_t u = 0; u < 16; u++) {
                        if (!(tx.mask >> u & 1)) continue;
                        uint32_t h = tx.unit[u].handle;
                        needed[h] = true;
                        sampled[h] = true;
                        readers_of_obj[h].push_back(dr);
                        if (!opt) used_outside_opt_seg[h] = true;
                        for (int k = 0; k < 6 && shows.count(h); k++) {
                            h = shows[h];
                            sampled[h] = true;
                            readers_of_obj[h].push_back(dr);
                            if (!opt) used_outside_opt_seg[h] = true;
                        }
                    }
                    const bool kept = is_pf(dr);
                    uint64_t sz = ((vs_n + kAlign - 1) / kAlign) * kAlign +
                                  ((ps_n + kAlign - 1) / kAlign) * kAlign;
                    if (dr != d_->inst_draw && !variant) {
                        sz += ((uint64_t)w[1] * w[2] + 15) / 16 * 16;
                        sz += ((uint64_t)w[3] * 4 + 15) / 16 * 16;
                    }
                    (kept ? dyn_need : static_need) += sz;
                }
            }
            // Propagate `needed` and `srgb_target` through views/snapshots.
            std::vector<uint32_t> nids;
            for (const auto& kv : needed) nids.push_back(kv.first);
            for (uint32_t h : nids)
                for (int k = 0; k < 8 && shows.count(h); k++) needed[h = shows[h]] = true;
            std::vector<uint32_t> sids;
            for (const auto& kv : srgb_target) sids.push_back(kv.first);
            for (uint32_t h : sids)
                for (int k = 0; k < 8 && shows.count(h); k++) srgb_target[h = shows[h]] = true;
            // Propagate non-optional usage for aliased textures & carries & reads.
            for (const Carry& c : carry) {
                needed[c.from] = needed[c.to] = true;
                used_outside_opt_seg[c.from] = used_outside_opt_seg[c.to] = true;
            }
            for (const Read& r : reads) {
                needed[r.obj] = true;
                used_outside_opt_seg[r.obj] = true;
            }
            for (const auto& kv : mip_alias) {
                if (ms_grid_of.count(kv.first)) {
                    // Never mip-alias an antialiased target.
                    tex_is_mip_aliased.erase(kv.second.first);
                }
            }
        }

        // Pass 2: translate ONLY needed pipelines' HLSL -> one deduplicated MSL library & compile!
        std::map<std::tuple<std::string, std::vector<uint8_t>, uint32_t, bool>, TranslatedShader> vs_cache;
        std::map<std::pair<std::string, bool>, TranslatedShader> ps_cache;
        std::unordered_map<uint32_t, std::string> pipe_vs_fn, pipe_ps_fn;
        std::unordered_map<uint32_t, uint16_t> pipe_tex_mask;
        std::set<uint32_t> fc_sizes;
        std::set<uint32_t> io_masks;
        std::string all_msl;
        all_msl.reserve(96 * 1024);

        for (uint32_t pid : needed_pipes) {
            auto it = d_->pipe_recs.find(pid);
            if (it == d_->pipe_recs.end()) { err = "missing pipeline " + std::to_string(pid); return false; }
            const auto& pr = it->second;

            const bool flat_sprite =
                pipe_white_sprite[pid] && is_sprite_multiply_ps(pr.ps_hlsl) && vs_o1_independent_of_v3(pr.vs_hlsl);

            auto pkey = std::make_pair(pr.ps_hlsl, flat_sprite);
            auto pit = ps_cache.find(pkey);
            if (pit == ps_cache.end()) {
                TranslatedShader ts;
                const std::string fn = "ps_" + std::to_string(ps_cache.size());
                if (!translate_ps_hlsl(pr.ps_hlsl, fn, flat_sprite, ts)) {
                    err = "HLSL->MSL fragment translation failed for pipeline " + std::to_string(pid);
                    return false;
                }
                fc_sizes.insert(ts.ps_fc_count);
                if (!flat_sprite) io_masks.insert(ts.ps_in_mask);
                pit = ps_cache.emplace(std::move(pkey), std::move(ts)).first;
            }
            const uint32_t ps_in_mask = pit->second.ps_in_mask;
            pipe_ps_fn[pid] = pit->second.fn_name;
            pipe_tex_mask[pid] = pit->second.ps_tex_mask;

            std::vector<uint8_t> la(pr.hdr.layout_attrs, pr.hdr.layout_attrs + std::min(pr.hdr.layout_count, 16u));
            auto vkey = std::make_tuple(pr.vs_hlsl, la, ps_in_mask, flat_sprite);
            auto vit = vs_cache.find(vkey);
            if (vit == vs_cache.end()) {
                TranslatedShader ts;
                const std::string fn = "vs_" + std::to_string(vs_cache.size());
                if (!translate_vs_hlsl(pr.vs_hlsl, pr.hdr, fn, ps_in_mask, flat_sprite, ts)) {
                    err = "HLSL->MSL vertex translation failed for pipeline " + std::to_string(pid);
                    return false;
                }
                vit = vs_cache.emplace(std::move(vkey), std::move(ts)).first;
            }
            pipe_vs_fn[pid] = vit->second.fn_name;
        }

        all_msl += kMslPreamble;
        for (uint32_t m : io_masks) all_msl += emit_io_struct(m);
        for (uint32_t n : fc_sizes) {
            all_msl += "struct PSConst_" + std::to_string(n) + " { float4 fp_constants[" + std::to_string(n) + "]; float4 fp_alpha; };\n";
        }
        for (const auto& kv : vs_cache) all_msl += kv.second.msl;
        for (const auto& kv : ps_cache) all_msl += kv.second.msl;

        MTLCompileOptions* copts = [[MTLCompileOptions alloc] init];
        if (@available(macOS 15.0, *)) {
            copts.mathMode = MTLMathModeFast;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            copts.fastMathEnabled = YES;
#pragma clang diagnostic pop
        }
        NSError* msl_err = nil;
        NSString* ns_msl = [[NSString alloc] initWithBytes:all_msl.data()
                                                    length:all_msl.size()
                                                  encoding:NSUTF8StringEncoding];
        d_->lib = [d_->mtl_dev() newLibraryWithSource:ns_msl options:copts error:&msl_err];
        if (!d_->lib) {
            err = std::string("Metal shader library compile failed: ") +
                  (msl_err ? msl_err.localizedDescription.UTF8String : "unknown");
            return false;
        }
        if (fury_time_on()) fury_time_stage("player: MSL library compiled");

        auto set_rpd_samples = [](MTLRenderPipelineDescriptor* rpd, NSUInteger samples) {
            if (@available(macOS 13.0, *)) {
                rpd.rasterSampleCount = samples;
            } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                rpd.sampleCount = samples;
#pragma clang diagnostic pop
            }
        };

        // Build MSAA conversion PSOs only if any target actually uses MSAA.
        if (!ms_grid_of.empty()) {
            auto make_ms_pso = [&](const char* fs_name, NSUInteger samples) -> id<MTLRenderPipelineState> {
                MTLRenderPipelineDescriptor* rpd = [[MTLRenderPipelineDescriptor alloc] init];
                rpd.vertexFunction = [d_->lib newFunctionWithName:@"ms_vs"];
                rpd.fragmentFunction = [d_->lib newFunctionWithName:[NSString stringWithUTF8String:fs_name]];
                rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                set_rpd_samples(rpd, samples);
                NSError* pe = nil;
                return [d_->mtl_dev() newRenderPipelineStateWithDescriptor:rpd error:&pe];
            };
            d_->ms_cres_2x1 = make_ms_pso("ms_cres_2x1", 1);
            d_->ms_cunres_2x1 = make_ms_pso("ms_cunres_2x1", 2);
            d_->ms_cres_2x2 = make_ms_pso("ms_cres_2x2", 1);
            d_->ms_cunres_2x2 = make_ms_pso("ms_cunres_2x2", 4);
        }

        // Helper to build/cache Metal PSOs by (pipe_id, ms_key, instanced).
        std::map<std::tuple<uint32_t, uint32_t, bool>, uint32_t> pso_cache;
        auto get_pso = [&](uint32_t pid, uint32_t ms_key, bool instanced) -> uint32_t {
            const auto key = std::make_tuple(pid, ms_key, instanced);
            auto it = pso_cache.find(key);
            if (it != pso_cache.end()) return it->second;

            const auto& pr = d_->pipe_recs.at(pid);
            const rec_pipeline& r = pr.hdr;
            const uint32_t* rs = r.rs;

            MTLRenderPipelineDescriptor* rpd = [[MTLRenderPipelineDescriptor alloc] init];
            rpd.vertexFunction = [d_->lib newFunctionWithName:[NSString stringWithUTF8String:pipe_vs_fn[pid].c_str()]];
            rpd.fragmentFunction = [d_->lib newFunctionWithName:[NSString stringWithUTF8String:pipe_ps_fn[pid].c_str()]];

            MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
            if (instanced) {
                bool has_b = false;
                for (uint32_t s = 0; s < r.layout_count && s < 16; s++) {
                    const uint32_t a = r.layout_attrs[s];
                    const uint32_t bind = (a == 3) ? 0 : (a == 5 ? 2 : 1);
                    const uint32_t off = (a <= 2) ? a * 16 : 0;
                    vd.attributes[s].format = MTLVertexFormatFloat4;
                    vd.attributes[s].offset = off;
                    vd.attributes[s].bufferIndex = bind;
                    if (a == 5) has_b = true;
                }
                vd.layouts[0].stride = 16;
                vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
                vd.layouts[1].stride = 48;
                vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
                if (has_b) {
                    vd.layouts[2].stride = 48;
                    vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
                }
            } else {
                for (uint32_t s = 0; s < r.layout_count && s < 16; s++) {
                    vd.attributes[s].format = MTLVertexFormatFloat4;
                    vd.attributes[s].offset = s * 16;
                    vd.attributes[s].bufferIndex = 0;
                }
                vd.layouts[0].stride = r.stride;
                vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
            }
            rpd.vertexDescriptor = vd;

            const uint32_t si = ms_key & 3u;
            set_rpd_samples(rpd, (si == 2u) ? 4 : (si == 1u ? 2 : 1));
            rpd.alphaToCoverageEnabled = ((ms_key >> 4) & 1u) != 0;
            rpd.alphaToOneEnabled = ((ms_key >> 8) & 1u) != 0;

            MTLColorWriteMask wm = MTLColorWriteMaskNone;
            if ((rs[RS_COLOR_MASK] >> 16) & 0xFF) wm |= MTLColorWriteMaskRed;
            if ((rs[RS_COLOR_MASK] >> 8) & 0xFF) wm |= MTLColorWriteMaskGreen;
            if (rs[RS_COLOR_MASK] & 0xFF) wm |= MTLColorWriteMaskBlue;
            if ((rs[RS_COLOR_MASK] >> 24) & 0xFF) wm |= MTLColorWriteMaskAlpha;

            const uint32_t rt_count = r.rt_count ? std::min(r.rt_count, 4u) : 1u;
            const MTLPixelFormat rt_fmt = be_format(r.rt_fmt);
            for (uint32_t t = 0; t < rt_count; t++) {
                MTLColorWriteMask twm = wm;
                bool blend = rs[RS_BLEND] != 0;
                if (t > 0) {
                    const uint32_t nib = (rs[RS_COLOR_MASK_MRT] >> (t * 4)) & 0xF;
                    twm = MTLColorWriteMaskNone;
                    if (nib & 1) twm |= MTLColorWriteMaskAlpha;
                    if (nib & 2) twm |= MTLColorWriteMaskRed;
                    if (nib & 4) twm |= MTLColorWriteMaskGreen;
                    if (nib & 8) twm |= MTLColorWriteMaskBlue;
                    blend = ((rs[RS_BLEND_MRT] >> t) & 1) != 0;
                }
                MTLRenderPipelineColorAttachmentDescriptor* ca = rpd.colorAttachments[t];
                ca.pixelFormat = rt_fmt;
                ca.writeMask = twm;
                ca.blendingEnabled = blend;
                if (blend) {
                    ca.sourceRGBBlendFactor = gcm_blend_factor(rs[RS_SF_RGB]);
                    ca.destinationRGBBlendFactor = gcm_blend_factor(rs[RS_DF_RGB]);
                    ca.rgbBlendOperation = gcm_blend_op(rs[RS_EQ_RGB]);
                    ca.sourceAlphaBlendFactor = gcm_blend_factor(rs[RS_SF_A]);
                    ca.destinationAlphaBlendFactor = gcm_blend_factor(rs[RS_DF_A]);
                    ca.alphaBlendOperation = gcm_blend_op(rs[RS_EQ_A]);
                }
            }

            if (@available(macOS 11.0, *)) {
                if (d_->g.bin_archive) {
                    id<MTLBinaryArchive> arch = (__bridge id<MTLBinaryArchive>)d_->g.bin_archive;
                    rpd.binaryArchives = @[ arch ];
                }
            }

            NSError* pe = nil;
            id<MTLRenderPipelineState> pso = [d_->mtl_dev() newRenderPipelineStateWithDescriptor:rpd error:&pe];
            if (!pso) {
                fprintf(stderr, "player(metal): PSO failed for pipe %u: %s\n", pid,
                        pe ? pe.localizedDescription.UTF8String : "unknown");
            } else if (@available(macOS 11.0, *)) {
                if (d_->g.bin_archive) {
                    id<MTLBinaryArchive> arch = (__bridge id<MTLBinaryArchive>)d_->g.bin_archive;
                    NSError* ae = nil;
                    if ([arch addRenderPipelineFunctionsWithDescriptor:rpd error:&ae]) {
                        d_->g.bin_archive_dirty = true;
                    }
                }
            }
            const uint32_t idx = (uint32_t)d_->psos.size();
            d_->psos.push_back(pso);
            d_->pso_tex_masks.push_back(pipe_tex_mask[pid]);
            pso_cache[key] = idx;
            return idx;
        };

        // Allocate static, dyn, and instance Metal buffers.
        // On unified memory (Apple Silicon), StorageModeShared avoids duplicate RAM & staging copies;
        // on discrete GPUs (Intel/AMD), stage once into StorageModePrivate (zero deprecated Managed API).
        const uint64_t static_alloc = std::max<uint64_t>(static_need + 4096, 4096);
        id<MTLBuffer> static_stage = nil;
        uint8_t* static_map = nullptr;
        if (d_->g.has_unified_memory) {
            d_->static_buf = [d_->mtl_dev() newBufferWithLength:(NSUInteger)static_alloc options:MTLResourceStorageModeShared];
            static_map = (uint8_t*)d_->static_buf.contents;
        } else {
            d_->static_buf = [d_->mtl_dev() newBufferWithLength:(NSUInteger)static_alloc options:MTLResourceStorageModePrivate];
            static_stage = [d_->mtl_dev() newBufferWithLength:(NSUInteger)static_alloc options:MTLResourceStorageModeShared];
            static_map = (uint8_t*)static_stage.contents;
        }
        uint64_t static_used = 0;

        uint64_t dyn_used = 0;
        if (dyn_need > 0) {
            d_->dyn_buf = [d_->mtl_dev() newBufferWithLength:(NSUInteger)(dyn_need + 4096) options:MTLResourceStorageModeShared];
            d_->dyn_map = (uint8_t*)d_->dyn_buf.contents;
        }

        // Create 1x1 dummy magenta texture for unbound slots.
        {
            TexSlot ds;
            ds.obj_id = 0;
            ds.kind = 1;
            ds.fmt = MTLPixelFormatRGBA8Unorm;
            ds.w = 1; ds.h = 1; ds.mips = 1;
            d_->dummy_slot = (uint32_t)d_->slots.size();
            d_->slots.push_back(ds);
            d_->ensure_slot_allocated(d_->dummy_slot);
        }

        // Prepare upload command buffer for one-time texture & target seeding.
        id<MTLCommandBuffer> init_cb = [d_->mtl_queue() commandBuffer];
        id<MTLBlitCommandEncoder> init_blit = [init_cb blitCommandEncoder];
        std::vector<id<MTLBuffer>> temp_stage_bufs;

        auto upload_tex = [&](TexSlot& s, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                              const uint8_t* rows, uint32_t row_bytes) {
            d_->ensure_slot_allocated((uint32_t)(&s - d_->slots.data()));
            if (!s.tex) return;
            const bool blk = format_block(s.fmt);
            const uint32_t bpp = format_bytes(s.fmt);
            const uint32_t units = blk ? (w + 3) / 4 : w;
            const uint32_t nrows = blk ? (h + 3) / 4 : h;
            const uint32_t tight = units * bpp;
            id<MTLBuffer> sb = [d_->mtl_dev() newBufferWithLength:(NSUInteger)tight * nrows options:MTLResourceStorageModeShared];
            uint8_t* dst = (uint8_t*)sb.contents;
            if (!blk && s.fmt == MTLPixelFormatRGBA8Unorm && !is_identity_sel(s.sel)) {
                swizzle_rgba8_rows(rows, row_bytes, dst, w, h, s.sel);
            } else {
                for (uint32_t r = 0; r < nrows; r++)
                    memcpy(dst + (size_t)r * tight, rows + (size_t)r * row_bytes, tight);
            }
            temp_stage_bufs.push_back(sb);
            [init_blit copyFromBuffer:sb
                         sourceOffset:0
                    sourceBytesPerRow:tight
                  sourceBytesPerImage:(NSUInteger)tight * nrows
                           sourceSize:MTLSizeMake(w, h, 1)
                            toTexture:s.tex
                     destinationSlice:0
                     destinationLevel:mip
                    destinationOrigin:MTLOriginMake(x, y, 0)];
        };

        {
            const uint8_t magenta[4] = { 255, 0, 255, 255 };
            upload_tex(d_->slots[d_->dummy_slot], 0, 0, 0, 1, 1, magenta, 4);
        }

        // Helper to zero-clear a newly created unseeded target during init.
        std::vector<uint32_t> init_zero_slots;

        // Allocate helpers for static / dyn buffers
        auto alloc_buf = [&](bool dyn, uint64_t bytes, uint64_t align) -> std::pair<uint8_t, uint32_t> {
            if (dyn) {
                const uint64_t at = (dyn_used + align - 1) / align * align;
                dyn_used = at + bytes;
                return { 1, (uint32_t)at };
            }
            const uint64_t at = (static_used + align - 1) / align * align;
            static_used = at + bytes;
            return { 0, (uint32_t)at };
        };
        auto buf_ptr = [&](uint8_t sel, uint32_t off) -> uint8_t* {
            return (sel ? d_->dyn_map : static_map) + off;
        };

        // Pass 3: walk the FREC stream, create texture slots, compile Ops into sections!
        // Optional high-resolution scaling: on 1080.rec (base 1920x1080, non-MSAA), scale full-res
        // (1920x1080) targets to (scale_w x scale_h) and half-res (960x540 + glitch mip chains)
        // proportionally while keeping bloom (480x270) and exposure (240x135) at exact game dims.
        const bool hi_scale = (d_->scale_w >= 1920 && d_->scale_h >= 1080 &&
                               (d_->scale_w != 1920 || d_->scale_h != 1080) && ms_grid_of.empty());
        const uint32_t hi_w = (d_->scale_w + 1u) & ~1u;
        const uint32_t hi_h = (d_->scale_h + 1u) & ~1u;
        const uint32_t half_w = std::max(2u, hi_w / 2u);
        const uint32_t half_h = std::max(2u, hi_h / 2u);
        auto scaled_dims = [&](uint32_t oid, uint32_t w, uint32_t h, bool is_rt_or_chain) -> std::pair<uint32_t, uint32_t> {
            if (!hi_scale || !is_rt_or_chain) return { w, h };
            if (auto ma = mip_alias.find(oid); ma != mip_alias.end()) {
                const uint32_t mip = ma->second.second;
                return { std::max(1u, half_w >> mip), std::max(1u, half_h >> mip) };
            }
            if (w == 1920 && h == 1080) return { hi_w, hi_h };
            if (w == 960 && h == 540)   return { half_w, half_h };
            return { w, h };
        };

        d_->seg_ops.assign(segments.size(), {});
        std::vector<Op>* cur_ops = &d_->pre_ops;
        size_t seg_at = 0;
        d_->blend_sel = (!d_->blend_k.empty() && d_->blend_draw) ? UINT32_MAX : 0;

        struct {
            uint32_t targets[4]{}, ntargets = 0, depth = 0, pipe = 0;
            const uint8_t *vs = nullptr, *ps = nullptr;
            uint32_t vs_n = 0, ps_n = 0;
            rec_textures tex{};
            float vp[4]{}, blend[4]{};
            uint32_t sc[4]{};
            uint32_t sx = 1, sy = 1, aa = 0;
        } st;

        // Track draws that prove overwrite_full (DONT_CARE) for zero-copy snapshot swap detection.
        struct PendingSnap {
            uint32_t snap_slot;
            uint32_t src_slot;
            size_t op_index;
            std::vector<Op>* op_vec;
        };
        std::unordered_map<uint32_t, PendingSnap> pending_snaps;

        uint32_t dr = 0;
        uint32_t inst_base_sx = 1, inst_base_sy = 1, inst_base_aa = 0;
        bool inst_recorded_done = false;
        uint32_t last_target_slot = UINT32_MAX;

        for (size_t o = 8; o + 8 <= d_->rec.size();) {
            uint32_t op, bytes;
            memcpy(&op, &d_->rec[o], 4);
            memcpy(&bytes, &d_->rec[o + 4], 4);
            const uint8_t* p = &d_->rec[o + 8];
            const uint32_t* w = (const uint32_t*)p;
            o += 8 + bytes;

            switch (op) {
            case REC_TEXTURE_CREATE: {
                if (!needed.count(w[0])) break;
                const MTLPixelFormat fmt = be_format(w[1]);
                if (fmt == MTLPixelFormatInvalid) break;
                TexSlot s;
                s.obj_id = w[0];
                s.kind = 1;
                s.fmt = fmt;
                s.rec_w = w[2]; s.rec_h = w[3];
                const bool is_chain_tex = tex_is_mip_aliased.count(w[0]) != 0;
                std::tie(s.w, s.h) = scaled_dims(w[0], w[2], w[3], is_chain_tex);
                s.mips = w[4] ? w[4] : 1;
                s.sel[0] = w[8]; s.sel[1] = w[9]; s.sel[2] = w[10]; s.sel[3] = w[11];
                s.needs_rt = is_chain_tex;
                s.needs_srgb = srgb_target.count(w[0]) != 0;
                s.lazy = !used_outside_opt_seg.count(w[0]);
                const uint32_t idx = (uint32_t)d_->slots.size();
                d_->slots.push_back(s);
                d_->obj_to_slot[w[0]] = idx;
                if (!s.lazy) d_->ensure_slot_allocated(idx);
                break;
            }
            case REC_TEXTURE_UPLOAD: {
                auto it = d_->obj_to_slot.find(w[0]);
                if (it != d_->obj_to_slot.end())
                    upload_tex(d_->slots[it->second], w[2], 0, 0, w[3], w[4], p + 28, w[5]);
                break;
            }
            case REC_TARGET_CREATE: {
                if (!needed.count(w[0])) break;
                const MTLPixelFormat fmt = be_format(w[1]);
                if (fmt == MTLPixelFormatInvalid) break;
                TexSlot s;
                s.obj_id = w[0];
                s.kind = 2;
                s.fmt = fmt;
                s.rec_w = w[2]; s.rec_h = w[3];
                std::tie(s.w, s.h) = scaled_dims(w[0], w[2], w[3], true);
                s.mips = 1;
                s.needs_rt = true;
                s.needs_srgb = srgb_target.count(w[0]) != 0;
                s.lazy = !used_outside_opt_seg.count(w[0]);
                auto ms_it = ms_grid_of.find(w[0]);
                if (ms_it != ms_grid_of.end()) {
                    s.has_ms = true;
                    s.sx = ms_it->second.first;
                    s.sy = ms_it->second.second;
                    s.ms_state = 2;   // initialized synced
                }
                const uint32_t idx = (uint32_t)d_->slots.size();
                d_->slots.push_back(s);
                d_->obj_to_slot[w[0]] = idx;
                // Check if this target will be mip-aliased later (note: REC_TEXTURE_CREATE for tex may appear later!)
                if (!mip_alias.count(w[0]) || s.has_ms) {
                    if (w[4] && s.w == w[2] && s.h == w[3]) {
                        upload_tex(d_->slots[idx], 0, 0, 0, w[2], w[3], p + 24, w[4]);
                    } else if (!s.lazy) {
                        d_->ensure_slot_allocated(idx);
                        init_zero_slots.push_back(idx);
                    }
                }
                break;
            }
            case REC_TARGET_WRITE: {
                auto it = d_->obj_to_slot.find(w[0]);
                if (it != d_->obj_to_slot.end())
                    upload_tex(d_->slots[it->second], 0, w[1], w[2], w[3], w[4], p + 24, w[5]);
                break;
            }
            case REC_SURFACE_VIEW: {
                auto it = d_->obj_to_slot.find(w[1]);
                if (it != d_->obj_to_slot.end()) {
                    d_->obj_to_slot[w[0]] = it->second;
                    d_->obj_is_srgb[w[0]] = false;
                }
                break;
            }
            case REC_SRGB_VIEW: {
                auto it = d_->obj_to_slot.find(w[1]);
                if (it != d_->obj_to_slot.end()) {
                    d_->obj_to_slot[w[0]] = it->second;
                    d_->obj_is_srgb[w[0]] = true;
                }
                break;
            }
            case REC_DEPTH_CREATE:
                // Depth test is dropped on draw 1 (clears to 1.0, LEQUAL, never writes); no other draw tests depth.
                break;
            case REC_COLOR_SNAPSHOT: {
                if (!needed.count(w[0])) break;
                auto sit = d_->obj_to_slot.find(w[1]);
                if (sit == d_->obj_to_slot.end()) break;
                const uint32_t src_slot = sit->second;
                TexSlot s;
                s.obj_id = w[0];
                s.kind = 1;
                s.fmt = d_->slots[src_slot].fmt;
                s.w = d_->slots[src_slot].w;
                s.h = d_->slots[src_slot].h;
                s.rec_w = d_->slots[src_slot].rec_w;
                s.rec_h = d_->slots[src_slot].rec_h;
                s.mips = 1;
                s.needs_rt = true;   // allow zero-copy ping-pong swap with src_slot if proven safe!
                s.lazy = !used_outside_opt_seg.count(w[0]);
                const uint32_t dst_slot = (uint32_t)d_->slots.size();
                d_->slots.push_back(s);
                d_->obj_to_slot[w[0]] = dst_slot;
                if (!s.lazy) {
                    d_->ensure_slot_allocated(dst_slot);
                    init_zero_slots.push_back(dst_slot);
                }
                if (sampled.count(w[0])) {
                    Op cop;
                    cop.kind = OpKind::BlitCopy;
                    cop.src_slot = src_slot;
                    cop.dst_slot = dst_slot;
                    cop.copy_w = s.w;
                    cop.copy_h = s.h;
                    const size_t op_i = cur_ops->size();
                    cur_ops->push_back(cop);
                    // Record candidate for zero-copy ping-pong upgrade if the very next draw
                    // overwrites src_slot completely (DONT_CARE) and is the sole reader of dst_slot!
                    const auto& rds = readers_of_obj[w[0]];
                    if (!d_->slots[src_slot].has_ms && rds.size() == 1) {
                        pending_snaps[src_slot] = { dst_slot, src_slot, op_i, cur_ops };
                    }
                }
                break;
            }
            case REC_COPY_TARGET: {
                if (dr > last_draw) break;
                auto dit = d_->obj_to_slot.find(w[0]);
                auto sit = d_->obj_to_slot.find(w[2]);
                if (dit == d_->obj_to_slot.end() || sit == d_->obj_to_slot.end()) break;
                const uint32_t dst_slot = dit->second, src_slot = sit->second;
                // Upgrade to zero-copy mip-slice view when possible!
                if (mip_alias.count(w[2]) && mip_alias[w[2]].first == w[0] &&
                    !d_->slots[src_slot].has_ms && d_->slots[src_slot].alias_parent < 0) {
                    d_->slots[src_slot].alias_parent = (int)dst_slot;
                    d_->slots[src_slot].alias_mip = w[1];
                    d_->slots[src_slot].tex = nil;
                    d_->slots[dst_slot].needs_rt = true;
                    // No runtime blit needed — rendering to src_slot writes directly into dst_slot's mip!
                    d_->written_objs.push_back(w[0]);
                    break;
                }
                Op cop;
                cop.kind = OpKind::BlitCopy;
                cop.src_slot = src_slot;
                cop.dst_slot = dst_slot;
                cop.dst_mip = w[1];
                cop.copy_w = d_->slots[src_slot].w;
                cop.copy_h = d_->slots[src_slot].h;
                cur_ops->push_back(cop);
                d_->written_objs.push_back(w[0]);
                break;
            }
            case REC_CLEAR_COLOR: case REC_CLEAR_COLOR_RECT: {
                auto it = d_->obj_to_slot.find(w[0]);
                if (it == d_->obj_to_slot.end()) break;
                Op cop;
                cop.kind = OpKind::ClearColor;
                cop.target_slots[0] = it->second;
                cop.ntargets = 1;
                memcpy(cop.clear_rgba, p + 4, 16);
                cur_ops->push_back(cop);
                if (dr <= last_draw) d_->written_objs.push_back(w[0]);
                break;
            }
            case REC_CLEAR_DS: case REC_CLEAR_DS_RECT: break;
            case REC_SAMPLE_GRID: st.sx = w[0] ? w[0] : 1; st.sy = w[1] ? w[1] : 1; st.aa = w[2]; break;
            case REC_BIND_TARGETS:
                st.ntargets = std::min(w[0], 4u);
                st.depth = w[1];
                for (uint32_t i = 0; i < st.ntargets; i++) st.targets[i] = w[2 + i];
                break;
            case REC_BIND_PIPELINE: st.pipe = w[0]; break;
            case REC_VS_CONST: st.vs = p; st.vs_n = bytes; break;
            case REC_PS_CONST: st.ps = p; st.ps_n = bytes; break;
            case REC_BIND_TEXTURES: memcpy(&st.tex, p, sizeof st.tex); break;
            case REC_VIEWPORT: memcpy(st.vp, p, 16); break;
            case REC_SCISSOR: memcpy(st.sc, p, 16); break;
            case REC_BLEND_CONST: memcpy(st.blend, p, 16); break;
            case REC_MARK:
                dr = w[0];
                if (seg_at < segments.size() && dr == segments[seg_at].first) {
                    cur_ops = &d_->seg_ops[seg_at++];
                } else if (!segments.empty() && dr == segments.back().last + 1) {
                    cur_ops = &d_->tail_ops;
                }
                break;
            case REC_DRAW: {
                if (dr >= REC_VARIANT_MARK) {
                    if (!d_->inst_draw || (dr & 0xFFu) != d_->inst_draw || !inst_recorded_done) break;
                    const auto [vsb, vso] = alloc_buf(true, st.vs_n, kAlign);
                    memcpy(buf_ptr(vsb, vso), st.vs, st.vs_n);
                    const auto [psb, pso_off] = alloc_buf(true, st.ps_n, kAlign);
                    memcpy(buf_ptr(psb, pso_off), st.ps, st.ps_n);
                    d_->patches[dr] = { (float(*)[4])buf_ptr(vsb, vso), (float(*)[4])buf_ptr(psb, pso_off), nullptr, 0, 0 };
                    const auto& pr = d_->pipe_recs.at(st.pipe);
                    bool has_b = false;
                    for (uint32_t s = 0; s < pr.hdr.layout_count && s < 16; s++)
                        if (pr.hdr.layout_attrs[s] == 5) has_b = true;
                    const uint32_t msi = (inst_base_sx * inst_base_sy == 2) ? 1 : (inst_base_sx * inst_base_sy == 4 ? 2 : 0);
                    const uint32_t pidx = get_pso(st.pipe, ms_key_of(msi, inst_base_aa), true);
                    d_->inst_vars.push_back({ dr, pidx, vso, pso_off, has_b });
                    break;
                }
                if (dr > last_draw || is_skipped(dr)) break;
                if (!st.ntargets) break;

                const uint32_t nv = w[1], stride = w[2], ni = w[3];
                const bool inst = (dr == d_->inst_draw);
                const bool dyn = is_pf(dr);

                uint8_t vb_sel = 0, ib_sel = 0;
                uint32_t vb_off = 0, ib_off = 0;
                if (inst) {
                    Impl::InstRecorded recd;
                    if (!d_->inst_recorded(recd, err)) return false;
                    for (uint32_t k = 0; k < 4; k++)
                        memcpy(d_->inst_head + 16 * k, recd.verts + (size_t)k * (recd.stride / 4) + recd.slot[3] * 4, 16);
                    memcpy(d_->inst_head + 64, recd.idx, 24);
                } else {
                    if (rec_draw_kept(w, bytes) != nv) {
                        err = "draw " + std::to_string(dr) + " is stripped";
                        return false;
                    }
                    std::tie(vb_sel, vb_off) = alloc_buf(dyn, (uint64_t)nv * stride, 16);
                    memcpy(buf_ptr(vb_sel, vb_off), p + 16, (size_t)nv * stride);
                    if (ni) {
                        std::tie(ib_sel, ib_off) = alloc_buf(dyn, (uint64_t)ni * 4, 16);
                        memcpy(buf_ptr(ib_sel, ib_off), p + 16 + (size_t)nv * stride, (size_t)ni * 4);
                    }
                }
                const auto [vs_sel, vs_off] = alloc_buf(dyn, st.vs_n, kAlign);
                memcpy(buf_ptr(vs_sel, vs_off), st.vs, st.vs_n);
                const auto [ps_sel, ps_off] = alloc_buf(dyn, st.ps_n, kAlign);
                memcpy(buf_ptr(ps_sel, ps_off), st.ps, st.ps_n);

                const bool fixed = is_fixed(dr);
                if (dyn) {
                    d_->patches[dr] = {
                        fixed ? nullptr : (float(*)[4])buf_ptr(vs_sel, vs_off),
                        (float(*)[4])buf_ptr(ps_sel, ps_off),
                        (!inst && !fixed) ? buf_ptr(vb_sel, vb_off) : nullptr,
                        (!inst && !fixed) ? nv : 0,
                        (!inst && !fixed) ? stride : 0
                    };
                }

                const uint32_t t0_slot = d_->obj_to_slot.at(st.targets[0]);
                const bool use_ms = (st.sx * st.sy > 1) && d_->slots[t0_slot].has_ms;
                const uint32_t sx = use_ms ? st.sx : 1, sy = use_ms ? st.sy : 1;
                const uint32_t rw = d_->slots[t0_slot].w / sx, rh = d_->slots[t0_slot].h / sy;
                const uint32_t msi = use_ms ? (sx * sy == 2 ? 1 : 2) : 0;
                const uint32_t pidx = get_pso(st.pipe, ms_key_of(msi, st.aa), inst);

                float vpx = st.vp[0], vpy = st.vp[1], vpw = st.vp[2], vph = st.vp[3];
                uint32_t scx = st.sc[0], scy = st.sc[1], scw = st.sc[2], sch = st.sc[3];
                const TexSlot& t0 = d_->slots[t0_slot];
                if (t0.rec_w > 0 && t0.rec_h > 0 && (t0.w != t0.rec_w || t0.h != t0.rec_h)) {
                    const double rx = (double)t0.w / (double)t0.rec_w;
                    const double ry = (double)t0.h / (double)t0.rec_h;
                    vpx = (float)(vpx * rx); vpy = (float)(vpy * ry);
                    vpw = (float)(vpw * rx); vph = (float)(vph * ry);
                    scx = (uint32_t)std::lround(scx * rx);
                    scy = (uint32_t)std::lround(scy * ry);
                    scw = (uint32_t)std::lround(scw * rx);
                    sch = (uint32_t)std::lround(sch * ry);
                }
                if (use_ms) {
                    if (vpw > 0.0f && vph > 0.0f) {
                        vpx /= (float)sx; vpy /= (float)sy; vpw /= (float)sx; vph /= (float)sy;
                    } else {
                        vpx = vpy = 0.0f; vpw = (float)rw; vph = (float)rh;
                    }
                    const uint32_t x0 = std::min(scx / sx, rw), y0 = std::min(scy / sy, rh);
                    const uint32_t x1 = std::min((scx + scw + sx - 1) / sx, rw);
                    const uint32_t y1 = std::min((scy + sch + sy - 1) / sy, rh);
                    scx = x0; scy = y0; scw = x1 > x0 ? x1 - x0 : 0; sch = y1 > y0 ? y1 - y0 : 0;
                }
                // Clamp scissor strictly inside render target bounds for Metal validation.
                scx = std::min(scx, rw);
                scy = std::min(scy, rh);
                scw = std::min(scw, rw - scx);
                sch = std::min(sch, rh - scy);

                // Prove DONT_CARE load action when draw overwrites every sample of its single target.
                bool dc = false;
                if (d_->dont_care && !inst && !(dr == d_->blend_draw && !d_->blend_k.empty()) &&
                    (!dyn || fixed) && st.ntargets == 1) {
                    const auto& pr = d_->pipe_recs.at(st.pipe);
                    const uint32_t* rs = pr.hdr.rs;
                    const bool full_mask = (rs[RS_COLOR_MASK] & 0xFFu) && (rs[RS_COLOR_MASK] & 0xFF00u) &&
                                           (rs[RS_COLOR_MASK] & 0xFF0000u) && (rs[RS_COLOR_MASK] & 0xFF000000u);
                    const bool no_discard = pr.ps_hlsl.find("discard") == std::string::npos;
                    bool samples_self = false;
                    for (uint32_t u = 0; u < 16; u++) {
                        if (!(st.tex.mask >> u & 1)) continue;
                        auto tit = d_->obj_to_slot.find(st.tex.unit[u].handle);
                        if (tit != d_->obj_to_slot.end() && tit->second == t0_slot) samples_self = true;
                    }
                    if (!rs[RS_BLEND] && full_mask && !rs[RS_ALPHA_TEST] && !rs[RS_DEPTH_TEST] && !rs[RS_STENCIL] &&
                        no_discard && !samples_self && scx == 0 && scy == 0 && scw >= rw && sch >= rh &&
                        vpx <= 0.0f && vpy <= 0.0f && vpx + vpw >= (float)rw && vpy + vph >= (float)rh) {
                        dc = check_overwrite_full(pr.hdr, pr.vs_hlsl, p + 16, nv, stride, ni, st.vs, st.vs_n,
                                                  vpx, vpy, vpw, vph, rw, rh);
                    }
                }

                // Upgrade pending snapshot of t0_slot to a ZERO-COPY ping-pong swap if this draw
                // overwrites t0_slot completely (e.g. draw 2 trail snapshot 0xa = 0x6)!
                if (dc) {
                    auto psit = pending_snaps.find(t0_slot);
                    if (psit != pending_snaps.end()) {
                        Op& snap_op = (*psit->second.op_vec)[psit->second.op_index];
                        snap_op.kind = OpKind::SwapSlots;
                        pending_snaps.erase(psit);
                    }
                } else {
                    pending_snaps.erase(t0_slot);
                }

                Op dop;
                dop.draw_id = dr;
                dop.ntargets = st.ntargets;
                for (uint32_t i = 0; i < st.ntargets; i++) dop.target_slots[i] = d_->obj_to_slot.at(st.targets[i]);
                dop.target_ms = use_ms;
                dop.sx = sx; dop.sy = sy;
                dop.rw = rw; dop.rh = rh;
                dop.load_dont_care = dc;
                dop.pso_idx = pidx;
                dop.pipe_id = st.pipe;
                dop.ps_tex_mask = d_->pso_tex_masks[pidx];
                for (uint32_t u = 0; u < 16; u++) {
                    if (!(dop.ps_tex_mask & (1u << u))) continue;
                    const bool bound_u = (st.tex.mask >> u & 1) != 0;
                    uint32_t slot_u = d_->dummy_slot;
                    bool srgb_u = false;
                    if (bound_u) {
                        auto tit = d_->obj_to_slot.find(st.tex.unit[u].handle);
                        if (tit != d_->obj_to_slot.end()) {
                            slot_u = tit->second;
                            auto sit = d_->obj_is_srgb.find(st.tex.unit[u].handle);
                            srgb_u = (sit != d_->obj_is_srgb.end() && sit->second);
                        }
                    }
                    dop.tex_slots[u] = slot_u;
                    dop.tex_srgb[u] = srgb_u;
                    rec_unit def{}; def.wrap_s = def.wrap_t = def.wrap_r = 3;
                    dop.samp_idx[u] = d_->get_sampler(bound_u ? st.tex.unit[u] : def);
                }
                dop.vs_buf = vs_sel; dop.vs_off = vs_off;
                dop.ps_buf = ps_sel; dop.ps_off = ps_off;
                dop.vb_buf = vb_sel; dop.vb_off = vb_off;
                dop.ib_buf = ib_sel; dop.ib_off = ib_off;
                dop.nv = nv; dop.ni = ni;
                dop.vp = { vpx, vpy, vpw, vph, 0.0, 1.0 };
                dop.sc = { scx, scy, scw, sch };
                memcpy(dop.blend, st.blend, sizeof dop.blend);

                if (inst) {
                    dop.kind = OpKind::DrawInstanced;
                    d_->inst_ops.push_back(dop);
                    inst_recorded_done = true;
                    inst_base_sx = st.sx; inst_base_sy = st.sy; inst_base_aa = st.aa;
                    Impl::InstRecorded recd;
                    d_->inst_recorded(recd, err);
                    d_->inst_vars.assign(1, { dr, pidx, vs_off, ps_off, recd.slot[5] >= 0 });
                    d_->inst_var = 0;
                    cur_ops = &d_->post_ops;
                } else if (dr == d_->blend_draw && !d_->blend_k.empty()) {
                    dop.kind = OpKind::DrawBlend;
                    for (size_t k = 0; k < d_->blend_k.size(); k++) {
                        if (d_->blend_sel >= d_->blend_k.size() && !memcmp(d_->blend_k[k].k, st.blend, 16))
                            d_->blend_sel = (uint32_t)k;
                    }
                    d_->blend_ops.push_back(dop);
                    cur_ops = &d_->blend_post_ops;
                } else {
                    dop.kind = OpKind::Draw;
                    cur_ops->push_back(dop);
                }

                for (uint32_t i = 0; i < st.ntargets; i++) d_->written_objs.push_back(st.targets[i]);
                last_target_slot = t0_slot;
                break;
            }
            default: break;
            }
        }

        if (last_target_slot == UINT32_MAX) {
            err = "no output target produced";
            return false;
        }
        d_->output_slot = last_target_slot;
        if (!d_->blend_k.empty() && d_->blend_sel >= d_->blend_k.size()) {
            err = "blend choice not found";
            return false;
        }

        // Set up carries at frame end: use ZERO-COPY ping-pong SwapSlots when safe!
        for (const Carry& c : carry) {
            auto a = d_->obj_to_slot.find(c.from);
            auto b = d_->obj_to_slot.find(c.to);
            if (a == d_->obj_to_slot.end() || b == d_->obj_to_slot.end()) {
                err = "carry: missing object";
                return false;
            }
            TexSlot& sa = d_->slots[a->second];
            TexSlot& sb = d_->slots[b->second];
            if (sa.w != sb.w || sa.h != sb.h || sa.fmt != sb.fmt) {
                err = "carry: mismatched objects";
                return false;
            }
            d_->written_objs.push_back(c.to);
            // Safe zero-copy swap when both are non-MSAA render targets and neither is final output.
            if (!sa.has_ms && !sb.has_ms && sa.needs_rt && sb.needs_rt &&
                a->second != d_->output_slot && b->second != d_->output_slot && !sa.needs_srgb && !sb.needs_srgb) {
                Op sop;
                sop.kind = OpKind::SwapSlots;
                sop.src_slot = a->second;
                sop.dst_slot = b->second;
                d_->end_ops.push_back(sop);
            } else {
                Op cop;
                cop.kind = OpKind::BlitCopy;
                cop.src_slot = a->second;
                cop.dst_slot = b->second;
                cop.copy_w = sa.w;
                cop.copy_h = sa.h;
                d_->end_ops.push_back(cop);
            }
        }

        // Set up exposure readback buffer (tiny shared buffer).
        if (!reads.empty()) {
            uint64_t rsz = 0;
            d_->read_at.clear();
            d_->read_ops.clear();
            for (const Read& r : reads) {
                auto it = d_->obj_to_slot.find(r.obj);
                if (it == d_->obj_to_slot.end()) { err = "read: missing target"; return false; }
                const TexSlot& ts = d_->slots[it->second];
                if (ts.has_ms || format_bytes(ts.fmt) != 4 || !r.w || !r.h || r.x + r.w > ts.w || r.y + r.h > ts.h) {
                    err = "read: invalid rect";
                    return false;
                }
                d_->read_at.push_back(rsz);
                d_->read_ops.push_back({ it->second, r.x, r.y, r.w, r.h, (uint32_t)rsz });
                rsz += ((uint64_t)r.w * r.h * 4 + 255) / 256 * 256;
            }
            d_->read_buf = [d_->mtl_dev() newBufferWithLength:(NSUInteger)std::max<uint64_t>(rsz, 256)
                                                     options:MTLResourceStorageModeShared];
            d_->read_map = (uint8_t*)d_->read_buf.contents;
            memset(d_->read_map, 0, (size_t)rsz);
        }

        // Collapse the sequential exposure luminance ladder (9-10 TBDR render passes + blit) into ONE
        // exact Metal compute pass when proven self-contained and only consumed by `reads[0]`.
        std::set<uint32_t> collapsed_ladder_slots;
        if (d_->read_ops.size() == 1) {
            const ReadOp ro = d_->read_ops[0];
            std::vector<std::vector<Op>*> all_vecs = {
                &d_->pre_ops, &d_->inst_ops, &d_->post_ops, &d_->blend_ops, &d_->blend_post_ops, &d_->tail_ops, &d_->end_ops
            };
            for (auto& sv : d_->seg_ops) all_vecs.push_back(&sv);

            std::vector<Op>* owner = nullptr;
            size_t end_i = 0;
            for (auto* v : all_vecs) {
                for (size_t i = v->size(); i-- > 0;) {
                    const Op& op = (*v)[i];
                    if (op.kind == OpKind::Draw && op.ntargets == 1 && op.target_slots[0] == ro.src_slot) {
                        owner = v;
                        end_i = i;
                        break;
                    }
                }
                if (owner) break;
            }

            if (owner) {
                const uint32_t lpipe = (*owner)[end_i].pipe_id;
                auto lpit = d_->pipe_recs.find(lpipe);
                bool pipe_ok = false;
                if (lpit != d_->pipe_recs.end()) {
                    const auto& pr = lpit->second;
                    bool uv_scaled = false;
                    pipe_ok =
                        !pr.hdr.rs[RS_BLEND] && !pr.hdr.rs[RS_ALPHA_TEST] && pr.hdr.stride == 32 &&
                        is_pure_passthrough_ps(pr.ps_hlsl, &uv_scaled) && uv_scaled &&
                        pr.vs_hlsl.find("vp_mul(((v[0]).xyxx),((vp_c[467]).xyxx))+((vp_c[467]).zwzz)") != std::string::npos &&
                        pr.vs_hlsl.find("vp_mul(((v[8]).xyxx),((vp_c[466]).xyxx))+((vp_c[466]).zwzz)") != std::string::npos;
                }

                auto check_ladder_draw = [&](const Op& op, ExpoStep& step_out, float& x0_out, float& y0_out) -> bool {
                    if (op.kind != OpKind::Draw || op.pipe_id != lpipe || op.target_ms || op.ntargets != 1 ||
                        op.nv != 4 || op.ni != 6 || op.ps_tex_mask != 1u || op.tex_srgb[0] ||
                        op.vs_buf != 0 || op.ps_buf != 0 || op.vb_buf != 0)
                        return false;
                    const float (*vc)[4] = (const float (*)[4])(static_map + op.vs_off);
                    const float (*fc)[4] = (const float (*)[4])(static_map + op.ps_off);
                    if (fc[0][0] != 0.0f || fc[0][2] != 1.0f || fc[1][1] != 1.0f || fc[1][3] != 0.0f)
                        return false;
                    // Verify standard unit quad (0,0),(1,0),(0,1),(1,1) in attr 0 (pos) & attr 8 (uv)
                    const float (*vt)[8] = (const float (*)[8])(static_map + op.vb_off);
                    static const float kQuad[4][2] = { {0,0}, {1,0}, {0,1}, {1,1} };
                    for (int k = 0; k < 4; k++) {
                        if (vt[k][0] != kQuad[k][0] || vt[k][1] != kQuad[k][1] ||
                            vt[k][4] != kQuad[k][0] || vt[k][5] != kQuad[k][1])
                            return false;
                    }
                    const TexSlot& dst_ts = d_->slots[op.target_slots[0]];
                    const TexSlot& src_ts = d_->slots[op.tex_slots[0]];
                    const float x0 = (vc[467][2] + 1.0f) * 0.5f * (float)dst_ts.w;
                    const float x1 = (vc[467][0] + vc[467][2] + 1.0f) * 0.5f * (float)dst_ts.w;
                    const float y0 = (1.0f - vc[467][3]) * 0.5f * (float)dst_ts.h;
                    const float y1 = (1.0f - (vc[467][1] + vc[467][3])) * 0.5f * (float)dst_ts.h;
                    const int dw = (int)std::lround(x1 - x0);
                    const int dh = (int)std::lround(y1 - y0);
                    if (dw <= 0 || dh <= 0) return false;
                    x0_out = x0; y0_out = y0;
                    step_out.dst_w = (uint32_t)dw;
                    step_out.dst_h = (uint32_t)dh;
                    step_out.src_tex_w = src_ts.w;
                    step_out.src_tex_h = src_ts.h;
                    step_out.u0 = vc[466][2];
                    step_out.v0 = vc[466][3];
                    step_out.du = vc[466][0];
                    step_out.dv = vc[466][1];
                    return true;
                };

                if (pipe_ok) {
                    // Walk backwards collecting consecutive ladder draws + any internal snapshot BlitCopy.
                    size_t start_i = end_i;
                    std::vector<size_t> draw_indices;
                    std::set<uint32_t> internal_slots;
                    std::unordered_map<uint32_t, uint32_t> snap_to_src;
                    while (true) {
                        const Op& op = (*owner)[start_i];
                        ExpoStep stmp; float x0 = 0, y0 = 0;
                        if (op.kind == OpKind::Draw && check_ladder_draw(op, stmp, x0, y0)) {
                            draw_indices.push_back(start_i);
                            internal_slots.insert(op.target_slots[0]);
                        } else if (op.kind == OpKind::BlitCopy && internal_slots.count(op.src_slot)) {
                            internal_slots.insert(op.dst_slot);
                            snap_to_src[op.dst_slot] = op.src_slot;
                        } else {
                            start_i++;
                            break;
                        }
                        if (start_i == 0) break;
                        start_i--;
                    }
                    std::reverse(draw_indices.begin(), draw_indices.end());

                    if (draw_indices.size() >= 4 && draw_indices.size() <= 16) {
                        const uint32_t in_slot = (*owner)[draw_indices[0]].tex_slots[0];
                        bool valid = !internal_slots.count(in_slot) && !d_->slots[in_slot].has_ms &&
                                     !internal_slots.count(d_->output_slot);
                        for (const Carry& c : carry) {
                            auto ca = d_->obj_to_slot.find(c.from), cb = d_->obj_to_slot.find(c.to);
                            if ((ca != d_->obj_to_slot.end() && internal_slots.count(ca->second)) ||
                                (cb != d_->obj_to_slot.end() && internal_slots.count(cb->second)))
                                valid = false;
                        }
                        // Verify NO op outside [start_i .. end_i] references any internal ladder slot.
                        for (auto* v : all_vecs) {
                            for (size_t i = 0; valid && i < v->size(); i++) {
                                if (v == owner && i >= start_i && i <= end_i) continue;
                                const Op& op = (*v)[i];
                                for (uint32_t t = 0; t < op.ntargets; t++)
                                    if (internal_slots.count(op.target_slots[t])) valid = false;
                                for (uint32_t m = op.ps_tex_mask; m; m &= m - 1)
                                    if (internal_slots.count(op.tex_slots[__builtin_ctz(m)])) valid = false;
                                if ((op.kind == OpKind::BlitCopy || op.kind == OpKind::SwapSlots) &&
                                    (internal_slots.count(op.src_slot) || internal_slots.count(op.dst_slot)))
                                    valid = false;
                            }
                        }

                        // Build the exact step sequence and verify chaining & buffer bounds.
                        ExpoParams ep{};
                        ep.num_steps = (uint32_t)draw_indices.size();
                        ep.read_w = ro.w;
                        ep.read_h = ro.h;
                        uint32_t prev_slot = in_slot;
                        uint32_t prev_w = d_->slots[in_slot].w, prev_h = d_->slots[in_slot].h;
                        for (size_t k = 0; valid && k < draw_indices.size(); k++) {
                            const Op& dop = (*owner)[draw_indices[k]];
                            float x0 = 0, y0 = 0;
                            if (!check_ladder_draw(dop, ep.steps[k], x0, y0)) { valid = false; break; }
                            uint32_t actual_src = dop.tex_slots[0];
                            if (snap_to_src.count(actual_src)) actual_src = snap_to_src[actual_src];
                            if (actual_src != prev_slot) { valid = false; break; }
                            ep.steps[k].src_w = prev_w;
                            ep.steps[k].src_h = prev_h;
                            if (k + 1 < draw_indices.size()) {
                                if (std::fabs(x0) > 0.05f || std::fabs(y0) > 0.05f) { valid = false; break; }
                            } else {
                                if (std::fabs(x0 - (float)ro.x) > 0.05f || std::fabs(y0 - (float)ro.y) > 0.05f ||
                                    ep.steps[k].dst_w != ro.w || ep.steps[k].dst_h != ro.h) {
                                    valid = false;
                                    break;
                                }
                            }
                            const uint32_t npix = ep.steps[k].dst_w * ep.steps[k].dst_h;
                            if (k == 0 && npix > 65536) valid = false;
                            if (k == 1 && npix > 16384) valid = false;
                            if (k == 2 && npix > 2048)  valid = false;
                            if (k >= 3 && ((k & 1u) == 1u ? npix > 1024 : npix > 2048)) valid = false;
                            prev_slot = dop.target_slots[0];
                            prev_w = ep.steps[k].dst_w;
                            prev_h = ep.steps[k].dst_h;
                        }

                        if (valid) {
                            NSError* ce = nil;
                            id<MTLFunction> f0 = [d_->lib newFunctionWithName:@"expo_step0"];
                            id<MTLFunction> f1 = [d_->lib newFunctionWithName:@"expo_step1"];
                            id<MTLFunction> ft = [d_->lib newFunctionWithName:@"expo_tail"];
                            id<MTLComputePipelineState> p0 = f0 ? [d_->mtl_dev() newComputePipelineStateWithFunction:f0 error:&ce] : nil;
                            id<MTLComputePipelineState> p1 = f1 ? [d_->mtl_dev() newComputePipelineStateWithFunction:f1 error:&ce] : nil;
                            id<MTLComputePipelineState> pt = ft ? [d_->mtl_dev() newComputePipelineStateWithFunction:ft error:&ce] : nil;
                            if (p0 && p1 && pt) {
                                d_->expo_pso0 = p0;
                                d_->expo_pso1 = p1;
                                d_->expo_pso_tail = pt;
                                d_->expo_params = ep;
                                d_->expo_buf_a = [d_->mtl_dev() newBufferWithLength:(NSUInteger)ep.steps[0].dst_w * ep.steps[0].dst_h * 4
                                                                            options:MTLResourceStorageModePrivate];
                                d_->expo_buf_b = [d_->mtl_dev() newBufferWithLength:(NSUInteger)ep.steps[1].dst_w * ep.steps[1].dst_h * 4
                                                                            options:MTLResourceStorageModePrivate];
                                d_->has_compute_expo = true;
                                Op cop;
                                cop.kind = OpKind::ComputeExposure;
                                cop.src_slot = in_slot;
                                cop.dst_mip = ro.dst_off;
                                owner->erase(owner->begin() + (ptrdiff_t)start_i, owner->begin() + (ptrdiff_t)end_i + 1);
                                owner->insert(owner->begin() + (ptrdiff_t)start_i, cop);
                                collapsed_ladder_slots = std::move(internal_slots);
                            }
                        }
                    }
                }
            }
        }

        // Upload instanced particle clouds into one Metal buffer (zero-staging on Apple Silicon!).
        if (d_->inst_draw) {
            uint64_t total = Impl::kInstHead;
            d_->inst_at.clear();
            d_->inst_count.clear();
            for (const InstanceSource& s : d_->inst_src) {
                d_->inst_at.push_back(total);
                d_->inst_count.push_back(s.count);
                total += (uint64_t)s.count * 48;
            }
            if (d_->g.has_unified_memory) {
                d_->inst_buf = [d_->mtl_dev() newBufferWithLength:(NSUInteger)total options:MTLResourceStorageModeShared];
                uint8_t* dst = (uint8_t*)d_->inst_buf.contents;
                memcpy(dst, d_->inst_head, Impl::kInstHead);
                for (size_t i = 0; i < d_->inst_src.size(); i++)
                    memcpy(dst + d_->inst_at[i], d_->inst_src[i].points, (size_t)d_->inst_src[i].count * 48);
            } else {
                d_->inst_buf = [d_->mtl_dev() newBufferWithLength:(NSUInteger)total options:MTLResourceStorageModePrivate];
                id<MTLBuffer> stg = [d_->mtl_dev() newBufferWithLength:(NSUInteger)total options:MTLResourceStorageModeShared];
                uint8_t* dst = (uint8_t*)stg.contents;
                memcpy(dst, d_->inst_head, Impl::kInstHead);
                for (size_t i = 0; i < d_->inst_src.size(); i++)
                    memcpy(dst + d_->inst_at[i], d_->inst_src[i].points, (size_t)d_->inst_src[i].count * 48);
                temp_stage_bufs.push_back(stg);
                [init_blit copyFromBuffer:stg sourceOffset:0 toBuffer:d_->inst_buf destinationOffset:0 size:(NSUInteger)total];
            }
            d_->inst_n = std::min(d_->inst_count[d_->inst_a], d_->inst_count[d_->inst_b]);
        }

        if (!d_->g.has_unified_memory && static_stage && static_used > 0) {
            temp_stage_bufs.push_back(static_stage);
            [init_blit copyFromBuffer:static_stage sourceOffset:0 toBuffer:d_->static_buf destinationOffset:0 size:(NSUInteger)static_used];
        }

        // End init blit encoder, zero-clear unseeded targets, and read initial exposure values.
        [init_blit endEncoding];
        for (uint32_t sidx : init_zero_slots) {
            TexSlot& s = d_->slots[sidx];
            if (!s.tex || !s.needs_rt) continue;
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = s.tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            id<MTLRenderCommandEncoder> enc = [init_cb renderCommandEncoderWithDescriptor:rp];
            [enc endEncoding];
            if (s.ms_tex) {
                MTLRenderPassDescriptor* mrp = [MTLRenderPassDescriptor renderPassDescriptor];
                mrp.colorAttachments[0].texture = s.ms_tex;
                mrp.colorAttachments[0].loadAction = MTLLoadActionClear;
                mrp.colorAttachments[0].storeAction = MTLStoreActionStore;
                mrp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
                id<MTLRenderCommandEncoder> menc = [init_cb renderCommandEncoderWithDescriptor:mrp];
                [menc endEncoding];
            }
        }
        // Initial reverse carry + initial exposure readback (matching src/player.cpp:2041-2046)
        if (!carry.empty() || !d_->read_ops.empty()) {
            id<MTLBlitCommandEncoder> bl = [init_cb blitCommandEncoder];
            for (const Carry& k : carry) {
                const uint32_t from = d_->obj_to_slot[k.to], to = d_->obj_to_slot[k.from];
                if (d_->slots[from].tex && d_->slots[to].tex) {
                    [bl copyFromTexture:d_->slots[from].tex sourceSlice:0 sourceLevel:0
                           sourceOrigin:MTLOriginMake(0, 0, 0)
                             sourceSize:MTLSizeMake(d_->slots[from].w, d_->slots[from].h, 1)
                              toTexture:d_->slots[to].tex destinationSlice:0 destinationLevel:0
                      destinationOrigin:MTLOriginMake(0, 0, 0)];
                }
            }
            for (const ReadOp& ro : d_->read_ops) {
                if (d_->slots[ro.src_slot].tex) {
                    [bl copyFromTexture:d_->slots[ro.src_slot].tex sourceSlice:0 sourceLevel:0
                           sourceOrigin:MTLOriginMake(ro.x, ro.y, 0) sourceSize:MTLSizeMake(ro.w, ro.h, 1)
                               toBuffer:d_->read_buf destinationOffset:ro.dst_off
                 destinationBytesPerRow:ro.w * 4 destinationBytesPerImage:ro.w * ro.h * 4];
                }
            }
            [bl endEncoding];
        }
        [init_cb commit];
        [init_cb waitUntilCompleted];
        temp_stage_bufs.clear();

        // Now that initial exposure readback has finished, purge collapsed ladder textures &
        // drop the per-frame blit readback (ComputeExposure writes directly to read_buf).
        if (d_->has_compute_expo) {
            for (uint32_t sidx : collapsed_ladder_slots) {
                purge_tex_slot(d_->slots[sidx]);
                d_->slots[sidx].lazy = true;
            }
            d_->read_ops.clear();
        }

        // Free all recording, shader library wrapper & temporary parsing data immediately!
        d_->lib = nil;
        d_->inst_src.clear();
        std::vector<uint8_t>().swap(d_->rec);
        d_->info_cache.clear(); d_->info_made = false;
        d_->bound_cache.clear(); d_->bound_made = false;
        d_->pipe_recs.clear();
        d_->slot_last_used.assign(d_->slots.size(), 0);
        d_->g.save_binary_cache();

        if (fury_mem_log()) fury_mem_stage("player: prepared (metal)");
        if (fury_time_on()) fury_time_stage("player: prepared (metal)");
        return true;
    }
}

// ---- Native Metal single-command-buffer frame execution ---------------------

void Player::encode_frame(void* mtl_command_buffer, uint32_t segments)
{
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)mtl_command_buffer;
    if (!cb) return;
    d_->frame_num++;

    // Active render encoder coalescing state
    id<MTLRenderCommandEncoder> enc = nil;
    id<MTLTexture> cur_rt[4] = { nil, nil, nil, nil };
    uint32_t cur_nrt = 0;
    id<MTLRenderPipelineState> cur_pso = nil;
    id<MTLTexture> cur_ftex[16] = {};
    id<MTLSamplerState> cur_fsamp[16] = {};
    MTLViewport cur_vp = { -1, -1, -1, -1, -1, -1 };
    MTLScissorRect cur_sc = { 999999, 999999, 0, 0 };

    auto end_render = [&]() {
        if (enc) {
            [enc endEncoding];
            enc = nil;
            cur_nrt = 0;
            cur_pso = nil;
            memset(cur_ftex, 0, sizeof cur_ftex);
            memset(cur_fsamp, 0, sizeof cur_fsamp);
            cur_vp = { -1, -1, -1, -1, -1, -1 };
            cur_sc = { 999999, 999999, 0, 0 };
        }
    };

    auto clear_slot_now = [&](uint32_t sidx, const float rgba[4]) {
        TexSlot& s = d_->slots[sidx];
        if (!s.tex || !s.needs_rt) return;
        end_render();
        const uint32_t nmips = (s.alias_parent >= 0) ? 1u : s.mips;
        for (uint32_t m = 0; m < nmips; m++) {
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = s.tex;
            rp.colorAttachments[0].level = m;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);
            id<MTLRenderCommandEncoder> ce = [cb renderCommandEncoderWithDescriptor:rp];
            [ce endEncoding];
        }
        if (s.has_ms && s.ms_tex) {
            MTLRenderPassDescriptor* mrp = [MTLRenderPassDescriptor renderPassDescriptor];
            mrp.colorAttachments[0].texture = s.ms_tex;
            mrp.colorAttachments[0].loadAction = MTLLoadActionClear;
            mrp.colorAttachments[0].storeAction = MTLStoreActionStore;
            mrp.colorAttachments[0].clearColor = MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);
            id<MTLRenderCommandEncoder> mce = [cb renderCommandEncoderWithDescriptor:mrp];
            [mce endEncoding];
            s.ms_state = 2;
        }
    };

    // On Apple Silicon, freshly allocated MTLStorageModePrivate render targets
    // read back as (255, 0, 255, 255) magenta until their first clear or full
    // overwrite. Zero-clear newly allocated targets (e.g. after suspend_targets
    // or lazy reclamation) before any pass can sample, blit, swap, or blend them.
    auto alloc_slot = [&](uint32_t sidx, bool will_overwrite_full) {
        if (sidx >= d_->slots.size()) return;
        TexSlot& s = d_->slots[sidx];
        if (s.tex) return;
        if (s.alias_parent >= 0) {
            const uint32_t p = (uint32_t)s.alias_parent;
            const bool p_was_null = (d_->slots[p].tex == nil);
            d_->ensure_slot_allocated(sidx);
            if (p_was_null && d_->slots[p].tex && d_->slots[p].needs_rt) {
                const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                clear_slot_now(p, zero);
            }
            return;
        }
        d_->ensure_slot_allocated(sidx);
        if (!will_overwrite_full && s.tex && s.needs_rt) {
            const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            clear_slot_now(sidx, zero);
        }
    };

    auto flush_pending_clear = [&](uint32_t sidx) {
        if (sidx >= d_->slots.size()) return;
        TexSlot& s = d_->slots[sidx];
        if (s.pending_clear && s.tex) {
            clear_slot_now(sidx, s.clear_rgba);
            s.pending_clear = false;
        }
    };

    auto run_ops = [&](const std::vector<Op>& ops) {
        for (const Op& op : ops) {
            switch (op.kind) {
            case OpKind::ClearColor: {
                const uint32_t sidx = op.target_slots[0];
                alloc_slot(sidx, true);
                TexSlot& ts = d_->slots[sidx];
                // Fold the clear directly into the next draw's MTLLoadActionClear!
                ts.pending_clear = true;
                memcpy(ts.clear_rgba, op.clear_rgba, 16);
                if (ts.has_ms) ts.ms_state = 2;   // both cleared conceptually (next draw clears twin)
                if (enc) {
                    for (uint32_t i = 0; i < cur_nrt; i++)
                        if (cur_rt[i] == ts.tex || cur_rt[i] == ts.ms_tex) { end_render(); break; }
                }
                break;
            }
            case OpKind::SwapSlots: {
                end_render();
                alloc_slot(op.src_slot, false);
                alloc_slot(op.dst_slot, false);
                TexSlot& a = d_->slots[op.src_slot];
                TexSlot& b = d_->slots[op.dst_slot];
                std::swap(a.tex, b.tex);
                std::swap(a.srgb_tex, b.srgb_tex);
                std::swap(a.pending_clear, b.pending_clear);
                for (int k = 0; k < 4; k++) std::swap(a.clear_rgba[k], b.clear_rgba[k]);
                break;
            }
            case OpKind::BlitCopy: {
                end_render();
                alloc_slot(op.src_slot, false);
                flush_pending_clear(op.src_slot);
                alloc_slot(op.dst_slot, false);
                d_->ensure_grid(cb, op.src_slot);
                TexSlot& src = d_->slots[op.src_slot];
                TexSlot& dst = d_->slots[op.dst_slot];
                if (src.tex && dst.tex) {
                    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                    [bl copyFromTexture:src.tex sourceSlice:0 sourceLevel:0
                           sourceOrigin:MTLOriginMake(0, 0, 0)
                             sourceSize:MTLSizeMake(op.copy_w, op.copy_h, 1)
                              toTexture:dst.tex destinationSlice:0 destinationLevel:op.dst_mip
                      destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [bl endEncoding];
                    if (dst.mips == 1 && op.copy_w == dst.w && op.copy_h == dst.h) dst.pending_clear = false;
                }
                break;
            }
            case OpKind::ComputeExposure: {
                end_render();
                alloc_slot(op.src_slot, false);
                flush_pending_clear(op.src_slot);
                id<MTLTexture> src_tex = d_->slots[op.src_slot].tex;
                if (src_tex && d_->has_compute_expo && d_->read_buf) {
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    const ExpoParams& ep = d_->expo_params;
                    // Step 0: hardware bilinear downsample in_tex -> expo_buf_a
                    [ce setComputePipelineState:d_->expo_pso0];
                    [ce setTexture:src_tex atIndex:0];
                    [ce setBuffer:d_->expo_buf_a offset:0 atIndex:0];
                    [ce setBytes:&ep length:sizeof ep atIndex:1];
                    [ce dispatchThreadgroups:MTLSizeMake((ep.steps[0].dst_w + 15u) / 16u, (ep.steps[0].dst_h + 15u) / 16u, 1)
                       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];

                    // Step 1: exact bilinear downsample expo_buf_a -> expo_buf_b
                    [ce setComputePipelineState:d_->expo_pso1];
                    [ce setBuffer:d_->expo_buf_a offset:0 atIndex:0];
                    [ce setBuffer:d_->expo_buf_b offset:0 atIndex:1];
                    [ce setBytes:&ep length:sizeof ep atIndex:2];
                    [ce dispatchThreadgroups:MTLSizeMake((ep.steps[1].dst_w + 15u) / 16u, (ep.steps[1].dst_h + 15u) / 16u, 1)
                       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];

                    // Steps 2..N-1: single threadgroup in on-chip shared memory -> read_buf!
                    [ce setComputePipelineState:d_->expo_pso_tail];
                    [ce setBuffer:d_->expo_buf_b offset:0 atIndex:0];
                    [ce setBuffer:d_->read_buf offset:op.dst_mip atIndex:1];
                    [ce setBytes:&ep length:sizeof ep atIndex:2];
                    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                       threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                    [ce endEncoding];
                }
                break;
            }
            case OpKind::Draw:
            case OpKind::DrawInstanced:
            case OpKind::DrawBlend: {
                if (op.sc.width == 0 || op.sc.height == 0) break;

                // Ensure sampled textures are allocated, cleared if freshly created,
                // and their MSAA grids are current BEFORE opening pass.
                id<MTLTexture> bind_tex[16]{};
                bool need_close_for_dep = false;
                for (uint32_t m = op.ps_tex_mask; m; m &= m - 1) {
                    const uint32_t u = (uint32_t)__builtin_ctz(m);
                    const uint32_t sidx = op.tex_slots[u];
                    alloc_slot(sidx, false);
                    flush_pending_clear(sidx);
                    TexSlot& ts = d_->slots[sidx];
                    if (ts.has_ms && ts.ms_state == 1) {
                        end_render();
                        d_->ensure_grid(cb, sidx);
                    }
                    bind_tex[u] = d_->slot_tex_for_sample(sidx, op.tex_srgb[u]);
                    if (enc) {
                        for (uint32_t i = 0; i < cur_nrt; i++)
                            if (cur_rt[i] == bind_tex[u] || cur_rt[i] == ts.tex || cur_rt[i].parentTexture == ts.tex)
                                need_close_for_dep = true;
                    }
                }

                // Ensure target attachments are allocated & MSAA twins/grids synced.
                id<MTLTexture> want_rt[4]{};
                bool any_pending_clear = false;
                for (uint32_t i = 0; i < op.ntargets; i++) {
                    const uint32_t sidx = op.target_slots[i];
                    const bool full_ow = op.load_dont_care && d_->slots[sidx].alias_parent < 0 && d_->slots[sidx].mips == 1;
                    alloc_slot(sidx, full_ow);
                    TexSlot& ts = d_->slots[sidx];
                    if (sidx < d_->slot_last_used.size()) d_->slot_last_used[sidx] = d_->frame_num;
                    if (ts.alias_parent >= 0 && (size_t)ts.alias_parent < d_->slot_last_used.size())
                        d_->slot_last_used[(size_t)ts.alias_parent] = d_->frame_num;
                    if (ts.has_ms && !op.load_dont_care && !ts.pending_clear) {
                        if (op.target_ms && ts.ms_state == 0) { end_render(); d_->ensure_twin(cb, sidx); }
                        else if (!op.target_ms && ts.ms_state == 1) { end_render(); d_->ensure_grid(cb, sidx); }
                    }
                    want_rt[i] = op.target_ms ? ts.ms_tex : ts.tex;
                    if (ts.pending_clear) any_pending_clear = true;
                }

                // Coalesce into open render encoder if targets match and no hazard / pending clear!
                bool same_pass = (enc != nil) && !need_close_for_dep && !any_pending_clear && (cur_nrt == op.ntargets);
                for (uint32_t i = 0; same_pass && i < cur_nrt; i++)
                    if (cur_rt[i] != want_rt[i]) same_pass = false;

                if (!same_pass) {
                    end_render();
                    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    for (uint32_t i = 0; i < op.ntargets; i++) {
                        TexSlot& ts = d_->slots[op.target_slots[i]];
                        rp.colorAttachments[i].texture = want_rt[i];
                        rp.colorAttachments[i].storeAction = MTLStoreActionStore;
                        if (ts.pending_clear) {
                            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
                            rp.colorAttachments[i].clearColor = MTLClearColorMake(
                                ts.clear_rgba[0], ts.clear_rgba[1], ts.clear_rgba[2], ts.clear_rgba[3]);
                            ts.pending_clear = false;
                        } else if (op.load_dont_care) {
                            rp.colorAttachments[i].loadAction = MTLLoadActionDontCare;
                        } else {
                            rp.colorAttachments[i].loadAction = MTLLoadActionLoad;
                        }
                        cur_rt[i] = want_rt[i];
                    }
                    cur_nrt = op.ntargets;
                    enc = [cb renderCommandEncoderWithDescriptor:rp];
                }

                // Resolve active PSO and constant offsets (for instanced variants / blend choices).
                uint32_t pso_idx = op.pso_idx;
                uint32_t vs_off = op.vs_off;
                uint32_t ps_off = op.ps_off;
                bool inst_has_b = false;
                if (op.kind == OpKind::DrawInstanced && d_->inst_var < d_->inst_vars.size()) {
                    const InstVariantInfo& iv = d_->inst_vars[d_->inst_var];
                    pso_idx = iv.pso_idx;
                    vs_off = iv.vs_off;
                    ps_off = iv.ps_off;
                    inst_has_b = iv.has_b;
                }

                id<MTLRenderPipelineState> pso = d_->psos[pso_idx];
                if (pso != cur_pso) {
                    [enc setRenderPipelineState:pso];
                    cur_pso = pso;
                }
                if (memcmp(&cur_vp, &op.vp, sizeof cur_vp) != 0) {
                    [enc setViewport:op.vp];
                    cur_vp = op.vp;
                }
                if (memcmp(&cur_sc, &op.sc, sizeof cur_sc) != 0) {
                    [enc setScissorRect:op.sc];
                    cur_sc = op.sc;
                }

                if (op.kind == OpKind::DrawBlend) {
                    const float* bk = d_->blend_k[d_->blend_sel].k;
                    [enc setBlendColorRed:bk[0] green:bk[1] blue:bk[2] alpha:bk[3]];
                }

                // Bind constants
                [enc setVertexBuffer:(op.vs_buf ? d_->dyn_buf : d_->static_buf) offset:vs_off atIndex:3];
                [enc setFragmentBuffer:(op.ps_buf ? d_->dyn_buf : d_->static_buf) offset:ps_off atIndex:0];

                // Bind only the 1..3 textures & samplers this PS actually samples!
                for (uint32_t m = op.ps_tex_mask; m; m &= m - 1) {
                    const uint32_t u = (uint32_t)__builtin_ctz(m);
                    if (cur_ftex[u] != bind_tex[u]) {
                        [enc setFragmentTexture:bind_tex[u] atIndex:u];
                        cur_ftex[u] = bind_tex[u];
                    }
                    id<MTLSamplerState> smp = d_->samplers[op.samp_idx[u]];
                    if (cur_fsamp[u] != smp) {
                        [enc setFragmentSamplerState:smp atIndex:u];
                        cur_fsamp[u] = smp;
                    }
                }

                if (op.kind == OpKind::DrawInstanced) {
                    [enc setVertexBuffer:d_->inst_buf offset:0 atIndex:0];
                    [enc setVertexBuffer:d_->inst_buf offset:(NSUInteger)d_->inst_at[d_->inst_a] atIndex:1];
                    if (inst_has_b)
                        [enc setVertexBuffer:d_->inst_buf offset:(NSUInteger)d_->inst_at[d_->inst_b] atIndex:2];
                    if (d_->inst_n > 0) {
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                        indexCount:6
                                         indexType:MTLIndexTypeUInt32
                                       indexBuffer:d_->inst_buf
                                 indexBufferOffset:64
                                     instanceCount:d_->inst_n];
                    }
                } else {
                    [enc setVertexBuffer:(op.vb_buf ? d_->dyn_buf : d_->static_buf) offset:op.vb_off atIndex:0];
                    if (op.ni > 0) {
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                        indexCount:op.ni
                                         indexType:MTLIndexTypeUInt32
                                       indexBuffer:(op.ib_buf ? d_->dyn_buf : d_->static_buf)
                                 indexBufferOffset:op.ib_off];
                    } else {
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:op.nv];
                    }
                }

                // Update MSAA state for targets written.
                for (uint32_t i = 0; i < op.ntargets; i++) {
                    TexSlot& ts = d_->slots[op.target_slots[i]];
                    if (ts.has_ms) ts.ms_state = op.target_ms ? 1 : 0;
                }
                break;
            }
            }
        }
    };

    run_ops(d_->pre_ops);
    run_ops(d_->inst_ops);
    run_ops(d_->post_ops);
    run_ops(d_->blend_ops);
    run_ops(d_->blend_post_ops);
    for (size_t i = 0; i < d_->seg_ops.size(); i++) {
        if (segments >> i & 1u) run_ops(d_->seg_ops[i]);
    }
    run_ops(d_->tail_ops);
    run_ops(d_->end_ops);
    end_render();

    // Ensure final output grid is current if antialiased.
    if (d_->output_slot < d_->slots.size()) d_->ensure_grid(cb, d_->output_slot);

    // Exposure readback (tiny ~16x12 blit into shared memory, finished when cb completes).
    if (!d_->read_ops.empty() && d_->read_buf) {
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (const ReadOp& ro : d_->read_ops) {
            id<MTLTexture> tex = d_->slots[ro.src_slot].tex;
            if (!tex) continue;
            [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(ro.x, ro.y, 0) sourceSize:MTLSizeMake(ro.w, ro.h, 1)
                       toBuffer:d_->read_buf destinationOffset:ro.dst_off
         destinationBytesPerRow:ro.w * 4 destinationBytesPerImage:ro.w * ro.h * 4];
        }
        [bl endEncoding];
    }

    // Reclaim lazy glitch/start-effect targets that haven't been touched for >120 frames (2 s).
    // Purge aliased mip views together with their parent so no child can ever hold a view of
    // an emptied parent texture.
    if ((d_->frame_num & 63u) == 0) {
        for (size_t i = 0; i < d_->slots.size(); i++) {
            TexSlot& s = d_->slots[i];
            if (!s.lazy || !s.tex || s.alias_parent >= 0) continue;
            if (d_->frame_num - d_->slot_last_used[i] <= 120) continue;
            bool child_active = false;
            for (size_t j = 0; j < d_->slots.size(); j++) {
                if (d_->slots[j].alias_parent == (int)i &&
                    d_->frame_num - d_->slot_last_used[j] <= 120) {
                    child_active = true;
                    break;
                }
            }
            if (child_active) continue;
            for (size_t j = 0; j < d_->slots.size(); j++) {
                if (d_->slots[j].alias_parent == (int)i) {
                    purge_tex_slot(d_->slots[j]);
                    d_->slots[j].pending_clear = false;
                }
            }
            purge_tex_slot(s);
            s.pending_clear = false;
        }
    }
}

void Player::purge_lazy_targets()
{
    for (TexSlot& s : d_->slots) {
        if (s.lazy || (s.alias_parent >= 0 && d_->slots[(size_t)s.alias_parent].lazy)) {
            purge_tex_slot(s);
            s.pending_clear = false;
        }
    }
}

void Player::suspend_targets()
{
    for (TexSlot& s : d_->slots) {
        // Keep static sampled textures (32x32 particle sprite & 1x1 dummy) intact;
        // release all render targets, snapshots, and mip views (~35-180 MB GPU VRAM)
        // and immediately return physical pages to macOS IOGPU via MTLPurgeableStateEmpty.
        // Freshly reallocated textures are zero-cleared on first use in encode_frame().
        if (s.needs_rt || s.kind == 2 || s.alias_parent >= 0) {
            purge_tex_slot(s);
            s.pending_clear = false;
            s.clear_rgba[0] = s.clear_rgba[1] = s.clear_rgba[2] = s.clear_rgba[3] = 0.0f;
            if (s.has_ms) s.ms_state = 2;
        }
    }
}

bool Player::adopt_targets(const Player& old, std::string& err)
{
    @autoreleasepool {
        if (d_->output_slot == UINT32_MAX || old.d_->output_slot == UINT32_MAX) {
            err = "adopt_targets: both players must be prepared";
            return false;
        }
        std::vector<uint32_t> ids = d_->written_objs;
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());

        id<MTLCommandBuffer> cb = [d_->mtl_queue() commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (uint32_t id : ids) {
            auto a = d_->obj_to_slot.find(id);
            auto b = old.d_->obj_to_slot.find(id);
            if (a == d_->obj_to_slot.end() || b == old.d_->obj_to_slot.end()) continue;
            TexSlot& to = d_->slots[a->second];
            const TexSlot& from = old.d_->slots[b->second];
            if (to.kind != 2 || from.kind != 2 || !from.tex || to.alias_parent >= 0) continue;
            if (from.w != to.w || from.h != to.h || from.fmt != to.fmt) continue;
            d_->ensure_slot_allocated(a->second);
            if (to.tex) {
                [bl copyFromTexture:from.tex sourceSlice:0 sourceLevel:0
                       sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(from.w, from.h, 1)
                          toTexture:to.tex destinationSlice:0 destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
            }
            if (to.has_ms && from.has_ms && to.ms_tex && from.ms_tex && to.sx == from.sx && to.sy == from.sy) {
                [bl copyFromTexture:from.ms_tex sourceSlice:0 sourceLevel:0
                       sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(from.ms_tex.width, from.ms_tex.height, 1)
                          toTexture:to.ms_tex destinationSlice:0 destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
                to.ms_state = from.ms_state;
            }
        }
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (d_->read_map && old.d_->read_map && d_->read_buf.length == old.d_->read_buf.length) {
            memcpy(d_->read_map, old.d_->read_map, d_->read_buf.length);
        }
        return true;
    }
}

bool Player::readback_rgba(std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) const
{
    @autoreleasepool {
        if (d_->output_slot >= d_->slots.size()) return false;
        TexSlot& s = d_->slots[d_->output_slot];
        if (!s.tex) return false;
        w = s.w;
        h = s.h;
        const size_t row_bytes = (size_t)w * 4;
        const size_t total = row_bytes * h;
        id<MTLBuffer> rb = [d_->mtl_dev() newBufferWithLength:total options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [d_->mtl_queue() commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:s.tex sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                   toBuffer:rb destinationOffset:0
     destinationBytesPerRow:row_bytes destinationBytesPerImage:total];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        out.resize(total);
        memcpy(out.data(), rb.contents, total);
        return true;
    }
}

void Player::mem_report(const char* what) const
{
    FILE* f = fury_mem_log();
    if (!f) return;
    size_t tex_bytes = 0, allocated = 0, lazy_unalloc = 0, aliased = 0;
    for (const TexSlot& s : d_->slots) {
        if (s.alias_parent >= 0) { aliased++; continue; }
        if (!s.tex) { lazy_unalloc++; continue; }
        allocated++;
        tex_bytes += (size_t)s.w * s.h * format_bytes(s.fmt);
        if (s.ms_tex) tex_bytes += (size_t)s.w * s.h * format_bytes(s.fmt);
    }
    fprintf(f, "== %s (Metal): %zu textures active (%.1f MB), %zu mip-aliased, %zu lazy-unalloc; static %.2f MB, dyn %.2f MB, inst %.2f MB, PSOs %zu\n",
            what, allocated, tex_bytes / 1048576.0, aliased, lazy_unalloc,
            (d_->static_buf ? d_->static_buf.length : 0) / 1048576.0,
            (d_->dyn_buf ? d_->dyn_buf.length : 0) / 1048576.0,
            (d_->inst_buf ? d_->inst_buf.length : 0) / 1048576.0,
            d_->psos.size());
    fflush(f);
}
