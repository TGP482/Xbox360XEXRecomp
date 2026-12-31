#pragma once
// Memory exports: guest memory a shader writes and the title's CPU reads. A renderer keeps a stream's elements as four
// floats each in a buffer of its own, which goes to guest memory in the stream's format once the title reads it
#include <cstddef>
#include <cstdint>

#include "gpu/state.h"

namespace gpu {

struct ExportStream {
    uint32_t base = 0;    // physical address
    uint32_t count = 0;   // elements, 0 for no stream
    uint32_t bytes = 0;   // of an element in guest memory
    uint32_t format = 0;  // xenos::TexFormat
    uint32_t number = 0;  // 0 unorm, 1 snorm, 2 uint, 3 sint
    uint32_t flip = 0;    // xor of a byte's address, the stream's endian swap
    bool swap = false;    // red and blue

    size_t Bytes() const { return size_t(count) * 16; }
};

constexpr int kExportUnwritten = 0xFF;  // every byte of an element no shader wrote

// where the draw's exports go; no count when it has none or the stream is not one the SDK packs
ExportStream FindExportStream(const State& s);
// the written elements into guest memory; how many
uint32_t PackExports(const ExportStream& e, const uint8_t* elements);

}  // namespace gpu
