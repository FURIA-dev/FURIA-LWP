#import "furia_audio.h"

#import <CoreAudio/AudioHardware.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <Foundation/Foundation.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

int64_t steady_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

OSStatus tap_io_proc(AudioObjectID /*device*/,
                     const AudioTimeStamp* /*now*/,
                     const AudioBufferList* in_data,
                     const AudioTimeStamp* /*in_time*/,
                     AudioBufferList* /*out_data*/,
                     const AudioTimeStamp* /*out_time*/,
                     void* client_data)
{
    auto* cap = static_cast<MacAudioCapture*>(client_data);
    if (!cap || !in_data || in_data->mNumberBuffers == 0) return noErr;

    const AudioBuffer& b0 = in_data->mBuffers[0];
    if (!b0.mData || b0.mDataByteSize == 0) return noErr;

    const uint32_t rate = 0;   // keep stream's configured rate (stored on start)
    if (in_data->mNumberBuffers == 1) {
        const uint32_t ch = b0.mNumberChannels > 0 ? b0.mNumberChannels : 1;
        const uint32_t frames = b0.mDataByteSize / (uint32_t)(sizeof(float) * ch);
        cap->push_rt_interleaved(static_cast<const float*>(b0.mData), frames, ch, rate);
    } else {
        const AudioBuffer& b1 = in_data->mBuffers[1];
        const uint32_t frames = b0.mDataByteSize / (uint32_t)sizeof(float);
        const float* left = static_cast<const float*>(b0.mData);
        const float* right = (b1.mData && b1.mDataByteSize >= b0.mDataByteSize)
                                 ? static_cast<const float*>(b1.mData)
                                 : left;
        cap->push_rt_planar(left, right, frames, rate);
    }
    return noErr;
}

}   // namespace

MacAudioCapture::MacAudioCapture() = default;

MacAudioCapture::~MacAudioCapture() { stop(); }

bool MacAudioCapture::supported()
{
    if (@available(macOS 14.2, *)) return true;
    return false;
}

bool MacAudioCapture::start(std::string& err)
{
    stop();
    if (@available(macOS 14.2, *)) {
        @autoreleasepool {
            CATapDescription* desc = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:@[]];
            if (!desc) { err = "cannot allocate CATapDescription"; return false; }
            NSUUID* uuid = [NSUUID UUID];
            desc.UUID = uuid;
            desc.name = @"FURIA-LWP Audio Tap";
            desc.muteBehavior = CATapUnmuted;
            desc.privateTap = YES;

            AudioObjectID tap_id = kAudioObjectUnknown;
            OSStatus st = AudioHardwareCreateProcessTap(desc, &tap_id);
            if (st != noErr || tap_id == kAudioObjectUnknown) {
                err = "AudioHardwareCreateProcessTap failed (" + std::to_string((int)st) +
                      "; grant System Audio Recording permission if prompted)";
                return false;
            }
            tap_id_ = tap_id;

            // Query tap stream format for its sample rate.
            AudioStreamBasicDescription asbd{};
            UInt32 asbd_size = sizeof(asbd);
            AudioObjectPropertyAddress fmt_addr = {
                kAudioTapPropertyFormat,
                kAudioObjectPropertyScopeGlobal,
                0 /* kAudioObjectPropertyElementMain (macOS 12+) / Master */
            };
            uint32_t rate = 48000;
            if (AudioObjectGetPropertyData(tap_id, &fmt_addr, 0, nullptr, &asbd_size, &asbd) == noErr &&
                asbd.mSampleRate >= 8000.0 && asbd.mSampleRate <= 384000.0) {
                rate = (uint32_t)(asbd.mSampleRate + 0.5);
            }
            sample_rate_.store(rate, std::memory_order_relaxed);

            NSString* tap_uid = uuid.UUIDString;
            NSString* agg_uid = [NSString stringWithFormat:@"dev.furia.lwp.tap.%@", [NSUUID UUID].UUIDString];
            NSDictionary* tap_entry = @{
                @(kAudioSubTapUIDKey): tap_uid,
                @(kAudioSubTapDriftCompensationKey): @YES,
            };
            NSDictionary* agg_desc = @{
                @(kAudioAggregateDeviceNameKey): @"FURIA-LWP Tap Device",
                @(kAudioAggregateDeviceUIDKey): agg_uid,
                @(kAudioAggregateDeviceIsPrivateKey): @YES,
                @(kAudioAggregateDeviceIsStackedKey): @NO,
                @(kAudioAggregateDeviceTapAutoStartKey): @YES,
                @(kAudioAggregateDeviceTapListKey): @[ tap_entry ],
            };

            AudioObjectID agg_id = kAudioObjectUnknown;
            st = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)agg_desc, &agg_id);
            if (st != noErr || agg_id == kAudioObjectUnknown) {
                err = "AudioHardwareCreateAggregateDevice failed (" + std::to_string((int)st) + ")";
                stop();
                return false;
            }
            agg_id_ = agg_id;

            // Re-check aggregate nominal sample rate if available.
            Float64 nom_rate = 0.0;
            UInt32 nom_size = sizeof(nom_rate);
            AudioObjectPropertyAddress rate_addr = {
                kAudioDevicePropertyNominalSampleRate,
                kAudioObjectPropertyScopeGlobal,
                0 /* kAudioObjectPropertyElementMain (macOS 12+) / Master */
            };
            if (AudioObjectGetPropertyData(agg_id, &rate_addr, 0, nullptr, &nom_size, &nom_rate) == noErr &&
                nom_rate >= 8000.0 && nom_rate <= 384000.0) {
                sample_rate_.store((uint32_t)(nom_rate + 0.5), std::memory_order_relaxed);
            }

            AudioDeviceIOProcID proc_id = nullptr;
            st = AudioDeviceCreateIOProcID(agg_id, tap_io_proc, this, &proc_id);
            if (st != noErr || !proc_id) {
                err = "AudioDeviceCreateIOProcID failed (" + std::to_string((int)st) + ")";
                stop();
                return false;
            }
            io_proc_id_ = reinterpret_cast<void*>(proc_id);

            write_pos_.store(0, std::memory_order_relaxed);
            read_pos_.store(0, std::memory_order_relaxed);
            last_audio_ns_.store(0, std::memory_order_relaxed);
            music_.reset();

            st = AudioDeviceStart(agg_id, proc_id);
            if (st != noErr) {
                err = "AudioDeviceStart failed (" + std::to_string((int)st) + ")";
                stop();
                return false;
            }
            running_.store(true, std::memory_order_release);
            return true;
        }
    }
    err = "Mac audio capture requires macOS 14.2 or newer";
    return false;
}

