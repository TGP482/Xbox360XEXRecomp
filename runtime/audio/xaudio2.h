#pragma once
// The host's audio: an XAudio2 voice the engine's mix plays through
#include <atomic>
#include <cstdint>
#include <span>

namespace audio {

constexpr uint32_t kOutputRate = 48000;
// the console's master: front left, front right, centre, sub, back left, back right
constexpr uint32_t kChannels = 6;

// false and silent when no device opens, WaitForRoom takes one that comes later
bool OpenOutput();
// returns once the queue has room for the next frame of the mix, or with no device when that frame is due
void WaitForRoom();
// for the sound capture: buffers left to play as the last one was asked for, and how often there were none
inline std::atomic<uint32_t> g_queued{0};
inline std::atomic<uint32_t> g_starved{0};
// interleaved float frames of kChannels, played as the audio output setting says
void Submit(const float* samples, uint32_t frames);
// stereo float frames on the front pair, for game copies of the XAudio HLE that fold to stereo themselves
void SubmitStereo(const float* samples, uint32_t frames);
// a sound of the host's own on top of the mix, heard while the game loads too: stereo frames the caller keeps, from
// their start again when they still play
void PlayOver(std::span<const float> samples, float volume);

// the audio output setting, any thread; a change applies at the next submit
constexpr uint32_t kOutputAuto = 0;  // every speaker the default device has
constexpr uint32_t kOutputStereo = 1;
constexpr uint32_t kOutputSurround = 2;
constexpr uint32_t kOutputMono = 3;
void SetOutputMode(uint32_t mode);
// the host voice stops, so its queue stops draining and the mixer waits
void SetPaused(bool paused);

}  // namespace audio
