#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "audio/xaudio2.h"

#include <windows.h>
#include <wrl/client.h>
#include <xaudio2.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <iterator>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <utility>
#include <vector>

#include "audio/resampler.h"
#include "audio/sub_filter.h"
#include "core/log.h"

using Microsoft::WRL::ComPtr;

namespace audio {

namespace {

constexpr uint32_t kSub = 3;  // its channel in the mix
constexpr uint32_t kRing = 16;
constexpr uint32_t kMaxPlaces = 4096;  // a device rate further from 48000 Hz than this in shape is left to XAudio2
constexpr uint32_t kMaxFrames = 1024;
constexpr uint32_t kQueueMin = 3;  // buffers of the mix kept queued, XAudio2 takes two at a time
constexpr uint32_t kQueueMax = 10;
constexpr auto kSettle = std::chrono::minutes(2);

using Clock = std::chrono::steady_clock;

using Slot = std::vector<float>;

struct Device {
    ComPtr<IXAudio2> x2;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    std::unique_ptr<Resampler> resampler;  // where the device does not run at the mix's rate
    SubFilter sub{kOutputRate};
    std::vector<Slot> ring = std::vector<Slot>(kRing);
    uint32_t next = 0;
    bool fed = false;
    uint32_t target = kQueueMin;  // buffers kept queued
    uint32_t least = kQueueMin;   // fewest that were left since the target last changed
    Clock::time_point changed = Clock::now();
};

std::mutex g_lock;
Device* g_device = nullptr;
std::atomic<uint32_t> g_mode{kOutputAuto};
std::atomic<bool> g_mode_changed{false};

// the console's stereo downmix: centre and back pair at -3 dB, no sub
constexpr float kFold = 0.7071f;
constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

WAVEFORMATEXTENSIBLE FloatFormat(uint32_t channels, uint32_t rate) {
    static const DWORD kMasks[] = {0, SPEAKER_FRONT_CENTER, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT, 0, 0, 0,
                                   SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER |
                                       SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT};
    WAVEFORMATEXTENSIBLE f{};
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = WORD(channels);
    f.Format.nSamplesPerSec = rate;
    f.Format.wBitsPerSample = 32;
    f.Format.nBlockAlign = WORD(channels * 4);
    f.Format.nAvgBytesPerSec = rate * channels * 4;
    f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f.Samples.wValidBitsPerSample = 32;
    f.dwChannelMask = channels < std::size(kMasks) ? kMasks[channels] : 0;
    f.SubFormat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};  // IEEE float
    return f;
}

// output index of a speaker in a channel mask, outputs follow the mask's bit order
uint32_t OutputOf(DWORD mask, DWORD speaker) { return uint32_t(std::popcount(mask & (speaker - 1))); }

// each master channel on its own speaker, folded into the front pair where the device has none: the centre into both, a
// back into its side. A 5.1 signal's back pair is the side pair of a 7.1 layout, and a sub that is not there stays out
std::vector<float> Matrix(DWORD mask, uint32_t outputs) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    auto set = [&](DWORD speaker, uint32_t channel, float level) {
        m[OutputOf(mask, speaker) * kChannels + channel] = level;
    };
    set(SPEAKER_FRONT_LEFT, 0, 1);
    set(SPEAKER_FRONT_RIGHT, 1, 1);
    if (mask & SPEAKER_FRONT_CENTER) {
        set(SPEAKER_FRONT_CENTER, 2, 1);
    } else {
        set(SPEAKER_FRONT_LEFT, 2, kFold);
        set(SPEAKER_FRONT_RIGHT, 2, kFold);
    }
    if (mask & SPEAKER_LOW_FREQUENCY) set(SPEAKER_LOW_FREQUENCY, 3, 1);
    bool side = (mask & kSide) == kSide;
    bool back = (mask & kBack) == kBack;
    set(side ? SPEAKER_SIDE_LEFT : back ? SPEAKER_BACK_LEFT : SPEAKER_FRONT_LEFT, 4, side || back ? 1 : kFold);
    set(side ? SPEAKER_SIDE_RIGHT : back ? SPEAKER_BACK_RIGHT : SPEAKER_FRONT_RIGHT, 5, side || back ? 1 : kFold);
    return m;
}

void ApplyMatrix(Device& d) {
    XAUDIO2_VOICE_DETAILS details{};
    d.master->GetVoiceDetails(&details);
    uint32_t outputs = details.InputChannels;
    DWORD mask = 0;
    d.master->GetChannelMask(&mask);
    uint32_t mode = g_mode;
    // the front pair is the first two outputs, also where the device names no speakers or more than it has
    bool named = (mask & kFront) == kFront && uint32_t(std::popcount(mask)) <= outputs;
    if (!named || mode == kOutputStereo || mode == kOutputMono) mask = kFront;
    std::vector<float> m = Matrix(mask, std::max(outputs, 2u));
    // mono, or a mono device, hears the average of the pair, as the console's mono downmix
    if (mode == kOutputMono || outputs == 1) {
        for (uint32_t c = 0; c < kChannels; c++) m[c] = m[kChannels + c] = (m[c] + m[kChannels + c]) * 0.5f;
    }
    d.voice->SetOutputMatrix(d.master, kChannels, outputs, m.data());
    LOGR("audio: output mode %u, %u device channels, speakers %X, %u Hz", mode, outputs, uint32_t(mask),
         details.InputSampleRate);
}

