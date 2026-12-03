"""The .spv container (tools/recorder/rec_spirv.cpp: 'FSPV', u32 n, then n x
{ u32 pipeline id, u32 vs_words, u32 ps_words, words }) per program: counts, and
an optimised copy through SPIRV-Tools' spirv-opt with a given pass list.

  python tools/spv_opt.py stats <frame.spv> [--rec <frame.rec>] [--ids 4,116,...] [--particles]
  python tools/spv_opt.py opt <in.spv> <out.spv> --spirv-opt <exe> --spirv-val <exe>
                              (--recipe exact | --passes "<flags>") [--rec <frame.rec>] [--particles | --ids ...]

stats: per program (vs, ps) the instruction count, Function-storage variables,
OpAccessChain (and how many with a non-constant index), OpLoad, OpStore,
OpExtInst, loops (OpLoopMerge), conditional branches, OpPhi, Output variables.
--particles: draw 1's pipeline and its variants only (from --rec: the pipeline
bound at draw 1 and at every REC_MARK >= REC_VARIANT_MARK of draw 1).

opt: every chosen program (all without --ids / --particles) through spirv-opt
with exactly --passes, then spirv-val; the counts before and after; the container
written in the same format and order (programs not chosen copied unchanged). A
program spirv-opt or spirv-val rejects stops the run. The pass list is the
caller's (--passes) or the recipe below; '@fold-int' in it runs fold_int between
two spirv-opt stages.

--recipe exact (EXACT_PASSES; SPIRV-Tools v2026.4, ef96ed763b43, 12-03): no pass in
it computes a float. Inlining, load/store forwarding, SSA rewrite, scalar
replacement and copy propagation move values without changing them; dead-code,
dead-function, vector and block passes remove or join what is never used; the
loop unroller copies loop bodies and replaces the loop's branch by an unconditional
one (its trip counts are integer analyses); dead-branch elimination resolves only
boolean constants (OpConstantTrue/False/Null and OpLogicalNot of them). None of
these call the instruction folder (checked in their sources). Left out on purpose:
the -O / -Os recipes, --simplify-instructions, --ccp and every other folding pass,
which fold and reassociate float arithmetic. The array indices the unroller leaves
as integer additions are folded by fold_int here (integers only). Checked: the
12 fury_frames hash sets on Windows identical with every program so optimised.
"""

import os
import struct
import subprocess
import sys
import tempfile

OP = {"Variable": 59, "Load": 61, "Store": 62, "AccessChain": 65, "InBoundsAccessChain": 66, "ExtInst": 12,
      "LoopMerge": 246, "BranchConditional": 250, "Phi": 245, "Constant": 43, "ConstantComposite": 44,
      "SpecConstant": 50, "FunctionCall": 57}
SC_FUNCTION, SC_OUTPUT = 7, 3
REC_PIPELINE, REC_BIND_PIPELINE, REC_MARK = 8, 10, 30   # fury_rec.h enum order (REC_INIT = 1)
REC_VARIANT_MARK = 0xFFFE0000


def read_container(path):
    d = open(path, "rb").read()
    if d[:4] != b"FSPV":
        raise SystemExit(f"{path}: not an FSPV container")
    n = struct.unpack_from("<I", d, 4)[0]
    o, progs = 8, []
    for _ in range(n):
        pid, nv, np_ = struct.unpack_from("<III", d, o)
        o += 12
        vs = list(struct.unpack_from(f"<{nv}I", d, o)); o += 4 * nv
        ps = list(struct.unpack_from(f"<{np_}I", d, o)); o += 4 * np_
        progs.append([pid, vs, ps])
    return progs


def write_container(path, progs):
    with open(path, "wb") as f:
        f.write(b"FSPV" + struct.pack("<I", len(progs)))
        for pid, vs, ps in progs:
            f.write(struct.pack("<III", pid, len(vs), len(ps)))
            f.write(struct.pack(f"<{len(vs)}I", *vs))
            f.write(struct.pack(f"<{len(ps)}I", *ps))


