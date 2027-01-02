#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "app/app.h"
#include "gpu/shader_object.h"
#include "gpu/state.h"

namespace gpu {

// opened once, by any thread
using Gate = std::atomic<bool>;

constexpr uint32_t kQuerySlots = 4096;  // occlusion query numbers wrap at this

// host texels up and left from the middle of a title texel to the one the title's own pixel drew: Direct3D 9 pixel
// centres sit on whole coordinates
inline float TitleTexelShift(float scale) { return app::kGame.half_pixel_offset || scale < 1 ? 0 : (scale - 1) / 2; }

// what the title's Direct3D hands the renderer: CreateShader and Info on the title's thread, the rest in order on the
// render thread once Threaded wraps it; calls other than Info come one at a time
class Backend {
public:
    virtual ~Backend() = default;
    // the title's back buffer size, the output window may differ
    virtual bool Init(uint32_t width, uint32_t height) = 0;
    // the title's microcode in host order, kept for the title's life whichever renderer draws it; State::ps may be
    // null for depth only draws
    Shader* CreateShader(ShaderStage stage, const uint32_t* code, size_t dwords);
    const ShaderInfo& Info(const Shader* s) const { return s->info; }
    // each shader CreateShader made, with its HLSL at default options: the renderer sets its ShaderHost
    virtual void Adopt(Shader& /*s*/, const std::string& /*hlsl*/) {}
    virtual void Draw(const State& s, const DrawArgs& a) = 0;
    // count draws in order, which the renderer may record on several threads; get fills draw i, once each, in order.
    // finish, when given, completes draw i's own state on whichever thread draws it, right before it
    using DrawSource = std::function<void(size_t, const State*&, const DrawArgs*&)>;
    using DrawFinish = std::function<void(size_t)>;
    // whether DrawBatch records on several threads now, so gathering draws for it pays
    virtual bool BatchesDraws() const { return false; }
    virtual void DrawBatch(size_t count, const DrawSource& get, const DrawFinish& finish = {}) {
        for (size_t i = 0; i < count; i++) {
            const State* s = nullptr;
            const DrawArgs* a = nullptr;
            get(i, s, a);
            if (finish) finish(i);
            Draw(*s, *a);
        }
    }
    // flags kClear*; rect in the target's pixels, null for the whole target, either within the scissor
    virtual void Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
                       const Rect* rect) = 0;
    virtual void Resolve(const State& s, const ResolveArgs& r) = 0;
    // the title copies a texture through guest memory, which holds no resolve the renderer keeps; with no destination
    // the title's CPU reads src from now on, so resolves to it land in guest memory; with no source its CPU wrote dst
    virtual void Copy(const CopyArgs&) {}
    // the title's CPU reads guest memory at base: a stream its draws exported there lands first, which waits for the GPU
    virtual void ReadExports(uint32_t /*base*/) {}
    // a title's callback runs next: the resolves its CPU reads land first, which waits for the GPU
    virtual void FinishCpuReads() {}
    // bytes of guest memory moved in order with the draws, as a copy the title has the GPU make; guest addresses
    virtual void MoveBytes(uint32_t /*to*/, uint32_t /*from*/, uint32_t /*bytes*/) {}
    // front: the frame buffer's texture fetch constant, host order
    virtual void Present(const uint32_t front[6]) = 0;
    // Present in three steps: the wait for the frame before needs no lock, so the title's other threads go on through it
    virtual void QueuePresent(const uint32_t front[6]) { Present(front); }
    virtual void WaitForPresent() {}
    virtual void EndPresent() {}
    // the title's gamma ramp for the frames presented from now: red, green, blue, 256 entries each, host order
    virtual void SetGamma(const uint16_t* /*ramp*/) {}
    // occlusion: pixels passing between Begin and End, false while the GPU is not past them; the caller numbers them
    virtual void BeginQuery(uint32_t query) = 0;
    virtual void EndQuery(uint32_t query) = 0;
    virtual bool QueryResult(uint32_t query, uint32_t& samples) = 0;
    // a big endian fence stored at where once the commands before have run, as the GPU writes one; never lowered
    virtual void Signal(uint32_t* where, uint32_t value) { *where = value; }
    // the title waits on a fence: what the oldest one not passed waits for, then its store. The wait needs no lock
    struct FenceWait {
        uint64_t until = 0;  // the command to run first
        uint32_t* where = nullptr;  // null when it passes by itself
        uint32_t value = 0;
        bool more = false;  // later ones wait
    };
    virtual FenceWait NextFence() { return {}; }
    virtual void WaitForFence(const FenceWait&) {}
    // the title waits on a fence: every one signalled so far passes now
    virtual void PassSignals() {}
    // the oldest one not run yet passes now; true while later ones wait
    virtual bool PassNextSignal() { return false; }
    // job runs on the renderer after the commands before it, with the fences passed by then; it may read the title's
    // fenced buffers, so a fence wait waits for it
    virtual void Run(std::function<void(Backend&, uint64_t)> job) { job(*this, 0); }
    // Run, but the render thread waits for the gate first, as the GPU waits for the title's CPU
    virtual void RunAfter(std::shared_ptr<Gate> gate, std::function<void(Backend&, uint64_t)> job) {
        gate->wait(false);
        Run(std::move(job));
    }
    // the next fence can't pass yet, a gate before it is shut
    virtual bool FencesShut() { return false; }
    // waits for the gates the next present would wait behind; the caller holds no lock an opener needs
    virtual void WaitForGates() {}
    // n values at p for RenderHooks::Command, in order with the draws
    virtual void HookCommand(const State&, uint32_t /*id*/, const float* /*p*/, uint32_t /*n*/) {}
    // the GPU was removed, hung or reset: nothing drawn shows again; any thread
    virtual bool Lost() { return false; }
};

