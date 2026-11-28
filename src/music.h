// What the PC is playing, as the 16 equaliser bands the game's sound system
// hands BackgroundAnimFury (0x30FBBC): WASAPI loopback of the default output
// device, through the game's analyser and the game's normaliser.
//
// The game's analyser (docs/background_logic.md "Music"): SoundSystem's init
// (0x3116A8..0x311AFC) puts two MultiStream DSP instances on bus 0x80003 and
// hands each 8 band records (s+0x614, s+0x618; 48 bytes: +0 level, +4/+8 the
// first and last bin, +0xC ratio 1, +0x10 threshold 0, +0x14/+0x18 attack /
// release 0.005 / 0.075 s, ...; the PPU side 0x44B5C4). The DSP is
// mstream_dsp_multi_compressor.pic (EBOOT SPU image 11); in its analysis
// mode (handle +4 = 1) each band call runs only the level routine (LS 0x3B0)
// and DMA-puts the record back (0xC4C..0xC8C): no smoothing, no gain. The
// level, on the MultiStream core's 1024-point spectrum of the bus (a 512
// sample hop, 93.75 blocks a second at 48 kHz; 512 complex bins, re/im
// interleaved), is sqrt(3 * sum of re^2 + im^2) / 512 over the bins whose
// label lies in [lo, hi]. The label is the loop's index vector, which its
// modulo schedule rotates wrongly: bin k is labelled k for k < 16 or k % 16 < 8,
// else k + 8 (bins 24..31 count as 32..39, and so on; bins 504..511 in no
// band). Fitted against the recorded blocks (tools/eq_audio.py), not read
// from code: the input is the mid (L + R) / 2 of the stereo music, a periodic
// Hann window, and the core's scale (kFuryAnalyserGain).
#pragma once

#include "fury_logic.h"

#include <complex>

struct IAudioClient;
struct IAudioCaptureClient;

// The analyser's overall gain on FFT(mid x Hann) magnitudes: the game's
// sqrt(3) / 512 times the core's scale, fitted 0.006595 on bands 8..14 of
// the menu theme (RPCS3, the default music volume; the analyser is before
// the music slider). Assumed: the loopback's full scale is the game mixer's.
// The normaliser is scale invariant per band, so this only places the
// levels against its 1e-8 span threshold.
constexpr float kFuryAnalyserGain = 0.006595f;

class FuryAnalyser {
public:
    static constexpr int kN = 1024, kHop = 512;
    FuryAnalyser();
    void reset();   // silence: the ring and the block 0
    // Stereo frames at 48 kHz (L, R interleaved): a block every 512.
    // Returns the number of blocks completed.
    int feed(const float* lr, size_t frames);
    // The last block's 16 levels (the records' +0), 0 before the first.
    const float* block() const { return block_; }
    long long blocks() const { return blocks_; }
private:
    void analyse();
    float ring_[kN]{};
    unsigned pos_ = 0, since_ = 0;
    long long blocks_ = 0;
    float block_[16]{};
    float win_[kN];
    std::complex<float> tw_[kN / 2];
    unsigned short rev_[kN];
    signed char band_[kN / 2];   // the band bin k counts in, -1 for none
};

// The PC path without WASAPI (LoopbackBands and fury_logic --audio): any
// channel count and rate in, the analyser at 48 kHz, the normaliser once per
// frame on the last block, as the game's sound update does.
class FuryPcMusic {
public:
    void reset();
    // Interleaved float frames; channels 0 and 1 are taken (front L / R; a
    // mono stream is doubled). Rates other than 48 kHz are resampled
    // linearly (an approximation; the game's input is 48 kHz).
    void push(const float* x, size_t frames, unsigned channels, unsigned rate);
    void silence() { an_.reset(); }
    // The sound update with the frame's dt: the 16 bands (s+0x24).
    void bands(float dt, float out[16]);
    // Not the game's (the user, 11-28): the response of bands 10..12 (the
    // pulse and the glow), out = band ^ e. 1 = the game's. Dense music holds
    // those bands high where the menu theme's are sparse; e > 1 lowers the
    // middle and keeps a full hit full.
    void set_response(float e) { response_ = e > 0.0f ? e : 1.0f; }
    const FuryAnalyser& analyser() const { return an_; }
private:
    float response_ = 1.0f;
    FuryAnalyser an_;
    FuryBandNormaliser norm_;
    double phase_ = 0;          // resampler: input position of the next output sample
    float prev_[2]{};           // resampler: the last input frame of the previous push
    unsigned rate_ = 0;
};

class LoopbackBands {
public:
    ~LoopbackBands() { stop(); }
    bool start();   // COM must be initialised on this thread
    void stop();
    bool running() const { return capture_ != nullptr; }
    // Drains what was captured since the last call, then the sound update
    // with the frame's dt (silence when nothing plays).
    void bands(float dt, float out[16]);
    void set_response(float e) { music_.set_response(e); }

private:
    IAudioClient* client_ = nullptr;
    IAudioCaptureClient* capture_ = nullptr;
    unsigned rate_ = 48000, channels_ = 2;
    bool is_float_ = true;
    unsigned bits_ = 32;
    unsigned long long last_data_ = 0;
    FuryPcMusic music_;
};
