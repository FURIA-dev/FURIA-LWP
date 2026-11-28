#!/usr/bin/env python3
"""The game's music analyser (src/music.h) on decoded audio, against the recorded blocks.

    eq_audio.py check  <raw> <table B> [--offset N]   model vs RPCS3's blocks (fury_menu_eq.bin)
    eq_audio.py check  <raw> <table B> --offset N --aub <aub>   the same with the native blocks:
                       fury_logic --audio-blocks on <raw> looped twice, its first N + 512 frames cut
    eq_audio.py native <raw> <aub>                     model vs fury_logic --audio-blocks on <raw>
    eq_audio.py stats  <raw> <aud>                     glow byte and pulse: the old analysis vs the new

<raw>: f32 little-endian stereo at 48 kHz, e.g.
    ffmpeg -i <music> -ac 2 -ar 48000 -f f32le -acodec pcm_f32le <raw>
Decoded game audio is game-derived: keep it in GAME_DERIVED_do_not_share/ or on D:.
<aud>: fury_logic --audio <raw> 48000 <aud> 0, <aub>: fury_logic --audio-blocks <raw> <aub>
(formats at logic_main.cpp).

The model (music.h): mid = (L + R) / 2; every 512 samples the last 1024 through a periodic
Hann window and a 1024-point FFT; band b's level = G sqrt(sum over bins k with label(k) in
[lo_b, hi_b] of |X_k|^2), label(k) = k for k < 16 or k % 16 < 8, else k + 8
(mstream_dsp_multi_compressor's level loop), G = 0.006595.

check: finds the block grid against the table (offset into the decoded file, by the median
log error, coarse then fine), then each row's block (rows are polled, so a row can repeat or
skip a block: the best of the expected block -2..+3), and prints per band the median and p90
of |log(recorded / model)| after a per-band gain, the gains, and the normalised bands
(norm_step chained per row, dt one block) of both, mean |diff| per band.
"""
import struct
import sys

sys.dont_write_bytecode = True
import numpy as np  # noqa: E402

from eq_analyse import norm_step, peak_step  # noqa: E402

LO = np.array([0, 1, 2, 3, 6, 12, 21, 33, 50, 71, 97, 129, 168, 214, 267, 329])
HI = np.array([0, 1, 2, 5, 11, 20, 32, 49, 70, 96, 128, 167, 213, 266, 328, 511])
G = 0.006595
N, HOP = 1024, 512
k = np.arange(512)
LABEL = np.where((k < 16) | (k % 16 < 8), k, k + 8)
MASK = np.stack([(LABEL >= LO[b]) & (LABEL <= HI[b]) for b in range(16)], 1).astype(np.float64)   # 512 x 16
HANN = 0.5 - 0.5 * np.cos(2 * np.pi * np.arange(N) / N)


def load_raw(path):
    return np.fromfile(path, '<f4').reshape(-1, 2).astype(np.float64)


