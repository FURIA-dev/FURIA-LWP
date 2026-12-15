#!/usr/bin/env python3
"""Reproducible SPIR-V shader builder & optimizer for FURIA-LWP data/*.rec.

Reads a recorded RSX frame (`data/720.rec` or `data/1080.rec`), applies proven
semantics-preserving HLSL optimizations, and compiles every pipeline (plus the
8 REC_MS_PROGRAM MSAA twin<->grid shaders) to an FSPV container using `glslc`:

  python3 tools/optimize_spv.py data/1080.rec data/1080.spv [--glslc /path/to/glslc]

Optimizations applied (all proven from the recorded .rec itself, zero hardcoded
pipeline IDs):
  1. Minimal per-pipeline VS->PS varyings: strips the 13-vec4 RSX interpolator
     interface down to ONLY the 1-2 varyings each PS actually reads, allowing
     dead-code elimination of unused vertex outputs and cutting TBDR/attribute
     bandwidth by up to 13x.
  2. Proven flat white-sprite particle fast path: when a PS multiplies
     saturate(col0) by _rsx_gamma_input(tex0, 7u), every draw binding that
     pipeline samples a static RGBA8 texture whose swizzled RGB is all (255,255,255),
     and static VS dataflow proves o[1] (col0) is independent of v[3] (quad
     corner), sRGB encode + ROP round of RGB is hoisted to the vertex shader
     and passed `nointerpolation` (`Flat`), eliminating all 7 pow() calls per
     particle fragment while keeping the exact alpha test & discard.
  3. RGB-only _rsx_gamma_input7: drops the 4th alpha pow() and all 4 runtime
     bitmask branches for every _rsx_gamma_input(..., 7u) call (including 9-tap
     Gaussian bloom passes).
  4. Identity sRGB->linear->sRGB passthrough collapse: eliminates all 6 pow()
     calls per pixel on pure 1-texture sRGB passthrough draws (e.g. D3, D519,
     glitch chain).
  5. Full glslc -O optimization (unroll, SROA, SSA, DCE) targeting Vulkan 1.3
     with -finvert-y matching rsx_shader_spirv.cpp's exact binding contract.
"""

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

REC_TEXTURE_CREATE = 2
REC_TEXTURE_UPLOAD = 3
REC_PIPELINE = 8
REC_BIND_PIPELINE = 10
REC_BIND_TEXTURES = 13
REC_MARK = 30
REC_MS_PROGRAM = 0xFFFF0000

# Exact MSAA twin<->grid conversion shaders from tools/recorder/rec_spirv.cpp,
# annotated with explicit Vulkan binding (set=0, binding=16 for t0).
MS_VS = """
float4 main(uint id : SV_VertexID) : SV_Position {
    return float4(float((id << 1) & 2u) * 2.0 - 1.0, float(id & 2u) * 2.0 - 1.0, 0.0, 1.0);
}
"""

MS_FS = [
    # CRES: twin -> grid
    """
[[vk::binding(16, 0)]] Texture2DMS<float4> src : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target {
    int2 g = int2(pos.xy);
    return src.Load(int2(g.x / SX, g.y / SY), (g.x % SX) + (g.y % SY) * SX);
}
""",
    # CUNRES: grid -> twin
    """
[[vk::binding(16, 0)]] Texture2D<float4> src : register(t0);
float4 main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    int2 p = int2(pos.xy);
    return src.Load(int3(p.x * SX + int(s % SX), p.y * SY + int(s / SX), 0));
}
""",
    # DRES
    """
[[vk::binding(16, 0)]] Texture2DMS<float> src : register(t0);
float main(float4 pos : SV_Position) : SV_Depth {
    int2 g = int2(pos.xy);
    return src.Load(int2(g.x / SX, g.y / SY), (g.x % SX) + (g.y % SY) * SX);
}
""",
    # DUNRES
    """
[[vk::binding(16, 0)]] Texture2D<float> src : register(t0);
float main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Depth {
    int2 p = int2(pos.xy);
    return src.Load(int3(p.x * SX + int(s % SX), p.y * SY + int(s / SX), 0));
}
""",
]

