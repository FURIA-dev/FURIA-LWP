// macOS system audio capture for [music] source=pc ("Mac audio"):
// Core Audio Process Tap (macOS 14.2+, AudioHardwareCreateProcessTap) feeding
// stereo PCM into a wait-free ring buffer, drained on the render thread into
// FuryPcMusic (src/music.h: exact same FFT analyser, normaliser and
// pc_response curve as Windows WASAPI loopback).
//
// Only captures audio while enabled and running; produces silence when stopped
// or after 150 ms without incoming audio packets.
#pragma once

#include "music.h"

#include <atomic>
#include <cstdint>
#include <string>

class MacAudioCapture {
public:
    MacAudioCapture();
    ~MacAudioCapture();

    // True when running on macOS 14.2+ (Core Audio Process Tap available).
    static bool supported();

    bool start(std::string& err);
    void stop();
    bool running() const { return running_.load(std::memory_order_acquire); }

    void reset();
    void set_response(float e) { music_.set_response(e); }

    // Drains captured PCM from the wait-free ring buffer and computes the 16
    // normalised equaliser bands for this frame's dt.
    void bands(float dt, float out[16]);

    // Called from CoreAudio's real-time IO proc (wait-free, zero allocation).
    void push_rt_interleaved(const float* samples, uint32_t frames, uint32_t channels, uint32_t rate);
    void push_rt_planar(const float* left, const float* right, uint32_t frames, uint32_t rate);

private:
    static constexpr uint32_t kRingFrames = 16384;   // power of 2 (~340 ms at 48 kHz)
    float ring_[kRingFrames * 2]{};
    std::atomic<uint32_t> write_pos_{ 0 };
    std::atomic<uint32_t> read_pos_{ 0 };
    std::atomic<uint32_t> sample_rate_{ 48000 };
    std::atomic<int64_t> last_audio_ns_{ 0 };
    std::atomic<bool> running_{ false };

    uint32_t tap_id_ = 0;
    uint32_t agg_id_ = 0;
    void* io_proc_id_ = nullptr;   // AudioDeviceIOProcID

    FuryPcMusic music_;
};
