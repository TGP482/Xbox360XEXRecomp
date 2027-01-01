#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace audio {

// a whole .xma file, mono or stereo, as stereo frames at kOutputRate for PlayOver; empty when it is something else
std::vector<float> ReadXma(std::span<const uint8_t> file);

}  // namespace audio
