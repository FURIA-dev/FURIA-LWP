// [music] source=pc on the phone: what it is playing, as the 16 bands the game's
// sound system hands BackgroundAnimFury, through the same analyser and normaliser
// as the Windows build's PC audio (src/music.h FuryAnalyser, FuryPcMusic::bands).
//
// Windows feeds the analyser a continuous 48 kHz stereo stream (WASAPI loopback):
// a block every 512 samples, 93.75 a second, the frame taking the last. Android
// has no loopback stream for an app: the Visualizer (AudioCapture.java) hands out
// snapshots of the output mix, 8-bit mono, capture-size samples (1024 at most) at
// its highest rate (20 a second on most devices). Each snapshot is one analyser
// window here: resampled to 48 kHz if it is not, its last 1024 samples as both
// channels, the block of exactly those samples. Between snapshots the frame takes
// the levels linearly between the last two blocks (16 floats: one snapshot
// interval of delay, about the output's own latency), then the normaliser with the
// frame's dt, then [music] pc_response on bands 10..12, as FuryPcMusic::bands.
// No snapshot for 250 ms (capture stopped, nothing playing): blocks of 0, the
// game's silence (LoopbackBands::bands after 100 ms without data).
#pragma once
#include <cstdint>

// A snapshot from the Visualizer's listener thread: `n` unsigned 8-bit samples
// at `rate_mhz` (millihertz, as Visualizer reports), at steady time `now_ns`.
void audio_snapshot(const uint8_t* wave, int n, int rate_mhz, int64_t now_ns);
// Capture started or stopped (AudioCapture.java): stopped, the levels fall to 0.
void audio_capturing(bool on);
// The frame's 16 bands at steady time `now_ns` with the frame's dt; `response`:
// [music] pc_response (1: the game's).
void audio_bands(int64_t now_ns, float dt, float response, float out[16]);
// The normaliser and the levels from silence (the source chosen anew).
void audio_reset();
// Snapshots taken since the start (for the log).
long long audio_snapshots();