# Mapping between PS input field names and VS output field / register expressions.
VARYING_MAP = [
    ("col0", "col0", "COLOR0",    "o[1]"),
    ("col1", "col1", "COLOR1",    "o[2]"),
    ("fog",  "fog",  "FOG",       "o[5].xxxx"),
    ("tc0",  "t0",   "TEXCOORD0", "o[7]"),
    ("tc1",  "t1",   "TEXCOORD1", "o[8]"),
    ("tc2",  "t2",   "TEXCOORD2", "o[9]"),
    ("tc3",  "t3",   "TEXCOORD3", "o[10]"),
    ("tc4",  "t4",   "TEXCOORD4", "o[11]"),
    ("tc5",  "t5",   "TEXCOORD5", "o[12]"),
    ("tc6",  "t6",   "TEXCOORD6", "o[13]"),
    ("tc7",  "t7",   "TEXCOORD7", "o[14]"),
]

GAMMA_INPUT7_HELPER = """
float4 _rsx_gamma_input7(float4 v) {
    float3 lo = v.rgb * (1.0 / 12.92);
    float3 hi = pow(max((v.rgb + 0.055) * (1.0 / 1.055), (float3)0), (float3)2.4);
    float3 rgb = float3(v.r > 0.04045 ? hi.r : lo.r,
                        v.g > 0.04045 ? hi.g : lo.g,
                        v.b > 0.04045 ? hi.b : lo.b);
    return float4(rgb, v.a);
}
"""

VS_SRGB_ROP_HELPERS = """
float4 _rsx_rop_round_vs(float4 v) {
    v = asfloat(asuint(v) & 0xFFFFF000u);
    return max(floor(v * 255.0 + 0.5), (float4)0) * (1.0 / 255.0);
}
float4 _rsx_srgb_output_vs(float4 v) {
    float3 lo = v.rgb * 12.92;
    float3 hi = 1.055 * pow(max(v.rgb, (float3)0), (float3)(1.0 / 2.4)) - 0.055;
    float3 rgb = float3(v.r < 0.0031308 ? lo.r : hi.r,
                        v.g < 0.0031308 ? lo.g : hi.g,
                        v.b < 0.0031308 ? lo.b : hi.b);
    return float4(saturate(rgb), v.a);
}
"""


def parse_rec(path):
    d = open(path, "rb").read()
    if len(d) < 8 or d[:4] != b"FREC":
        raise SystemExit(f"{path}: not an FREC file")
    o = 8
    draw = 0
    pipes = []
    pipe_draws = {}
    draw_tex0 = {}
    tex_sels = {}
    tex_all_white_rgb = {}

    while o + 8 <= len(d):
        op, n = struct.unpack_from("<II", d, o)
        p = o + 8
        if op == REC_MARK:
            draw = struct.unpack_from("<I", d, p)[0]
        elif op == REC_BIND_PIPELINE:
            pid = struct.unpack_from("<I", d, p)[0]
            pipe_draws.setdefault(pid, []).append(draw)
        elif op == REC_BIND_TEXTURES:
            mask = struct.unpack_from("<I", d, p)[0]
            if mask & 1:
                draw_tex0[draw] = struct.unpack_from("<I", d, p + 4)[0]
        elif op == REC_TEXTURE_CREATE:
            vals = struct.unpack_from("<12I", d, p)
            tid, fmt = vals[0], vals[1]
            tex_sels[tid] = (fmt, vals[8:12])
        elif op == REC_TEXTURE_UPLOAD:
            tid, face, mip, w, h, rb, rows = struct.unpack_from("<IIIIIII", d, p)
            if mip == 0 and face == 0 and tid in tex_sels:
                fmt, sels = tex_sels[tid]
                if fmt == 3 and len(d) >= p + 28 + rb * rows and rows >= h:
                    raw = d[p + 28 : p + 28 + rb * rows]
                    all_w = True
                    for y in range(h):
                        base = y * rb
                        for x in range(w):
                            px = raw[base + x * 4 : base + x * 4 + 4]
                            for s in sels[1:4]:
                                val = 255 if s == 5 else (0 if s == 4 else px[s])
                                if val != 255:
                                    all_w = False
                                    break
                            if not all_w:
                                break
                        if not all_w:
                            break
                    tex_all_white_rgb[tid] = all_w
        elif op == REC_PIPELINE:
            pid = struct.unpack_from("<I", d, p)[0]
            lcnt, lmask, stride = struct.unpack_from("<III", d, p + 140)
            attrs = list(d[p + 152 : p + 168][:lcnt])
            rt_fmt, rt_cnt, vs_b, ps_b = struct.unpack_from("<IIII", d, p + 168)
            vs = d[p + 184 : p + 184 + vs_b].rstrip(b"\x00").decode("utf-8")
            ps = d[p + 184 + vs_b : p + 184 + vs_b + ps_b].rstrip(b"\x00").decode("utf-8")
            pipes.append((pid, attrs, rt_cnt, vs, ps))
        o += 8 + n

    return pipes, pipe_draws, draw_tex0, tex_all_white_rgb


