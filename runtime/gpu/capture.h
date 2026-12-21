#pragma once
// F3's title side: the captured frame's Direct3D calls in the order the title makes them, each with the guest code that
// made it. draws.txt lists what the renderer did with them, so a draw only calls.txt has was skipped
#include <dxgiformat.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <utility>
#include <vector>

#include "gpu/memexport.h"
#include "gpu/shader_object.h"
#include "gpu/state.h"

namespace gpu {

// where the renderers save frame's capture
std::filesystem::path CaptureFolder(uint64_t frame);

class CallLog {
public:
    ~CallLog() { Close(); }
    explicit operator bool() const { return out_ != nullptr; }
    void Open(const std::filesystem::path& dir);
    void Close();
    void Add(const char* fmt, ...) __attribute__((format(printf, 2, 3)));

private:
    std::FILE* out_ = nullptr;
    uint32_t calls_ = 0;
};

// draws.txt lines every renderer writes. A draw it leaves out, and why
void CapSkip(std::FILE* out, uint32_t step, const State& s, const DrawArgs& a, const char* why);
// a shader's hash as calls.txt has it, what its translation leaves out, and its microcode, big endian, in the shaders
// folder
void CapCode(std::FILE* out, const std::filesystem::path& dir, const char* stage, const Shader& s);
void CapExports(std::FILE* out, uint32_t step, const ExportStream& e, uint32_t written);
// the NaN and infinite values of a float texture's rows, no line without any
void CapNotFinite(std::FILE* out, DXGI_FORMAT format, const uint8_t* rows, size_t pitch, size_t row_bytes, uint32_t count);
// the host samples each draw passed, as step and count
void CapPassed(std::FILE* out, const std::vector<std::pair<uint32_t, uint64_t>>& draws);

}  // namespace gpu
