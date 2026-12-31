// the achievement popup's sound, made here from sine waves and noise
#include "app/achievement_sound.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

namespace app {

namespace {

constexpr uint32_t kRate = 48000;
constexpr uint32_t kFrames = kRate * 13 / 10;
constexpr float kPi = std::numbers::pi_v<float>;
using Samples = std::vector<float>;

// a round tap whose pitch drops into place
void AddTap(Samples& out, float at, float level, float hz, float decay, float bend) {
    float phase = 0;
    size_t start = size_t(at * kRate);
    size_t end = std::min(out.size(), start + size_t(decay * 9 * kRate));
    for (size_t i = start; i < end; i++) {
        float t = float(i - start) / kRate;
        phase += 2 * kPi * hz * (1 + bend * std::exp(-t / 0.006f)) / kRate;
        float wave = std::sin(phase) * std::exp(-t / decay);
        wave += 0.32f * std::sin(2 * phase) * std::exp(-t / (decay * 0.6f));
        wave += 0.2f * std::sin(3 * phase) * std::exp(-t / (decay * 0.45f));
        wave += 0.35f * std::sin(6 * phase) * std::exp(-t / 0.006f);  // the snap as it hits
        out[i] += level * wave * std::min(t / 0.0004f, 1.0f);
    }
}

// a soft tone that swells in and shimmers, two voices a hair apart
void AddGlow(Samples& out, float at, float level, float hz) {
    for (size_t i = size_t(at * kRate); i < out.size(); i++) {
        float t = float(i) / kRate - at;
        float wave = std::sin(2 * kPi * hz * t) + std::sin(2 * kPi * hz * 1.004f * t);
        out[i] += level * wave * (1 - std::exp(-t / 0.06f)) * std::exp(-t / 0.17f);
    }
}

// second order Butterworth
void Filter(Samples& samples, float hz, bool high) {
    float w = std::tan(kPi * hz / kRate);
    float scale = 1 / (1 + std::numbers::sqrt2_v<float> * w + w * w);
    float b0 = high ? scale : w * w * scale;
    float b1 = high ? -2 * b0 : 2 * b0;
    float a1 = 2 * (w * w - 1) * scale;
    float a2 = (1 - std::numbers::sqrt2_v<float> * w + w * w) * scale;
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (float& s : samples) {
        float y = b0 * (s + x2) + b1 * x1 - a1 * y1 - a2 * y2;
        x2 = std::exchange(x1, s);
        y2 = std::exchange(y1, y);
        s = y;
    }
}

void AddEcho(Samples& out, const Samples& dry, size_t delay, float level) {
    for (size_t i = delay; i < out.size(); i++) out[i] += level * dry[i - delay];
}

// one ear of a small room: a few early echoes, then a thousand scattered ones that darken as they fade
Samples Room(const Samples& dry, std::minstd_rand& random, const float (&early)[4]) {
    constexpr uint32_t kSpacing = 24;  // samples between the scattered ones
    Samples bright(kFrames), dark(kFrames);
    for (uint32_t at = kRate / 80; at < kRate * 6 / 10; at += kSpacing) {
        size_t delay = at + random() / 7 % kSpacing;
        float t = float(delay) / kRate;
        float level = (random() / 7 % 2 ? 1.0f : -1.0f) * std::min((t - 0.012f) / 0.02f, 1.0f) * 0.06f;
        AddEcho(bright, dry, delay, level * std::exp(-t / 0.08f));
        AddEcho(dark, dry, delay, level * std::exp(-t / 0.15f));
    }
    Filter(bright, 9000, false);
    Filter(dark, 2200, false);
    for (size_t i = 0; i < kFrames; i++) bright[i] += dark[i];
    Filter(bright, 350, true);
    float level = 0.12f;
    for (float at : early) {
        AddEcho(bright, dry, size_t(at * kRate), level);
        level *= 0.75f;
    }
    return bright;
}

// a whole .wav file, 16 bit stereo
std::vector<uint8_t> MakeSound() {
    Samples dry(kFrames);
    // B, then F sharp a fifth above
    AddTap(dry, 0, 0.55f, 494, 0.03f, 0.35f);
    AddTap(dry, 0.085f, 0.95f, 740, 0.1f, 0.22f);

    std::minstd_rand random(12);  // a pattern of echoes that keeps the notes clear
    Samples ears[] = {Room(dry, random, {0.011f, 0.019f, 0.031f, 0.043f}),
                      Room(dry, random, {0.013f, 0.023f, 0.029f, 0.047f})};
    // octaves of the second note, tuned slightly apart in each ear so they sound wide
    for (float hz : {1480.0f, 2960.0f}) {
        AddGlow(ears[0], 0.085f, 500 / hz, hz * 0.998f);
        AddGlow(ears[1], 0.085f, 500 / hz, hz * 1.002f);
    }

    float peak = 0;
    for (Samples& ear : ears) {
        for (size_t i = 0; i < kFrames; i++) ear[i] += dry[i];
        Filter(ear, 150, true);
        for (float s : ear) peak = std::max(peak, std::abs(s));
    }

    constexpr uint32_t kBytes = kFrames * 4;
    const uint32_t header[] = {0x46464952, 36 + kBytes, 0x45564157, 0x20746D66, 16, 1 | 2 << 16,  // RIFF, WAVE, fmt
                               kRate, kRate * 4, 4 | 16 << 16, 0x61746164, kBytes};              // data
    std::vector<uint8_t> file(sizeof(header) + kBytes);
    std::memcpy(file.data(), header, sizeof(header));
    int16_t* out = reinterpret_cast<int16_t*>(file.data() + sizeof(header));
    for (size_t i = 0; i < kFrames; i++) {
        float fade = std::min(float(kFrames - i) / (kRate * 0.08f), 1.0f);
        for (const Samples& ear : ears) *out++ = int16_t(ear[i] / peak * fade * 4000);
    }
    return file;
}

}  // namespace

void PlayAchievementSound() {
    // its own thread, making the sound would hold up the frame
    std::thread([] {
        std::vector<uint8_t> file = MakeSound();
        PlaySoundA(reinterpret_cast<const char*>(file.data()), nullptr, SND_MEMORY | SND_NODEFAULT);
    }).detach();
}

}  // namespace app