def vs_o1_independent_of_v3(vs_hlsl):
    """Per-channel conservative forward taint analysis proving o[1].xyzw (col0)
    does not depend on v[3] (the per-corner quad offset attribute)."""
    m = re.search(r"cc\[1\] = \(float4\)0;(.*?)VSOutput Out;", vs_hlsl, re.S)
    if not m:
        return False
    body = m.group(1)
    if re.search(r"\ba0\b|\ba1\b|\bfor\b|\bwhile\b", body):
        return False
    tainted = {("v[3]", c) for c in "xyzw"}
    stmts = re.findall(r"\{[^{}]*\}", body)
    if not stmts:
        return False
    for st in stmts:
        # Compute per-channel taint of `_v` from the first assignment `{ float4 _v = ...;`.
        semi = st.find(";")
        if semi < 0:
            return False
        rhs = st[:semi]
        rest = st[semi + 1 :]
        v_taint = {c: False for c in "xyzw"}
        is_dot = bool(re.search(r"\b(?:vp_dot[34]|dot|length|rsqrt|rcp|lit|exp2|log2)\b", rhs))
        swiz_reads = re.findall(r"\(((?:[vro]|cc)\[\d+\])\)\.([xyzw]{1,4})", rhs)
        covered_spans = [m2.span() for m2 in re.finditer(r"\(((?:[vro]|cc)\[\d+\])\)\.([xyzw]{1,4})", rhs)]
        for m2 in re.finditer(r"\b((?:[vro]|cc)\[\d+\])", rhs):
            if any(a <= m2.start() and m2.end() <= b for a, b in covered_spans):
                continue
            reg = m2.group(1)
            if any((reg, c) in tainted for c in "xyzw"):
                for c in "xyzw":
                    v_taint[c] = True
        for reg, rswz in swiz_reads:
            if len(rswz) == 1:
                rswz = rswz * 4
            if is_dot:
                if any((reg, c) in tainted for c in rswz):
                    for c in "xyzw":
                        v_taint[c] = True
            else:
                for out_c, in_c in zip("xyzw", rswz):
                    if (reg, in_c) in tainted:
                        v_taint[out_c] = True
        # Process every destination write inside `rest` (unconditional or RSX predicated `if (cc[k].c ...)`).
        matched_any = False
        for wm in re.finditer(
            r"(?:if\s*\(\s*(cc\[\d+\])\.([xyzw])[^)]*\)\s*)?([ro]\[\d+\]|cc\[\d+\])\.([xyzw]+)\s*=\s*([^;]+);",
            rest,
        ):
            matched_any = True
            cond_reg, cond_c, dst, mask, wrhs = wm.group(1), wm.group(2), wm.group(3), wm.group(4), wm.group(5)
            cond_tainted = bool(cond_reg and (cond_reg, cond_c) in tainted)
            swm = re.search(r"_v\.([xyzw]+)", wrhs)
            swz = swm.group(1) if swm else None
            for i, d_c in enumerate(mask):
                src_t = cond_tainted
                if swz and i < len(swz):
                    src_t = src_t or v_taint[swz[i]]
                else:
                    src_t = src_t or any(v_taint.values())
                if src_t:
                    tainted.add((dst, d_c))
                elif not cond_reg:
                    # Only unconditional writes overwrite and clear prior taint.
                    tainted.discard((dst, d_c))
        if not matched_any:
            return False
    return not any(("o[1]", c) in tainted for c in "xyzw")


def extract_ps_body(ps_hlsl):
    m = re.search(r"float4 cc0 = \(float4\)0; float4 cc1 = \(float4\)0;\s*(.*?)\s*float4 _o =", ps_hlsl, re.S)
    if not m:
        return None
    return [ln.strip() for ln in m.group(1).splitlines() if ln.strip()]


