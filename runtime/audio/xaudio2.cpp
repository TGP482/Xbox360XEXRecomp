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
#include <array>
#include <atomic>
#include <chrono>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/log.h"

using Microsoft::WRL::ComPtr;

namespace audio {

namespace {

constexpr uint32_t kRing = 16;
constexpr uint32_t kMaxFrames = 1024;
constexpr uint32_t kQueueMin = 3;  // buffers of the mix kept queued, XAudio2 takes two at a time
constexpr uint32_t kQueueMax = 10;
constexpr auto kSettle = std::chrono::minutes(2);

using Clock = std::chrono::steady_clock;

using Slot = std::array<float, kMaxFrames * kChannels>;

struct Device {
    ComPtr<IXAudio2> x2;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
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
constexpr float kCentreFold = 0.7071f;
constexpr float kBackFold = 0.7071f;
constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
// the speaker of each master channel, in its order
constexpr DWORD kSourceSpeaker[kChannels] = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER,
                                             SPEAKER_LOW_FREQUENCY, SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT};

WAVEFORMATEXTENSIBLE FloatFormat(uint32_t channels) {
    static const DWORD kMasks[] = {0, SPEAKER_FRONT_CENTER, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT, 0, 0, 0,
                                   SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER |
                                       SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT};
    WAVEFORMATEXTENSIBLE f{};
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = WORD(channels);
    f.Format.nSamplesPerSec = kOutputRate;
    f.Format.wBitsPerSample = 32;
    f.Format.nBlockAlign = WORD(channels * 4);
    f.Format.nAvgBytesPerSec = kOutputRate * channels * 4;
    f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f.Samples.wValidBitsPerSample = 32;
    f.dwChannelMask = channels < std::size(kMasks) ? kMasks[channels] : 0;
    f.SubFormat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};  // IEEE float
    return f;
}

// the master's speakers have a centre, a sub and a back or side pair
bool HasSurround(DWORD mask) {
    bool back = (mask & kBack) == kBack;
    bool side = (mask & kSide) == kSide;
    return (mask & kFront) == kFront && (back || side);
}

// output index of a speaker in a channel mask, outputs follow the mask's bit order
int OutputOf(DWORD mask, DWORD speaker) {
    if (!(mask & speaker)) return -1;
    DWORD below = mask & (speaker - 1);
    int index = 0;
    for (; below; below &= below - 1) index++;
    return index;
}

// every master channel on its own speaker. A 5.1 signal's back pair is the side pair of a 7.1 layout
std::vector<float> SurroundMatrix(DWORD mask, uint32_t outputs) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool side = (mask & kSide) == kSide;
    for (uint32_t s = 0; s < kChannels; s++) {
        DWORD speaker = kSourceSpeaker[s];
        if (side && speaker == SPEAKER_BACK_LEFT) speaker = SPEAKER_SIDE_LEFT;
        if (side && speaker == SPEAKER_BACK_RIGHT) speaker = SPEAKER_SIDE_RIGHT;
        int o = OutputOf(mask, speaker);
        if (o >= 0) m[o * kChannels + s] = 1.0f;
    }
    return m;
}

// L = FL + kCentreFold C + kBackFold BL and R = FR + kCentreFold C + kBackFold BR without the sub, on the first two
// outputs. Mono, or a mono device, hears the average of the two, as the console's mono downmix.
std::vector<float> FoldToStereo(uint32_t outputs, bool mono) {
    static const float kLeft[kChannels] = {1, 0, kCentreFold, 0, kBackFold, 0};
    static const float kRight[kChannels] = {0, 1, kCentreFold, 0, 0, kBackFold};
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool average = mono || outputs == 1;
    for (uint32_t s = 0; s < kChannels; s++) {
        float left = kLeft[s];
        float right = kRight[s];
        if (average) {
            left = (kLeft[s] + kRight[s]) * 0.5f;
            right = left;
        }
        m[s] = left;
        if (outputs > 1) m[kChannels + s] = right;
    }
    return m;
}

void ApplyMatrix(Device& d) {
    XAUDIO2_VOICE_DETAILS details{};
    d.master->GetVoiceDetails(&details);
    uint32_t outputs = details.InputChannels;
    DWORD mask = 0;
    d.master->GetChannelMask(&mask);
    // a stereo device that names no speakers is the front pair
    if (!mask && outputs == 2) mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    uint32_t mode = g_mode;
    bool mono = mode == kOutputMono;
    bool surround = mode == kOutputSurround || (mode == kOutputAuto && HasSurround(mask));
    // a 5.1 mix on a device without 5.1 speakers is folded to stereo
    bool own_speakers = surround && HasSurround(mask);
    std::vector<float> m = own_speakers ? SurroundMatrix(mask, outputs) : FoldToStereo(outputs, mono);
    d.voice->SetOutputMatrix(d.master, kChannels, outputs, m.data());
    const char* name = surround ? "5.1" : "stereo";
    LOGR("audio: %s output, %u device channels", mono ? "mono" : name, outputs);
}

// the next ring slot, the audio output setting applied first
float* NextSlot(Device& d) {
    if (g_mode_changed.exchange(false)) ApplyMatrix(d);
    float* slot = d.ring[d.next].data();
    d.next = (d.next + 1) % kRing;
    return slot;
}

void Queue(Device& d, const float* slot, uint32_t frames) {
    XAUDIO2_BUFFER b{};
    b.AudioBytes = frames * kChannels * sizeof(float);
    b.pAudioData = reinterpret_cast<const BYTE*>(slot);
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
    WAVEFORMATEXTENSIBLE f = FloatFormat(kChannels);
    if (FAILED(XAudio2Create(&d->x2, 0, XAUDIO2_DEFAULT_PROCESSOR)) || FAILED(d->x2->CreateMasteringVoice(&d->master)) ||
        FAILED(d->x2->CreateSourceVoice(&d->voice, &f.Format)) || FAILED(d->voice->Start())) {
        LOGE("audio: the host audio device could not be opened, the game runs silent");
        return false;
    }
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
    if (!g_device || frames > kMaxFrames) return;
    float* slot = NextSlot(*g_device);
    // the console clips each channel here, Windows would turn a loud mix down instead
    for (uint32_t i = 0; i < frames * kChannels; i++) slot[i] = std::clamp(samples[i], -1.0f, 1.0f);
    Queue(*g_device, slot, frames);
}

void SubmitStereo(const float* samples, uint32_t frames) {
    std::lock_guard lock(g_lock);
    if (!g_device || frames > kMaxFrames) return;
    float* slot = NextSlot(*g_device);
    std::fill(slot, slot + frames * kChannels, 0.0f);
    for (uint32_t i = 0; i < frames; i++) {
        slot[i * kChannels] = samples[i * 2];
        slot[i * kChannels + 1] = samples[i * 2 + 1];
    }
    Queue(*g_device, slot, frames);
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
