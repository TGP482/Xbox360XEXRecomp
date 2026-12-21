#include "gpu/capture.h"

#include <cstdarg>
#include <string>
#include <system_error>
#include <utility>

#include "app/app.h"
#include "core/diag.h"
#include "kernel/kernel.h"

namespace gpu {

std::filesystem::path CaptureFolder(uint64_t frame) {
    // without XEX_CAPTURE_DIR, beside the exe
    std::filesystem::path root = diag::CaptureDir();
    if (root.empty()) root = app::ExeDir() / "captures";
    return root / ("frame_" + std::to_string(frame));
}

void CallLog::Open(const std::filesystem::path& dir) {
    Close();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    out_ = _wfopen((dir / "calls.txt").c_str(), L"w");
    calls_ = 0;
}

void CallLog::Close() {
    if (out_) std::fclose(std::exchange(out_, nullptr));
}

void CallLog::Add(const char* fmt, ...) {
    std::fprintf(out_, "%04u ", calls_++);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(out_, fmt, args);
    va_end(args);
    constexpr int kCallers = 12;
    if (kernel::Thread* t = kernel::Current(); t && t->ctx) {
        std::fprintf(out_, " | thread %X %08X", t->id, uint32_t(t->ctx->lr));
        for (const kernel::GuestFrame& f : kernel::GuestStack(*t->ctx, kCallers)) std::fprintf(out_, " %08X", f.returns_to);
    }
    std::fputc('\n', out_);
}

}  // namespace gpu