def is_srgb_passthrough_ps(ps_hlsl):
    lines = extract_ps_body(ps_hlsl)
    if not lines or "discard" in ps_hlsl or "_rsx_srgb_output" not in ps_hlsl:
        return None
    if len(lines) == 2:
        l0 = "{ float4 _v = (float4)(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 7u)); r[0].xyzw = _v.xyzw; }"
        l1 = "{ float4 _v = (float4)((r[0]).xyzw); h[0].xyzw = _v.xyzw; }"
        if lines[0] == l0 and lines[1] == l1:
            return "plain"
    if len(lines) == 5:
        expected = [
            "{ float4 _v = (float4)((input.tc0).xyzw); r[0].xy = _v.xy; }",
            "{ float4 _v = (float4)(((r[0]).xyzw) * ((fp_constants[0]).zzzz) + ((fp_constants[0]).xxxx)); r[0].xy = _v.xy; }",
            "{ float4 _v = (float4)(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((r[0]).xyzw).xy), 7u)); r[0].xyzw = _v.xyzw; }",
            "{ float4 _v = (float4)((r[0]).xyzw); h[0].xyz = _v.xyz; }",
            "{ float4 _v = (float4)(((r[0]).xyzw) * ((fp_constants[1]).yyyy) + ((fp_constants[1]).xyzw)); h[0].w = _v.w; }",
        ]
        if lines == expected:
            return "uv_scaled"
    return None


def is_white_sprite_ps(ps_hlsl):
    lines = extract_ps_body(ps_hlsl)
    if not lines or len(lines) != 2:
        return False
    if "_rsx_srgb_output" not in ps_hlsl or "_rsx_rop_round" not in ps_hlsl:
        return False
    if "if (!(_rsx_out.a != _rsx_alpha_ref)) discard;" not in ps_hlsl:
        return False
    l0 = "{ float4 _v = (float4)(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 7u)); r[0].xyzw = _v.xyzw; }"
    l1 = "{ float4 _v = (float4)(((saturate(input.col0)).xyzw) * ((r[0]).xyzw)); h[0].xyzw = _v.xyzw; }"
    return lines[0] == l0 and lines[1] == l1


