// the title's gamma ramp as texels of a 256 wide lookup, which the shown frame goes through
#pragma once
#include <array>
#include <cstdint>

namespace gpu {

constexpr uint32_t kGammaEntries = 256;

struct GammaRamp {
    std::array<uint16_t, 4 * kGammaEntries> texels{};  // rgba
    bool changed = false;  // since the renderer last made its texture

    // red, green and blue, each 256 entries
    void Set(const uint16_t* ramp) {
        for (uint32_t i = 0; i < 4 * kGammaEntries; i++) {
            uint32_t channel = i % 4;
            texels[i] = channel < 3 ? ramp[channel * kGammaEntries + i / 4] : 0xFFFF;
        }
        changed = true;
    }
};

}  // namespace gpu