std::unique_ptr<Backend> CreateBackend();  // Direct3D 12
std::unique_ptr<Backend> CreateD3D11Backend();
std::unique_ptr<Backend> CreateVulkanBackend();
// the GPU has what the renderer needs; checked once, any thread
bool Supported(app::Renderer r);
// what its compiler makes of a shader
ShaderTarget TargetOf(app::Renderer r);
// its pixel shaders are translated with ShaderOptions::barycentrics
bool Barycentrics(app::Renderer r);
// each renderer's checks and result, at a run's start
void LogSupport();
// setting's backend, null for one this build lacks
std::unique_ptr<Backend> CreateRenderer(app::Renderer setting);
// records on the title's thread and runs the renderer on a render thread (threaded.cpp); a present that finds the
// setting naming another renderer swaps to it, and one that fails to start or loses the GPU gives way to the first of
// the others that starts
std::unique_ptr<Backend> Threaded(app::Renderer renderer);
// tells the player no renderer starts on this PC, then quits
[[noreturn]] void NoRenderer();

// HDR10 output: a display with Windows HDR on, its peak and SDR white in nits
struct HdrDisplay {
    bool on = false;
    float peak = 1000;
    float paper = 200;
};
// the window's display, looked up again when the window moves to another or Windows switches HDR; render thread
HdrDisplay UpdateHdrDisplay();
bool HdrOn();  // what the last look up found, any thread
// the frame (t0) and the overlay (t1) at the back buffer's size into HDR10: p0 in b1 is SDR white and peak nits, z 1 for
// SDR output decoded as Windows does
extern const char kHdr10Hlsl[];
// GameInfo::frame_colour or the colour blind setting as three float4 rows, the first w 1; false leaves rows alone
bool FrameColour(float rows[12]);

// F3: save the next frame, every draw and target, under diag::CaptureDir; stays set while the title presents nothing
inline std::atomic<bool> g_capture{false};
inline bool g_capture_now = false;  // the present being run starts one, render thread

}  // namespace gpu