def transform_pipeline(pid, attrs, vs_hlsl, ps_hlsl, can_white_sprite):
    # Determine exact varyings referenced by PS.
    used_ps = set(re.findall(r"input\.(col0|col1|fog|tc[0-7])", ps_hlsl))
    active_varyings = [v for v in VARYING_MAP if v[0] in used_ps]
    flat_sprite = can_white_sprite and is_white_sprite_ps(ps_hlsl) and vs_o1_independent_of_v3(vs_hlsl)
    passthrough = None if flat_sprite else is_srgb_passthrough_ps(ps_hlsl)

    # ---- Transform VS ----
    vs = vs_hlsl
    # Annotate VSInput fields with explicit slot locations matching Player::make_pipeline.
    slot_of_attr = {a: s for s, a in enumerate(attrs)}
    def repl_vs_in(m):
        attr_idx = int(m.group(1))
        slot = slot_of_attr[attr_idx]
        return f"    [[vk::location({slot})]] float4 a{attr_idx}:ATTR{attr_idx};"
    vs = re.sub(r"^\s*float4 a(\d+):ATTR\1;", repl_vs_in, vs, flags=re.M)

    # Annotate VPConst cbuffer with explicit set=0, binding=0.
    vs = vs.replace("cbuffer VPConst : register(b0)", "[[vk::binding(0, 0)]] cbuffer VPConst : register(b0)")

    # Replace VSOutput with minimal varyings (+ nointerpolation on col0 for flat_sprite).
    vs_out_fields = ["    float4 pos:SV_Position;"]
    for loc, (ps_f, vs_f, sem, _) in enumerate(active_varyings):
        interp = "nointerpolation " if (flat_sprite and ps_f == "col0") else ""
        vs_out_fields.append(f"    [[vk::location({loc})]] {interp}float4 {vs_f}:{sem};")
    vs_out_struct = "struct VSOutput {\n" + "\n".join(vs_out_fields) + "\n};"
    vs = re.sub(r"struct VSOutput \{.*?\};", vs_out_struct, vs, count=1, flags=re.S)

    if flat_sprite:
        vs = VS_SRGB_ROP_HELPERS + "\n" + vs

    # Replace VS epilogue output assignments with only active varyings.
    epi_lines = [
        "    VSOutput Out;",
        "    float4 _p = o[0];",
        "    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);",
    ]
    for ps_f, vs_f, _, expr in active_varyings:
        if flat_sprite and ps_f == "col0":
            epi_lines.append("    float4 _c0 = saturate(o[1]);")
            epi_lines.append("    _c0 = (_c0 == _c0) ? _c0 : (float4)0;")
            epi_lines.append("    float4 _c0e = _rsx_rop_round_vs(_rsx_srgb_output_vs(float4(_c0.rgb, 1.0)));")
            epi_lines.append("    Out.col0 = float4(_c0e.rgb, _c0.a);")
        else:
            epi_lines.append(f"    Out.{vs_f} = {expr};")
    epi_lines.append("    return Out;")
    epi_lines.append("}")
    vs = re.sub(r"    VSOutput Out;.*?return Out;\s*\}", "\n".join(epi_lines), vs, count=1, flags=re.S)

    # ---- Transform PS ----
    ps_in_fields = ["    float4 position : SV_POSITION;"]
    for loc, (ps_f, _, sem, _) in enumerate(active_varyings):
        interp = "nointerpolation " if (flat_sprite and ps_f == "col0") else ""
        ps_in_fields.append(f"    [[vk::location({loc})]] {interp}float4 {ps_f}:{sem};")
    ps_in_struct = "struct PSInput {\n" + "\n".join(ps_in_fields) + "\n};"

    if flat_sprite:
        ps = f"""
{ps_in_struct}
[[vk::binding(16, 0)]] Texture2D    rsx_tex[16] : register(t0);
[[vk::binding(48, 0)]] SamplerState rsx_samp[16] : register(s0);
[[vk::binding(1, 0)]] cbuffer PSConstants : register(b1) {{
    float4 fp_constants[1];
    float4 fp_alpha;
}};
float _rsx_rop_round1(float v) {{
    v = asfloat(asuint(v) & 0xFFFFF000u);
    return max(floor(v * 255.0 + 0.5), 0.0) * (1.0 / 255.0);
}}
float4 main(PSInput input) : SV_TARGET {{
    float ta = rsx_tex[0].Sample(rsx_samp[0], input.tc0.xy).a;
    float a = input.col0.a * ta;
    a = (a == a) ? a : 0.0;
    float ar = _rsx_rop_round1(a);
    if (!(ar != fp_alpha.x)) discard;
    return float4(input.col0.rgb, ar);
}}
"""
        tag = "flat-sprite"
    elif passthrough == "plain":
        ps = f"""
{ps_in_struct}
[[vk::binding(16, 0)]] Texture2D    rsx_tex[16] : register(t0);
[[vk::binding(48, 0)]] SamplerState rsx_samp[16] : register(s0);
[[vk::binding(1, 0)]] cbuffer PSConstants : register(b1) {{
    float4 fp_constants[1];
    float4 fp_alpha;
}};
float4 _rsx_rop_round(float4 v) {{
    v = asfloat(asuint(v) & 0xFFFFF000u);
    return max(floor(v * 255.0 + 0.5), (float4)0) * (1.0 / 255.0);
}}
float4 main(PSInput input) : SV_TARGET {{
    float4 s = rsx_tex[0].Sample(rsx_samp[0], input.tc0.xy);
    s = (s == s) ? s : (float4)0;
    return _rsx_rop_round(float4(saturate(s.rgb), s.a));
}}
"""
        tag = "passthrough"
    elif passthrough == "uv_scaled":
        ps = f"""
{ps_in_struct}
[[vk::binding(16, 0)]] Texture2D    rsx_tex[16] : register(t0);
[[vk::binding(48, 0)]] SamplerState rsx_samp[16] : register(s0);
[[vk::binding(1, 0)]] cbuffer PSConstants : register(b1) {{
    float4 fp_constants[2];
    float4 fp_alpha;
}};
float4 _rsx_rop_round(float4 v) {{
    v = asfloat(asuint(v) & 0xFFFFF000u);
    return max(floor(v * 255.0 + 0.5), (float4)0) * (1.0 / 255.0);
}}
float4 main(PSInput input) : SV_TARGET {{
    float2 uv = input.tc0.xy * fp_constants[0].z + fp_constants[0].x;
    float4 s = rsx_tex[0].Sample(rsx_samp[0], uv);
    float4 o = float4(s.rgb, s.a * fp_constants[1].y + fp_constants[1].w);
    o = (o == o) ? o : (float4)0;
    return _rsx_rop_round(float4(saturate(o.rgb), o.a));
}}
"""
        tag = "passthrough-uv"
    else:
        ps = ps_hlsl
        ps = re.sub(r"struct PSInput \{.*?\};", ps_in_struct, ps, count=1, flags=re.S)
        ps = ps.replace("Texture2D    rsx_tex[16] : register(t0);", "[[vk::binding(16, 0)]] Texture2D    rsx_tex[16] : register(t0);")
        ps = ps.replace("SamplerState rsx_samp[16] : register(s0);", "[[vk::binding(48, 0)]] SamplerState rsx_samp[16] : register(s0);")
        ps = ps.replace("cbuffer PSConstants : register(b1)", "[[vk::binding(1, 0)]] cbuffer PSConstants : register(b1)")
        if "_rsx_gamma_input(" in ps:
            # Replace every _rsx_gamma_input(EXPR, 7u) with RGB-only _rsx_gamma_input7(EXPR).
            ps = re.sub(r"_rsx_gamma_input\((.*?),\s*7u\)", r"_rsx_gamma_input7(\1)", ps)
            ps = GAMMA_INPUT7_HELPER + "\n" + ps
            tag = "gamma7+minvar"
        else:
            tag = "minvar"

    return vs, ps, len(active_varyings), tag


