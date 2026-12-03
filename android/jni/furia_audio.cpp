// The phone's output as the game's 16 bands: furia_audio.h.
#include "furia_audio.h"

#include "music.h"   // FuryAnalyser's declaration and kFuryAnalyserGain (src/, shared)

#include <cmath>
#include <complex>
#include <mutex>

// ---- the analyser, one block a snapshot ------------------------------------------
// src/music.cpp's FuryAnalyser, which the phone cannot compile (that file also holds
// the WASAPI loopback and includes windows.h; src/ stays untouched), reduced to what
// a snapshot needs: one block over exactly its 1024 samples. Bit for bit the block
// FuryAnalyser gives after reset() and feed() of those samples as L = R (its second,
// at pos_ = 1024: ring index (pos_ + i) & 1023 = i, oldest first), without its first
// (at 512, half zeros, unused). Same tables, built the same way (FuryAnalyser::
// FuryAnalyser), the same mid ((L + R) * 0.5f, feed) and the same FFT and sums
// (analyse). Keep in step with src/music.cpp: kBandLo / kBandHi, the constructor,
// feed's mid, analyse.
namespace {
const int kBandLo[16] = { 0, 1, 2, 3, 6, 12, 21, 33, 50, 71, 97, 129, 168, 214, 267, 329 };
const int kBandHi[16] = { 0, 1, 2, 5, 11, 20, 32, 49, 70, 96, 128, 167, 213, 266, 328, 511 };

struct SnapshotAnalyser {
    static constexpr int kN = FuryAnalyser::kN;
    float ring[kN];                  // the window's samples, oldest first (filled by the caller)
    float block[16] = {};
    float win[kN];
    std::complex<float> tw[kN / 2];
    unsigned short rev[kN];
    signed char band[kN / 2];
    std::complex<float> x[kN];       // the FFT's work buffer (no 8 KB on the listener's stack)

    SnapshotAnalyser()
    {
        const double pi = 3.14159265358979323846;
        for (int i = 0; i < kN; i++) {
            win[i] = (float)(0.5 - 0.5 * cos(2.0 * pi * i / kN));   // periodic Hann
            unsigned r = 0;
            for (int b = 0; b < 10; b++) r |= ((unsigned)i >> b & 1u) << (9 - b);
            rev[i] = (unsigned short)r;
        }
        for (int i = 0; i < kN / 2; i++) tw[i] = std::complex<float>((float)cos(-2.0 * pi * i / kN), (float)sin(-2.0 * pi * i / kN));
        for (int k = 0; k < kN / 2; k++) {
            const int label = (k < 16 || k % 16 < 8) ? k : k + 8;
            band[k] = -1;
            for (int b = 0; b < 16; b++)
                if (label >= kBandLo[b] && label <= kBandHi[b]) { band[k] = (signed char)b; break; }
        }
    }

    // FuryAnalyser::analyse at pos_ = kN.
    void analyse()
    {
        for (int i = 0; i < kN; i++) x[rev[i]] = ring[i] * win[i];
        for (int len = 2, step = kN / 2; len <= kN; len <<= 1, step >>= 1)
            for (int i = 0; i < kN; i += len)
                for (int k = 0; k < len / 2; k++) {
                    const std::complex<float> u = x[i + k], v = x[i + k + len / 2] * tw[k * step];
                    x[i + k] = u + v;
                    x[i + k + len / 2] = u - v;
                }
        double p[16] = {};
        for (int k = 0; k < kN / 2; k++)
            if (band[k] >= 0) p[band[k]] += (double)x[k].real() * x[k].real() + (double)x[k].imag() * x[k].imag();
        for (int b = 0; b < 16; b++) block[b] = (float)(sqrt(p[b]) * kFuryAnalyserGain);
    }
};
}   // namespace

// ---- the snapshots --------------------------------------------------------------

namespace {
std::mutex g_mx;   // the listener thread writes, the render thread reads
SnapshotAnalyser* g_an = nullptr;   // made at the first snapshot (tables ~20 KB)
FuryBandNormaliser g_norm;
float g_prev[16], g_cur[16];
int64_t g_t_prev = 0, g_t_cur = 0;   // steady ns of the last two snapshots (0: none)
bool g_on = false;
long long g_count = 0;
constexpr int64_t kStale = 250000000;   // ns without a snapshot: silence
}   // namespace

void audio_snapshot(const uint8_t* wave, int n, int rate_mhz, int64_t now_ns)
{
    if (n <= 0) return;
    const double rate = rate_mhz > 0 ? rate_mhz / 1000.0 : 48000.0;
    const double step = rate / 48000.0;
    std::lock_guard<std::mutex> l(g_mx);   // the snapshot thread alone writes g_an; the lock also orders the blocks
    if (!g_an) g_an = new SnapshotAnalyser;
    SnapshotAnalyser& an = *g_an;
    // To 48 kHz (linear, as FuryPcMusic::push), the last kN samples; each as L = R
    // through feed's mid, (L + R) * 0.5f.
    for (int i = 0; i < SnapshotAnalyser::kN; i++) {
        const double at = (n - 1) - (SnapshotAnalyser::kN - 1 - i) * step;   // the last output sample is the last input one
        float v = 0.0f;
        if (at >= 0.0) {
            const int i0 = (int)at;
            const float a = (float)(at - i0);
            const float s0 = (wave[i0] - 128) / 128.0f, s1 = i0 + 1 < n ? (wave[i0 + 1] - 128) / 128.0f : s0;
            v = s0 + (s1 - s0) * a;
        }
        an.ring[i] = (v + v) * 0.5f;
    }
    an.analyse();
    for (int b = 0; b < 16; b++) { g_prev[b] = g_t_cur ? g_cur[b] : an.block[b]; g_cur[b] = an.block[b]; }
    g_t_prev = g_t_cur ? g_t_cur : now_ns;
    g_t_cur = now_ns;
    g_count++;
}

void audio_capturing(bool on)
{
    std::lock_guard<std::mutex> l(g_mx);
    g_on = on;
    if (!on) g_t_prev = g_t_cur = 0;
}

void audio_bands(int64_t now_ns, float dt, float response, float out[16])
{
    float lv[16] = {};
    {
        std::lock_guard<std::mutex> l(g_mx);
        if (g_on && g_t_cur && now_ns - g_t_cur < kStale) {
            const int64_t span = g_t_cur - g_t_prev;
            float a = span > 0 ? (float)(now_ns - g_t_cur) / (float)span : 1.0f;
            a = a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
            for (int b = 0; b < 16; b++) lv[b] = g_prev[b] + (g_cur[b] - g_prev[b]) * a;
        }
        g_norm.step(lv, dt, out);
    }
    if (response != 1.0f && response > 0.0f)   // FuryPcMusic::bands
        for (int b = 10; b <= 12; b++)
            if (out[b] > 0.0f && out[b] < 1.0f) out[b] = powf(out[b], response);
}

void audio_reset()
{
    std::lock_guard<std::mutex> l(g_mx);
    g_norm.reset();
    g_t_prev = g_t_cur = 0;
}

long long audio_snapshots()
{
    std::lock_guard<std::mutex> l(g_mx);
    return g_count;
}