def counts(words):
    if not words:
        return None
    c = {k: 0 for k in ("insts", "func_vars", "access", "access_dyn", "load", "store", "extinst", "loops", "branches",
                        "phi", "outputs", "calls")}
    consts = set()
    i = 5
    insts = []
    while i < len(words):
        wc, op = words[i] >> 16, words[i] & 0xFFFF
        if wc == 0:
            break
        insts.append((op, words[i + 1:i + wc]))
        i += wc
    for op, a in insts:
        if op in (OP["Constant"], OP["ConstantComposite"], OP["SpecConstant"]) and len(a) >= 2:
            consts.add(a[1])
    for op, a in insts:
        c["insts"] += 1
        if op == OP["Variable"] and len(a) >= 3:
            if a[2] == SC_FUNCTION: c["func_vars"] += 1
            if a[2] == SC_OUTPUT: c["outputs"] += 1
        elif op in (OP["AccessChain"], OP["InBoundsAccessChain"]):
            c["access"] += 1
            if any(x not in consts for x in a[3:]): c["access_dyn"] += 1
        elif op == OP["Load"]: c["load"] += 1
        elif op == OP["Store"]: c["store"] += 1
        elif op == OP["ExtInst"]: c["extinst"] += 1
        elif op == OP["LoopMerge"]: c["loops"] += 1
        elif op == OP["BranchConditional"]: c["branches"] += 1
        elif op == OP["Phi"]: c["phi"] += 1
        elif op == OP["FunctionCall"]: c["calls"] += 1
    return c


def fmt(c):
    if not c:
        return "-"
    return (f"insts {c['insts']:5d} fvars {c['func_vars']:3d} access {c['access']:4d} (dyn {c['access_dyn']:3d}) "
            f"load {c['load']:4d} store {c['store']:4d} ext {c['extinst']:3d} loops {c['loops']:2d} "
            f"br {c['branches']:3d} phi {c['phi']:3d} calls {c['calls']:3d} outputs {c['outputs']:2d}")


def particle_ids(rec):
    d = open(rec, "rb").read()
    o, draw, pipe, ids = 8, 0, 0, []
    while o + 8 <= len(d):
        op, n = struct.unpack_from("<II", d, o)
        p = o + 8
        if op == REC_MARK:
            draw = struct.unpack_from("<I", d, p)[0]
        elif op == REC_BIND_PIPELINE:
            pipe = struct.unpack_from("<I", d, p)[0]
            if draw == 1 or (draw >= REC_VARIANT_MARK and (draw & 0xFF) == 1):
                if pipe not in ids: ids.append(pipe)
        o = p + n
    return ids


def chosen(args, progs):
    if "--ids" in args:
        return {int(x) for x in args[args.index("--ids") + 1].split(",")}
    if "--particles" in args:
        if "--rec" not in args: raise SystemExit("--particles needs --rec <frame.rec>")
        return set(particle_ids(args[args.index("--rec") + 1]))
    return {p[0] for p in progs}


EXACT_PASSES = ("--inline-entry-points-exhaustive --eliminate-dead-functions --eliminate-local-single-block "
                "--eliminate-local-single-store --ssa-rewrite --loop-unroll --eliminate-dead-branches --merge-blocks "
                "@fold-int --scalar-replacement=0 --eliminate-local-single-block --eliminate-local-single-store "
                "--ssa-rewrite --copy-propagate-arrays --scalar-replacement=0 --ssa-rewrite --eliminate-dead-branches "
                "--merge-blocks --eliminate-dead-code-aggressive --vector-dce --eliminate-dead-code-aggressive")

INT_OPS = {128: lambda a, b: a + b, 130: lambda a, b: a - b, 132: lambda a, b: a * b}   # OpIAdd, OpISub, OpIMul