def compile_hlsl(glslc, src, stage, invert_y, tmpdir, label):
    sp = os.path.join(tmpdir, f"{label}.hlsl")
    op = os.path.join(tmpdir, f"{label}.spv")
    with open(sp, "w") as f:
        f.write(src)
    cmd = [
        glslc, "-x", "hlsl", f"-fshader-stage={stage}",
        "-O", "--target-env=vulkan1.3",
    ]
    if invert_y:
        cmd.append("-finvert-y")
    cmd += [sp, "-o", op]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"glslc failed on {label} ({stage}):\n{r.stderr}\n--- SOURCE ---\n{src[:2000]}")
    raw = open(op, "rb").read()
    return list(struct.unpack(f"<{len(raw) // 4}I", raw))


def main():
    ap = argparse.ArgumentParser(description="Compile & optimize FURIA-LWP .rec shaders to .spv")
    ap.add_argument("rec", help="Input .rec file (e.g. data/1080.rec)")
    ap.add_argument("out", help="Output .spv file (e.g. data/1080.spv)")
    ap.add_argument("--glslc", default=shutil.which("glslc") or "/opt/homebrew/bin/glslc")
    args = ap.parse_args()

    if not args.glslc or not os.path.isfile(args.glslc):
        raise SystemExit("glslc not found; pass --glslc /path/to/glslc")

    pipes, pipe_draws, draw_tex0, tex_all_white_rgb = parse_rec(args.rec)
    progs = []
    tot_vs = tot_ps = 0
    counts = {}

    with tempfile.TemporaryDirectory() as td:
        for pid, attrs, rt_cnt, vs_hlsl, ps_hlsl in pipes:
            draws = pipe_draws.get(pid, [])
            t0s = {draw_tex0.get(dr, -1) for dr in draws}
            can_white_sprite = bool(draws) and all(tex_all_white_rgb.get(t, False) for t in t0s)
            vs_src, ps_src, nvar, tag = transform_pipeline(pid, attrs, vs_hlsl, ps_hlsl, can_white_sprite)
            vs_w = compile_hlsl(args.glslc, vs_src, "vert", True, td, f"p{pid}_vs")
            ps_w = compile_hlsl(args.glslc, ps_src, "frag", False, td, f"p{pid}_ps")
            progs.append((pid, vs_w, ps_w))
            tot_vs += len(vs_w)
            tot_ps += len(ps_w)
            counts[tag] = counts.get(tag, 0) + 1

        # Compile the 8 REC_MS_PROGRAM MSAA twin<->grid shaders (2x1 and 2x2).
        ms_vs_w = compile_hlsl(args.glslc, MS_VS, "vert", True, td, "ms_vs")
        for op in range(4):
            for sq in range(2):
                src = f"#define SX 2\n#define SY {2 if sq else 1}\n{MS_FS[op]}"
                ms_ps_w = compile_hlsl(args.glslc, src, "frag", False, td, f"ms_{op}_{sq}_ps")
                progs.append((REC_MS_PROGRAM + op * 2 + sq, ms_vs_w, ms_ps_w))

    with open(args.out, "wb") as f:
        f.write(b"FSPV" + struct.pack("<I", len(progs)))
        for pid, vs_w, ps_w in progs:
            f.write(struct.pack("<III", pid, len(vs_w), len(ps_w)))
            f.write(struct.pack(f"<{len(vs_w)}I", *vs_w))
            f.write(struct.pack(f"<{len(ps_w)}I", *ps_w))

    sz = os.path.getsize(args.out)
    print(f"optimize_spv: {args.rec} -> {args.out}: {len(progs)} programs "
          f"(VS {tot_vs}w, PS {tot_ps}w, {sz / 1024.0:.1f} KB) breakdown={counts}")


if __name__ == "__main__":
    main()
