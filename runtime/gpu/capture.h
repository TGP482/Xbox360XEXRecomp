#pragma once
// F3's title side: the captured frame's Direct3D calls in the order the title makes them, each with the guest code that
// made it. draws.txt lists what the renderer did with them, so a draw only calls.txt has was skipped
#include <cstdint>
#include <cstdio>
#include <filesystem>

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

}  // namespace gpu
