#pragma once
#include <cstdint>

// Draw state a title puts into the GPU's commands itself, past the library's setters
namespace d3d {

// a part of the GPU state the device keeps a copy of, and the bits its setters mark it changed with
struct StatePart {
    uint32_t at = 0;  // offset of the copy in the device
    uint32_t bytes = 0;
    uint32_t dirty_at = 0;  // offset of the 64 bit word holding the bits
    uint64_t dirty = 0;
};

// the device's draws use data, laid out as the device's copy, until a setter changes the part; the copy stays as it is
void SendState(uint32_t dev, const StatePart& part, const void* data);

}  // namespace d3d
