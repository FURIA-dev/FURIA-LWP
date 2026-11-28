/*
 * rec_spirv - translate every pipeline of a frame.rec to SPIR-V, offline, so
 * the wallpaper never carries glslang. Uses the port's own translator
 * (engine/ps3recomp/libs/video/rsx_shader_spirv.cpp), whose binding contract
 * the player follows (rsx_shader_spirv.h).
 *
 *   rec_spirv <frame.rec> <out frame.spv>
 *
 * frame.spv, little-endian: 'FSPV', u32 n, then n x { u32 pipeline id,
 * u32 vs_words, u32 ps_words, u32 words... }. Then, under the ids of
 * fury_rec.h's REC_MS_PROGRAM, the antialiased-target conversions of the
 * port's backend (rsx_vulkan_backend.c, s_ms_hlsl), for 2x1 and 2x2.
 */
#include "rsx_shader_spirv.h"
#include "fury_rec.h"

#include <cstdio>
#include <cstring>
#include <vector>

/* rsx_vulkan_backend.c vk_ms_pipe's vertex program and s_ms_hlsl, verbatim. */
static const char* const kMsVs =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    return float4(float((id << 1) & 2u) * 2.0 - 1.0, float(id & 2u) * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char* const kMsFs[REC_MS_OPS] = {
    /* CRES: twin -> grid */
    "Texture2DMS<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    int2 g = int2(pos.xy);\n"
    "    return src.Load(int2(g.x / SX, g.y / SY), (g.x % SX) + (g.y % SY) * SX);\n"
    "}\n",
    /* CUNRES: grid -> twin, one invocation per sample */
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return src.Load(int3(p.x * SX + int(s % SX), p.y * SY + int(s / SX), 0));\n"
    "}\n",
    /* DRES */
    "Texture2DMS<float> src : register(t0);\n"
    "float main(float4 pos : SV_Position) : SV_Depth {\n"
    "    int2 g = int2(pos.xy);\n"
    "    return src.Load(int2(g.x / SX, g.y / SY), (g.x % SX) + (g.y % SY) * SX);\n"
    "}\n",
    /* DUNRES */
    "Texture2D<float> src : register(t0);\n"
    "float main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Depth {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return src.Load(int3(p.x * SX + int(s % SX), p.y * SY + int(s / SX), 0));\n"
    "}\n",
};

int main(int argc, char** argv)
{
    if (argc != 3) { fprintf(stderr, "usage: rec_spirv <frame.rec> <out frame.spv>\n"); return 2; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    std::vector<unsigned char> b;
    { unsigned char buf[1 << 16]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) b.insert(b.end(), buf, buf + n); }
    fclose(f);
    if (b.size() < 8 || memcmp(b.data(), "FREC", 4)) { fprintf(stderr, "not a frame.rec\n"); return 1; }

    std::vector<uint32_t> out;
    uint32_t n = 0, failed = 0;
    std::vector<u32> vs(1 << 20), ps(1 << 20);
    char log[4096];
    for (size_t o = 8; o + 8 <= b.size();) {
        uint32_t op, bytes;
        memcpy(&op, &b[o], 4); memcpy(&bytes, &b[o + 4], 4);
        const unsigned char* p = &b[o + 8];
        if (op == REC_PIPELINE) {
            rec_pipeline r;
            memcpy(&r, p, sizeof r);
            const char* vsrc = (const char*)p + sizeof r;
            const char* psrc = vsrc + r.vs_bytes;
            u32 nv = 0, np = 0;
            if (rsx_hlsl_to_spirv(vsrc, RSX_SHADER_STAGE_VERTEX, vs.data(), (u32)vs.size(), &nv, log, sizeof log)) {
                fprintf(stderr, "pipeline %u vertex: %s\n", r.id, log); failed++;
            } else if (rsx_hlsl_to_spirv(psrc, RSX_SHADER_STAGE_FRAGMENT, ps.data(), (u32)ps.size(), &np, log, sizeof log)) {
                fprintf(stderr, "pipeline %u fragment: %s\n", r.id, log); failed++;
            } else {
                out.push_back(r.id); out.push_back(nv); out.push_back(np);
                out.insert(out.end(), vs.begin(), vs.begin() + nv);
                out.insert(out.end(), ps.begin(), ps.begin() + np);
                n++;
            }
        }
        o += 8 + bytes;
    }
    {
        u32 nv = 0;
        std::vector<u32> msvs(1 << 16);
        if (rsx_hlsl_to_spirv(kMsVs, RSX_SHADER_STAGE_VERTEX, msvs.data(), (u32)msvs.size(), &nv, log, sizeof log)) {
            fprintf(stderr, "ms vertex: %s\n", log); return 1;
        }
        for (uint32_t op = 0; op < REC_MS_OPS; op++)
            for (uint32_t sq = 0; sq < 2; sq++) {
                char src[1024];
                snprintf(src, sizeof src, "#define SX %u\n#define SY %u\n%s", 2u, sq ? 2u : 1u, kMsFs[op]);
                u32 np = 0;
                if (rsx_hlsl_to_spirv(src, RSX_SHADER_STAGE_FRAGMENT, ps.data(), (u32)ps.size(), &np, log, sizeof log)) {
                    fprintf(stderr, "ms op %u: %s\n", op, log); return 1;
                }
                out.push_back(REC_MS_PROGRAM + op * 2u + sq); out.push_back(nv); out.push_back(np);
                out.insert(out.end(), msvs.begin(), msvs.begin() + nv);
                out.insert(out.end(), ps.begin(), ps.begin() + np);
                n++;
            }
    }
    FILE* g = fopen(argv[2], "wb");
    if (!g) { perror(argv[2]); return 1; }
    fwrite("FSPV", 1, 4, g);
    fwrite(&n, 4, 1, g);
    fwrite(out.data(), 4, out.size(), g);
    fclose(g);
    fprintf(stderr, "rec_spirv: %u pipelines translated, %u failed\n", n, failed);
    return failed ? 1 : 0;
}