void MacAudioCapture::stop()
{
    running_.store(false, std::memory_order_release);
    if (agg_id_ != kAudioObjectUnknown && io_proc_id_) {
        AudioDeviceStop(agg_id_, reinterpret_cast<AudioDeviceIOProcID>(io_proc_id_));
        AudioDeviceDestroyIOProcID(agg_id_, reinterpret_cast<AudioDeviceIOProcID>(io_proc_id_));
        io_proc_id_ = nullptr;
    }
    if (agg_id_ != kAudioObjectUnknown) {
        AudioHardwareDestroyAggregateDevice(agg_id_);
        agg_id_ = kAudioObjectUnknown;
    }
    if (tap_id_ != kAudioObjectUnknown) {
        if (@available(macOS 14.2, *)) AudioHardwareDestroyProcessTap(tap_id_);
        tap_id_ = kAudioObjectUnknown;
    }
}

void MacAudioCapture::reset()
{
    read_pos_.store(write_pos_.load(std::memory_order_acquire), std::memory_order_release);
    last_audio_ns_.store(0, std::memory_order_relaxed);
    music_.reset();
}

void MacAudioCapture::push_rt_interleaved(const float* samples, uint32_t frames, uint32_t channels, uint32_t rate)
{
    if (!samples || frames == 0 || channels == 0) return;
    if (rate >= 8000 && rate <= 384000) sample_rate_.store(rate, std::memory_order_relaxed);
    uint32_t w = write_pos_.load(std::memory_order_relaxed);
    const uint32_t r = read_pos_.load(std::memory_order_acquire);
    const uint32_t avail = kRingFrames - (w - r);
    const uint32_t n = frames < avail ? frames : avail;
    bool nonzero = false;
    for (uint32_t i = 0; i < n; i++) {
        float l = samples[i * channels];
        float ri = channels > 1 ? samples[i * channels + 1] : l;
        if (!std::isfinite(l)) l = 0.0f;
        if (!std::isfinite(ri)) ri = 0.0f;
        const uint32_t idx = (w & (kRingFrames - 1)) * 2;
        ring_[idx] = l;
        ring_[idx + 1] = ri;
        if (l != 0.0f || ri != 0.0f) nonzero = true;
        w++;
    }
    write_pos_.store(w, std::memory_order_release);
    if (nonzero) last_audio_ns_.store(steady_ns(), std::memory_order_relaxed);
}

void MacAudioCapture::push_rt_planar(const float* left, const float* right, uint32_t frames, uint32_t rate)
{
    if (!left || frames == 0) return;
    if (!right) right = left;
    if (rate >= 8000 && rate <= 384000) sample_rate_.store(rate, std::memory_order_relaxed);
    uint32_t w = write_pos_.load(std::memory_order_relaxed);
    const uint32_t r = read_pos_.load(std::memory_order_acquire);
    const uint32_t avail = kRingFrames - (w - r);
    const uint32_t n = frames < avail ? frames : avail;
    bool nonzero = false;
    for (uint32_t i = 0; i < n; i++) {
        float l = left[i], ri = right[i];
        if (!std::isfinite(l)) l = 0.0f;
        if (!std::isfinite(ri)) ri = 0.0f;
        const uint32_t idx = (w & (kRingFrames - 1)) * 2;
        ring_[idx] = l;
        ring_[idx + 1] = ri;
        if (l != 0.0f || ri != 0.0f) nonzero = true;
        w++;
    }
    write_pos_.store(w, std::memory_order_release);
    if (nonzero) last_audio_ns_.store(steady_ns(), std::memory_order_relaxed);
}

void MacAudioCapture::bands(float dt, float out[16])
{
    if (running_.load(std::memory_order_acquire)) {
        uint32_t r = read_pos_.load(std::memory_order_relaxed);
        const uint32_t w = write_pos_.load(std::memory_order_acquire);
        const uint32_t avail = w - r;
        if (avail > 0) {
            const uint32_t rate = sample_rate_.load(std::memory_order_relaxed);
            float tmp[2 * 512];
            uint32_t left = avail;
            while (left > 0) {
                const uint32_t chunk = left < 512 ? left : 512;
                for (uint32_t i = 0; i < chunk; i++) {
                    const uint32_t idx = ((r + i) & (kRingFrames - 1)) * 2;
                    tmp[2 * i] = ring_[idx];
                    tmp[2 * i + 1] = ring_[idx + 1];
                }
                music_.push(tmp, chunk, 2, rate);
                r += chunk;
                left -= chunk;
            }
            read_pos_.store(r, std::memory_order_release);
        }
        const int64_t last = last_audio_ns_.load(std::memory_order_relaxed);
        if (last == 0 || steady_ns() - last > 150000000LL) music_.silence();
    } else {
        music_.silence();
    }
    music_.bands(dt, out);
}
