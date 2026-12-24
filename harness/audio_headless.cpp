// No audio device headless: the engine mixes on the clock into nothing
#include "audio/xaudio2.h"

namespace audio {

bool OpenOutput() { return false; }
uint32_t QueuedBuffers() { return 0; }
void Submit(const float*, uint32_t) {}
void SubmitStereo(const float*, uint32_t) {}

}  // namespace audio
