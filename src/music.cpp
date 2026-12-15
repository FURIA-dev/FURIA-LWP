#include "music.h"

#ifdef _WIN32
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#endif

#include <cmath>
#include <vector>

// ---- the game's analyser (music.h) ------------------------------------------
// The 16 band records SoundSystem's init writes (+4 first bin, +8 last bin;
// recorded from RPCS3, capture/eq/run2 snaps.bin).
static const int kBandLo[16] = { 0, 1, 2, 3, 6, 12, 21, 33, 50, 71, 97, 129, 168, 214, 267, 329 };
static const int kBandHi[16] = { 0, 1, 2, 5, 11, 20, 32, 49, 70, 96, 128, 167, 213, 266, 328, 511 };

FuryAnalyser::FuryAnalyser()
{
    const double pi = 3.14159265358979323846;
    for (int i = 0; i < kN; i++) {
        win_[i] = (float)(0.5 - 0.5 * cos(2.0 * pi * i / kN));   // periodic Hann
        unsigned r = 0;
        for (int b = 0; b < 10; b++) r |= ((unsigned)i >> b & 1u) << (9 - b);
        rev_[i] = (unsigned short)r;
    }
    for (int i = 0; i < kN / 2; i++) tw_[i] = std::complex<float>((float)cos(-2.0 * pi * i / kN), (float)sin(-2.0 * pi * i / kN));
    // The level loop's labels (mstream_dsp_multi_compressor LS 0x418..0x57C).
    for (int k = 0; k < kN / 2; k++) {
        const int label = (k < 16 || k % 16 < 8) ? k : k + 8;
        band_[k] = -1;
        for (int b = 0; b < 16; b++)
            if (label >= kBandLo[b] && label <= kBandHi[b]) { band_[k] = (signed char)b; break; }
    }
}

void FuryAnalyser::reset()
{
    for (float& s : ring_) s = 0.0f;
    for (float& b : block_) b = 0.0f;
    pos_ = since_ = 0;
}

int FuryAnalyser::feed(const float* lr, size_t frames)
{
    int done = 0;
    for (size_t f = 0; f < frames; f++) {
        ring_[pos_++ & (kN - 1)] = (lr[2 * f] + lr[2 * f + 1]) * 0.5f;
        if (++since_ == kHop) { since_ = 0; analyse(); done++; }
    }
    return done;
}

void FuryAnalyser::analyse()
{
    // Iterative radix 2 over the last 1024 samples, oldest first.
    std::complex<float> x[kN];
    for (int i = 0; i < kN; i++) x[rev_[i]] = ring_[(pos_ + i) & (kN - 1)] * win_[i];
    for (int len = 2, step = kN / 2; len <= kN; len <<= 1, step >>= 1)
        for (int i = 0; i < kN; i += len)
            for (int k = 0; k < len / 2; k++) {
                const std::complex<float> u = x[i + k], v = x[i + k + len / 2] * tw_[k * step];
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
            }
    double p[16] = {};
    for (int k = 0; k < kN / 2; k++)
        if (band_[k] >= 0) p[band_[k]] += (double)x[k].real() * x[k].real() + (double)x[k].imag() * x[k].imag();
    for (int b = 0; b < 16; b++) block_[b] = (float)(sqrt(p[b]) * kFuryAnalyserGain);
    blocks_++;
}

// ---- the PC path ---------------------------------------------------------------
void FuryPcMusic::reset()
{
    an_.reset();
    norm_.reset();
    phase_ = 0;
    prev_[0] = prev_[1] = 0.0f;
    rate_ = 0;
}

void FuryPcMusic::bands(float dt, float out[16])
{
    norm_.step(an_.block(), dt, out);
    if (response_ != 1.0f)
        for (int b = 10; b <= 12; b++)
            if (out[b] > 0.0f && out[b] < 1.0f) out[b] = powf(out[b], response_);
}

