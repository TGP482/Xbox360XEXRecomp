#pragma once
// F3's title side: the captured frame's Direct3D calls in the order the title makes them, each with the guest code that
// made it. draws.txt lists what the renderer did with them, so a draw only calls.txt has was skipped
#include <dxgiformat.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "gpu/memexport.h"
#include "gpu/shader_object.h"
#include "gpu/state.h"
#include "gpu/xenos_format.h"

namespace gpu {

// where the renderers save frame's capture
std::filesystem::path CaptureFolder(uint64_t frame);

// the calling thread and the return addresses on its stack
void PrintCallers(std::FILE* out);

// any thread, as titles record command buffers on several
class CallLog {
public:
    ~CallLog() { Close(); }
    explicit operator bool() const { return on_.load(std::memory_order_relaxed); }
    void Open(const std::filesystem::path& dir);
    void Close();
    void Add(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void AddPart(const std::string& text);  // a line under the last call, without its callers

private:
    std::atomic<bool> on_{false};
    std::mutex lock_;  // the rest below
    std::FILE* out_ = nullptr;
    uint32_t calls_ = 0;
};
inline CallLog g_calls;  // open for the frame F3 captures

// draws.txt lines every renderer writes. A draw it leaves out, and why
void CapSkip(std::FILE* out, uint32_t step, const State& s, const DrawArgs& a, const char* why);
// a shader's hash as calls.txt has it, what its translation leaves out, and its microcode, big endian, in the shaders
// folder
void CapCode(std::FILE* out, const std::filesystem::path& dir, const char* stage, const Shader& s);
void CapExports(std::FILE* out, uint32_t step, const ExportStream& e, uint32_t written);
// a texture in guest memory as the host decodes it, once a capture: textures/<address>_<size>_<format>, PNG or DDS
void CapTexture(const std::filesystem::path& dir, const xenos::TextureFetch& t);
// the NaN and infinite values of a float texture's rows, no line without any
void CapNotFinite(std::FILE* out, DXGI_FORMAT format, const uint8_t* rows, size_t pitch, size_t row_bytes, uint32_t count);
// the host samples each draw passed, as step and count
void CapPassed(std::FILE* out, const std::vector<std::pair<uint32_t, uint64_t>>& draws);

}  // namespace gpu