// frames of kChannels as the device takes them, the audio output setting applied first
void Queue(Device& d, const float* samples, uint32_t frames) {
    if (g_mode_changed.exchange(false)) ApplyMatrix(d);
    Slot& slot = d.ring[d.next];
    d.next = (d.next + 1) % kRing;
    if (d.resampler) {
        slot.resize(size_t(d.resampler->Most(frames)) * kChannels);
        slot.resize(size_t(d.resampler->Process(samples, frames, slot.data())) * kChannels);
    } else {
        slot.assign(samples, samples + frames * kChannels);
    }
    // the console clips each channel here, Windows would turn a loud mix down instead
    for (float& s : slot) s = std::clamp(s, -1.0f, 1.0f);
    // its 5.1 leaves as Dolby Digital, which takes all but the bass out of the sub
    for (size_t i = kSub; i < slot.size(); i += kChannels) slot[i] = std::clamp(d.sub.Run(slot[i]), -1.0f, 1.0f);
    XAUDIO2_BUFFER b{};
    b.AudioBytes = UINT32(slot.size() * sizeof(float));
    b.pAudioData = reinterpret_cast<const BYTE*>(slot.data());
    d.voice->SubmitSourceBuffer(&b);
    d.fed = true;
}

// a starved voice crackles: one more buffer is queued each time, and what went unused for a while is dropped
void SetTarget(Device& d, uint32_t queued) {
    d.least = std::min(d.least, queued);
    bool starved = d.fed && !queued && d.target < kQueueMax;
    if (!starved && Clock::now() - d.changed < kSettle) return;
    if (starved) {
        d.target++;
        LOGR("audio: output starved, %u buffers stay queued", d.target);
    } else if (d.least) {
        d.target = std::max(kQueueMin, d.target - (d.least - 1));
    }
    d.least = d.target;
    d.changed = Clock::now();
}

}  // namespace

bool OpenOutput() {
    std::lock_guard lock(g_lock);
    if (g_device) return true;
    auto d = std::make_unique<Device>();
    auto silent = [] {
        LOGE("audio: the host audio device could not be opened, the game runs silent");
        return false;
    };
    if (FAILED(XAudio2Create(&d->x2, 0, XAUDIO2_DEFAULT_PROCESSOR)) || FAILED(d->x2->CreateMasteringVoice(&d->master)))
        return silent();
    XAUDIO2_VOICE_DETAILS details{};
    d->master->GetVoiceDetails(&details);
    uint32_t rate = details.InputSampleRate;
    if (rate / std::gcd(rate, kOutputRate) > kMaxPlaces) rate = kOutputRate;
    if (rate != kOutputRate) d->resampler = std::make_unique<Resampler>(kOutputRate, rate, kChannels);
    d->sub = SubFilter(rate);
    // a slot must not move while it plays
    uint32_t most = d->resampler ? d->resampler->Most(kMaxFrames) : kMaxFrames;
    for (Slot& slot : d->ring) slot.reserve(size_t(most) * kChannels);
    WAVEFORMATEXTENSIBLE f = FloatFormat(kChannels, rate);
    if (FAILED(d->x2->CreateSourceVoice(&d->voice, &f.Format)) || FAILED(d->voice->Start())) return silent();
    g_mode_changed = false;
    ApplyMatrix(*d);
    g_device = d.release();
    return true;
}

void WaitForRoom() {
    for (;; std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
        std::lock_guard lock(g_lock);
        if (!g_device) return;
        XAUDIO2_VOICE_STATE st{};
        g_device->voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        SetTarget(*g_device, st.BuffersQueued);
        if (st.BuffersQueued >= g_device->target) continue;
        g_queued = st.BuffersQueued;
        if (g_device->fed && !st.BuffersQueued) g_starved++;
        return;
    }
}

void Submit(const float* samples, uint32_t frames) {
    std::lock_guard lock(g_lock);
    if (g_device && frames <= kMaxFrames) Queue(*g_device, samples, frames);
}

void SubmitStereo(const float* samples, uint32_t frames) {
    std::lock_guard lock(g_lock);
    if (!g_device || frames > kMaxFrames) return;
    std::vector<float> wide(size_t(frames) * kChannels);
    for (uint32_t i = 0; i < frames; i++) std::copy_n(samples + i * 2, 2, &wide[i * kChannels]);
    Queue(*g_device, wide.data(), frames);
}

void SetOutputMode(uint32_t mode) {
    if (g_mode.exchange(mode) != mode) g_mode_changed = true;
}

void SetPaused(bool paused) {
    std::lock_guard lock(g_lock);
    if (!g_device) return;
    if (paused) g_device->voice->Stop();
    else g_device->voice->Start();
}

}  // namespace audio