void FuryPcMusic::push(const float* x, size_t frames, unsigned channels, unsigned rate)
{
    if (!frames || !channels || !rate) return;
    auto at = [&](size_t f, int c) { return x[f * channels + (channels > 1 ? c : 0)]; };
    if (rate == 48000) {
        float buf[2 * 256];
        for (size_t f = 0; f < frames;) {
            const size_t n = frames - f < 256 ? frames - f : 256;
            for (size_t i = 0; i < n; i++) { buf[2 * i] = at(f + i, 0); buf[2 * i + 1] = at(f + i, 1); }
            an_.feed(buf, n);
            f += n;
        }
        return;
    }
    // Linear interpolation to 48 kHz; prev_ is input sample -1 of this push.
    if (rate != rate_) { rate_ = rate; phase_ = 0; prev_[0] = prev_[1] = 0.0f; }
    const double step = (double)rate / 48000.0;
    std::vector<float> out;
    out.reserve((size_t)(frames / step) * 2 + 4);
    while (phase_ < (double)frames - 1.0) {
        const double i0 = floor(phase_);
        const float a = (float)(phase_ - i0);
        for (int c = 0; c < 2; c++) {
            const float s0 = i0 < 0 ? prev_[c] : at((size_t)i0, c), s1 = at((size_t)(i0 + 1), c);
            out.push_back(s0 + (s1 - s0) * a);
        }
        phase_ += step;
    }
    phase_ -= (double)frames;
    prev_[0] = at(frames - 1, 0); prev_[1] = at(frames - 1, 1);
    an_.feed(out.data(), out.size() / 2);
}

#ifdef _WIN32
// ---- WASAPI loopback -------------------------------------------------------------
static const CLSID kEnumerator = __uuidof(MMDeviceEnumerator);
static const IID kIEnumerator = __uuidof(IMMDeviceEnumerator);
static const IID kIClient = __uuidof(IAudioClient);
static const IID kICapture = __uuidof(IAudioCaptureClient);

bool LoopbackBands::start()
{
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    WAVEFORMATEX* wf = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(kEnumerator, nullptr, CLSCTX_ALL, kIEnumerator, (void**)&en)) &&
              SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
              SUCCEEDED(dev->Activate(kIClient, CLSCTX_ALL, nullptr, (void**)&client_)) &&
              SUCCEEDED(client_->GetMixFormat(&wf)) &&
              SUCCEEDED(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                            2000000 /* 200 ms */, 0, wf, nullptr)) &&
              SUCCEEDED(client_->GetService(kICapture, (void**)&capture_)) &&
              SUCCEEDED(client_->Start());
    if (ok) {
        rate_ = wf->nSamplesPerSec; channels_ = wf->nChannels; bits_ = wf->wBitsPerSample;
        is_float_ = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||   // a KSDATAFORMAT subtype's Data1 is its tag
                    (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                     ((WAVEFORMATEXTENSIBLE*)wf)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT);
        ok = (is_float_ && bits_ == 32) || (!is_float_ && bits_ == 16);
    }
    if (wf) CoTaskMemFree(wf);
    if (dev) dev->Release();
    if (en) en->Release();
    if (!ok) stop();
    else music_.reset();
    return ok;
}

void LoopbackBands::stop()
{
    if (client_) client_->Stop();
    if (capture_) { capture_->Release(); capture_ = nullptr; }
    if (client_) { client_->Release(); client_ = nullptr; }
}

void LoopbackBands::bands(float dt, float out[16])
{
    if (capture_) {
        std::vector<float> conv;
        UINT32 n = 0;
        while (SUCCEEDED(capture_->GetNextPacketSize(&n)) && n) {
            BYTE* data; UINT32 frames; DWORD flags;
            if (FAILED(capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            const size_t count = (size_t)frames * channels_;
            conv.assign(count, 0.0f);
            if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
                for (size_t i = 0; i < count; i++)
                    conv[i] = is_float_ ? ((const float*)data)[i] : ((const short*)data)[i] / 32768.0f;
            music_.push(conv.data(), frames, channels_, rate_);
            capture_->ReleaseBuffer(frames);
            last_data_ = GetTickCount64();
        }
        // Loopback delivers nothing while nothing plays: the game's silence
        // is blocks of 0.
        if (GetTickCount64() - last_data_ > 100) music_.silence();
    }
    else music_.silence();
    music_.bands(dt, out);
}
#endif
