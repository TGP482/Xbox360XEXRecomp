#pragma once
#include <cstdint>

// What a title or its port puts among the GPU's commands itself, past the library's calls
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

// n values for RenderHooks::Command, reached in order with dev's draws; a command buffer records them like the draws
void Post(uint32_t dev, uint32_t id, const float* p = nullptr, uint32_t n = 0);

// bytes of guest memory moved once the GPU ran dev's commands so far: for a title that copies memory with draws whose
// shader writes it, which the host would have to wait for its GPU to read back
void MoveBytes(uint32_t dev, uint32_t to, uint32_t from, uint32_t bytes);

}  // namespace d3d