def fold_int(words):
    """Integer arithmetic of integer constants (OpIAdd, OpISub, OpIMul) folded to
    OpConstants, the folded ids replaced in access-chain indices and in other such
    integer operations: what loop unrolling leaves as array indices. 32-bit two's
    complement, as the GPU computes it; no float instruction is touched (spirv-opt's
    own folder would fold float arithmetic too). The folded instructions are left
    for dead-code elimination. Returns the module and the number folded."""
    hdr = list(words[:5])
    insts = []
    i = 5
    while i < len(words):
        wc = words[i] >> 16
        insts.append(list(words[i:i + wc]))
        i += wc
    int_types = {}   # type id -> (width, signed)
    consts = {}      # id -> (type, value)
    by_val = {}      # (type, value) -> id
    last_const = 0
    for k, ins in enumerate(insts):
        op = ins[0] & 0xFFFF
        if op == 21: int_types[ins[1]] = (ins[2], ins[3])
        if op == 43 and ins[1] in int_types and int_types[ins[1]][0] == 32:
            consts[ins[2]] = (ins[1], ins[3]); by_val.setdefault((ins[1], ins[3]), ins[2])
        if op in (21, 43, 44, 22, 23, 24, 32, 33, 30, 31, 41, 42, 46): last_const = k
    replace, new_consts, folded = {}, [], 0
    changed = True
    while changed:
        changed = False
        for ins in insts:
            op = ins[0] & 0xFFFF
            ops = ins[3:] if op in INT_OPS else ins[4:] if op in (65, 66) else []
            base = 3 if op in INT_OPS else 4
            for j, x in enumerate(ops):   # uses of folded ids
                if x in replace: ins[base + j] = replace[x]; changed = True
            if op in INT_OPS and ins[2] not in replace and ins[3] in consts and ins[4] in consts and ins[1] in int_types:
                t = ins[1]
                v = INT_OPS[op](consts[ins[3]][1], consts[ins[4]][1]) & 0xFFFFFFFF
                cid = by_val.get((t, v))
                if cid is None:
                    cid = hdr[3]; hdr[3] += 1
                    new_consts.append([(4 << 16) | 43, t, cid, v])
                    consts[cid] = (t, v); by_val[(t, v)] = cid
                replace[ins[2]] = cid
                folded += 1; changed = True
    insts[last_const + 1:last_const + 1] = new_consts
    out = hdr
    for ins in insts: out += ins
    return out, folded


def run_opt(words, exe, val, passes, tmp):
    """passes: spirv-opt flags; '@fold-int' runs fold_int between two spirv-opt stages."""
    stages = [s.strip() for s in passes.split("@fold-int")]
    for k, st in enumerate(stages):
        if st: words = run_opt1(words, exe, val, st, tmp)
        if k < len(stages) - 1: words, _ = fold_int(words)
    return words


def run_opt1(words, exe, val, passes, tmp):
    src, dst = os.path.join(tmp, "in.spv"), os.path.join(tmp, "out.spv")
    open(src, "wb").write(struct.pack(f"<{len(words)}I", *words))
    r = subprocess.run([exe] + passes.split() + [src, "-o", dst], capture_output=True, text=True)
    if r.returncode: raise SystemExit(f"spirv-opt failed: {r.stderr.strip()}")
    r = subprocess.run([val, dst], capture_output=True, text=True)
    if r.returncode: raise SystemExit(f"spirv-val rejects the result: {r.stderr.strip()}")
    d = open(dst, "rb").read()
    return list(struct.unpack(f"<{len(d) // 4}I", d))


def main(a):
    if len(a) < 3 or a[1] not in ("stats", "opt"):
        print(__doc__.strip()); return 2
    if a[1] == "stats":
        progs = read_container(a[2])
        ids = chosen(a, progs)
        for pid, vs, ps in progs:
            if pid in ids:
                print(f"pipe {pid:10d} vs {fmt(counts(vs))}\n{'':15s} ps {fmt(counts(ps))}")
        return 0
    progs = read_container(a[2])
    out = a[3]
    exe = a[a.index("--spirv-opt") + 1]; val = a[a.index("--spirv-val") + 1]
    passes = EXACT_PASSES if "--recipe" in a and a[a.index("--recipe") + 1] == "exact" else a[a.index("--passes") + 1]
    ids = chosen(a, progs)
    print(f"spirv-opt {passes}")
    with tempfile.TemporaryDirectory() as tmp:
        for p in progs:
            if p[0] not in ids: continue
            for k, stage in ((1, "vs"), (2, "ps")):
                if not p[k]: continue
                before = counts(p[k])
                p[k] = run_opt(p[k], exe, val, passes, tmp)
                print(f"pipe {p[0]:10d} {stage} before {fmt(before)}\n{'':18s}after  {fmt(counts(p[k]))}")
    write_container(out, progs)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
