#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "gpu/shaders.h"

// The shaders and recipes built into the executable: generated\<game>\shader_cache.cpp, written by xex_shaders
namespace gpu {

// one shader in a cache, its code follows
struct ShaderRecord {
    uint64_t key;
    uint64_t check;
    uint32_t size;
    uint32_t sum;  // low half of Hash64 over the code
};

struct EmbeddedData {
    const uint64_t* data = nullptr;  // packed
    size_t packed = 0;
    size_t size = 0;
};

struct Embedded {
    EmbeddedData shaders[kShaderTargets];  // ShaderRecords
    EmbeddedData recipes;    // config\pipelines.txt
    EmbeddedData microcode;  // the shaders the title compiles itself, as cache\microcode_all.bin holds them
    std::vector<const char*> files;  // config's shader_files
    bool xex = false;                // the xex holds shaders too
    bool half_pixel_offset = false;  // config's, which must be GameInfo's
};
const Embedded& EmbeddedCache();

// LZ77 with an unlimited window: shaders repeat long runs of each other
std::vector<uint8_t> Pack(const std::vector<uint8_t>& data);
bool Unpack(const void* packed, size_t bytes, std::vector<uint8_t>& out, size_t size);
bool Unpack(const EmbeddedData& data, std::vector<uint8_t>& out);  // false when there is none

}  // namespace gpu