def blocks(x, off=0, n=None):
    """Levels of the blocks whose 1024 samples start at off + 512 j (x is looped if short)."""
    mid = (x[:, 0] + x[:, 1]) * 0.5
    if n is None:
        n = (len(mid) - off - N) // HOP + 1
    need = off + HOP * (n - 1) + N
    if need > len(mid):
        mid = np.tile(mid, need // len(mid) + 1)
    out = np.empty((n, 16))
    for s in range(0, n, 2048):
        j = np.arange(s, min(n, s + 2048))
        idx = off + HOP * j[:, None] + np.arange(N)[None, :]
        F = np.fft.rfft(mid[idx] * HANN, axis=1)[:, :512]
        out[j - 0] = np.sqrt((np.abs(F) ** 2) @ MASK) * G
    return out


def load_table(path):
    b = open(path, 'rb').read()
    assert b[:8] == b'FURYEQB1'
    rows = struct.unpack_from('<I', b, 8)[0]
    T = np.frombuffer(b[32:32 + rows * 72], np.uint8).reshape(rows, 72)
    return T[:, :8].copy().view('<f8')[:, 0], T[:, 8:].copy().view('<f4').astype(np.float64)


def load_aud(path):
    b = open(path, 'rb').read()
    assert b[:8] == b'FURYAUD1'
    nf, nb = struct.unpack_from('<II', b, 8)
    R = np.frombuffer(b[16:16 + nf * 132], np.uint8).reshape(nf, 132)
    return (R[:, :4].copy().view('<u4')[:, 0], R[:, 4:68].copy().view('<f4').astype(np.float64),
            R[:, 68:132].copy().view('<f4').astype(np.float64))


def log_err(M, B, nz):
    d = np.log(np.maximum(M, 1e-12)) - np.log(np.maximum(B, 1e-12))
    g = np.median(d[nz], 0)
    return np.abs(d - g)[nz], g


def align(M, B, nz):
    lM = np.log(np.maximum(M, 1e-12)); lB = np.log(np.maximum(B, 1e-12))
    g = np.median((lM - lB[:len(M)])[nz], 0)
    j, js = 0, []
    for i in range(len(M)):
        if nz[i]:
            c = np.arange(max(0, j - 2), min(len(B), j + 4))
            j = int(c[np.argmin(np.abs(lM[i] - lB[c] - g).mean(1))])
        js.append(j)
        j += 1
    return np.array(js)


def load_aub(path):
    """fury_logic --audio-blocks: row i is block i + 1 (samples 512 (i - 1) .. 512 (i + 1))."""
    b = open(path, 'rb').read()
    assert b[:8] == b'FURYAUB1'
    n = struct.unpack_from('<I', b, 8)[0]
    return np.frombuffer(b[12:12 + 64 * n], '<f4').reshape(n, 16).astype(np.float64)


def check(raw, table, off=None, aud=None):
    x = load_raw(raw)
    t, M = load_table(table)
    nz = ~(M == 0).all(1)
    rows = len(M)
    if aud is not None:
        # --audio-blocks on <raw> cut by `off` + 512 frames: its row j + 1 starts at
        # off + 512 j of the uncut file, as blocks(x, off)[j].
        B = load_aub(aud)[1:]
        print(f'native blocks from {aud} ({len(B)}), grid offset {off}')
    elif off is None:
        def score(o, n=rows):
            e, _ = log_err(M[:n], blocks(x, o, n), nz[:n])
            return np.median(e)
        c = min(range(0, 48000 * 3, 64), key=lambda o: score(o, 600))
        off = min(range(max(0, c - 63), c + 64, 2), key=score)
        off = min(range(max(0, off - 1), off + 2), key=score)
    if aud is None:
        B = blocks(x, off, rows + 40)
    js = align(M, B, nz)
    e, g = log_err(M, B[js], nz)
    steps = np.diff(js)
    print(f'block grid: offset {off} samples into the decoded file; rows {rows} ({nz.sum()} nonzero);'
          f' row-to-row block steps 1: {np.mean(steps == 1):.4f}, other: {np.sum(steps != 1)}')
    print('band            ' + ' '.join(f'{b:6d}' for b in range(16)))
    print('median |dlog|   ' + ' '.join(f'{v:6.4f}' for v in np.median(e, 0)))
    print('p90 |dlog|      ' + ' '.join(f'{v:6.4f}' for v in np.quantile(e, 0.9, axis=0)))
    print('gain rec/model  ' + ' '.join(f'{v:6.3f}' for v in np.exp(g)))
    # The normalised bands, both chained the same way (dt one block): scale free per band.
    dt = np.float32(512 / 48000)
    fa = pa = fb = pb = np.zeros(16, np.float32)
    na, nb_ = [], []
    for i in range(rows):
        fa, pa, ba = norm_step(fa, pa, M[i].astype(np.float32), dt)
        fb, pb, bb = norm_step(fb, pb, B[js[i]].astype(np.float32), dt)
        na.append(ba); nb_.append(bb)
    na, nb_ = np.array(na), np.array(nb_)
    d = np.abs(na - nb_)[200:]
    print('normalised: mean |diff| ' + ' '.join(f'{v:6.4f}' for v in d.mean(0)))
    print('normalised: p99 |diff|  ' + ' '.join(f'{v:6.4f}' for v in np.quantile(d, 0.99, axis=0)))
    print('normalised: mean |diff| bands 10-12 (pulse, glow) %.4f, 13-14 (wave) %.4f, all %.4f'
          % (d[:, 10:13].mean(), d[:, 13:15].mean(), d.mean()))


def native(raw, aub):
    x = load_raw(raw)
    nat = load_aub(aub)
    B = blocks(np.concatenate([np.zeros((512, 2)), x]), 0, len(nat))   # row i starts at x 512 (i - 1)
    big = np.abs(B) > 1e-6
    rel = np.abs(nat - B) / np.maximum(np.abs(B), 1e-30)
    print(f'native vs model: {len(nat)} blocks; relative |diff| on levels > 1e-6:'
          f' max {rel[big].max():.3g}, p99 {np.quantile(rel[big], 0.99):.3g}, median {np.median(rel[big]):.3g}')
    print('per band max     ' + ' '.join(f'{rel[:, b][big[:, b]].max():.1e}' for b in range(16)))


def old_levels(x):
    """The provisional analysis (music.cpp before 11-28), per 60 fps frame: the last 1024 samples
    of the mean of all channels, Hann, the strongest bin in 16 log bands 50 Hz..16 kHz,
    -60 dB..0 to 0..1; no normaliser."""
    mid = x.mean(1)
    nf = len(mid) * 60 // 48000
    out = np.zeros((nf, 16))
    lo = (50 * 320 ** (np.arange(16) / 16) * 1024 / 48000).astype(int)
    hi = (50 * 320 ** (np.arange(1, 17) / 16) * 1024 / 48000).astype(int)
    for f in range(nf):
        e = (f + 1) * 800
        if e < 1024:
            continue
        X = np.abs(np.fft.fft(mid[e - 1024:e] * HANN))[:512]
        for b in range(16):
            pk = X[lo[b]:min(hi[b], 511) + 1].max()
            out[f, b] = np.clip((20 * np.log10(pk / 256 + 1e-9) + 60) / 60, 0, 1)
    return out


def widget(bands):
    """Per frame: the widget's peaks (one frame late, damp 0.02), m, the glow byte, the pulse."""
    peaks = np.zeros(16, np.float32)
    prev_b = np.zeros(16, np.float32)
    m_prev = np.float32(0)
    glow, pulse = [], []
    for b in bands.astype(np.float32):
        peaks = peak_step(peaks, prev_b, np.float32(0.02))
        m = np.float32((peaks[10] + peaks[11] + peaks[12]) * np.float32(1 / 3))
        xg = m if m <= m_prev else np.float32(24) * m
        glow.append(int(np.clip(np.clip(np.float32(0.016) * xg, 0.02, 0.15) * 255, 0, 255)))
        pulse.append(float(((prev_b[10] + prev_b[11] + prev_b[12]) / 3 - 0.6) * 1.2 + 1))
        m_prev = m
        prev_b = b
    return np.array(glow), np.array(pulse)


def stats(raw, aud):
    x = load_raw(raw)
    _, _, new = load_aud(aud)
    for name, bands in (('old', old_levels(x)), ('new', new)):
        g, p = widget(bands)
        g, p = g[120:], p[120:]
        d = np.abs(np.diff(p))
        print(f'{name}: frames {len(g)}; glow byte p10/p50/p90 {np.quantile(g, 0.1):.0f}/{np.median(g):.0f}/'
              f'{np.quantile(g, 0.9):.0f}, at 38: {np.mean(g == 38):.3f}, at 5: {np.mean(g == 5):.3f};'
              f' pulse p5/p50/p95 {np.quantile(p, 0.05):.3f}/{np.median(p):.3f}/{np.quantile(p, 0.95):.3f},'
              f' mean |d| per frame {d.mean():.4f}, rises above 0.9 per s {np.sum((p[1:] > 0.9) & (p[:-1] <= 0.9)) / (len(p) / 60):.2f}')


def main():
    a = sys.argv[1:]
    if len(a) < 3:
        sys.exit(__doc__)
    if a[0] == 'check':
        off = int(a[a.index('--offset') + 1]) if '--offset' in a else None
        check(a[1], a[2], off, a[a.index('--aub') + 1] if '--aub' in a else None)
    elif a[0] == 'native':
        native(a[1], a[2])
    elif a[0] == 'stats':
        stats(a[1], a[2])
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
