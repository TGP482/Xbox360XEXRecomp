#pragma once
// A game's additions to the renderer: hooks at fixed points of the console path, the same on Direct3D 12, Direct3D 11
// and Vulkan, none of which run without one
#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/app.h"
#include "gpu/shaders.h"
#include "gpu/state.h"
#include "gpu/target.h"
#include "gpu/xenos_format.h"

struct tagRECT;

namespace gpu {

// an image a pass reads or draws, in the renderer's own form
struct Picture {
    uint32_t w = 0;
    uint32_t h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};

// how a pass's colour goes over its target; all but None keep the target's alpha
enum class PassBlend : uint8_t {
    None,
    Over,      // premultiplied colour
    Alpha,     // weighed by the source's alpha
    Multiply,  // the target times the source
    Add,
};

// a full screen triangle in shader model 5 HLSL, three vertices by SV_VertexID: constants at b1, pictures at t0 to t3,
// a linear sampler at s0 and a point one at s1
struct PassInfo {
    const char* hlsl = nullptr;
    const char* vs = "vs";
    const char* ps = "psmain";
    const Picture* in[4] = {};
    const void* constants = nullptr;
    size_t bytes = 0;  // of constants, up to kPassBytes
    PassBlend blend = PassBlend::None;
    int32_t rect[4] = {};  // left, top, right and bottom of what it draws, all of the target when right is 0
};
constexpr size_t kPassBytes = 256;

// a draw's fixed function states as the console's registers hold them
struct DrawStates {
    uint32_t blend[4] = {};      // RB_BLENDCONTROL of each colour target
    uint32_t color_mask = 0;     // RB_COLOR_MASK, four bits a target
    uint32_t color_control = 0;  // RB_COLORCONTROL's alpha to coverage, bit 4
    uint32_t depth_control = 0;  // RB_DEPTHCONTROL
    uint32_t stencil = 0;        // the read mask, the write mask from bit 8
    uint32_t stencil_ref = 0;
    uint32_t su_mode = 0;       // PA_SU_SC_MODE_CNTL
    float poly_offset[2] = {};  // slope per host pixel, then constant
};

// the targets a draw has bound, null for none
struct BoundTargets {
    TargetBase* color[4] = {};
    TargetBase* depth = nullptr;
};

// what the renderer lends the hooks, on the render thread
class RenderContext {
public:
    virtual app::Renderer Api() const = 0;
    // a picture passes read and draw, holding pixels when given, else black; null when it can't be made. The renderer
    // keeps it until ReleasePicture or the next RenderHooks::Reset
    virtual Picture* MakePicture(uint32_t w, uint32_t h, DXGI_FORMAT fmt, const void* pixels = nullptr,
                                 uint32_t pitch = 0) = 0;
    virtual void ReleasePicture(Picture* p) = 0;
    // what a target holds, for passes to read until the hook returns; null on failure. A multisampled one is averaged,
    // a gamma one reads as linear colour, depth as its float, 1 near and 0 far
    virtual Picture* ReadTarget(TargetBase& t) = 0;
    // a copy of it, to read while drawing into it, until the next call for it
    virtual Picture* CopyTarget(TargetBase& t) = 0;
    // a depth target's stencil as R8, 1 for 255, until the next call for it; null on failure
    virtual Picture* ReadStencil(TargetBase& t) = 0;
    // the target a surface was drawn into, null when nothing drew there
    virtual TargetBase* FindTarget(const Edram& e, bool depth) = 0;
    // level 0 of the texture draws read in place of guest memory at an address the title resolved to, which passes may
    // draw into; key is the target's it came from. Null for none and for a cube
    virtual Picture* FindResolve(uint32_t address, uint64_t key = 0) = 0;
    // into a picture or a colour target; false when its shaders failed
    virtual bool RunPass(const PassInfo& p, Picture& out) = 0;
    virtual bool RunPass(const PassInfo& p, TargetBase& out) = 0;
    // from Drawn, before any pass: the draw's pixel shader as this renderer compiles it, empty for a depth only draw
    virtual std::string PixelHlsl() = 0;
    // from Drawn, before any pass: the same draw into a picture of the target's size, untested and unblended, with a
    // pixel shader changed from PixelHlsl's; false when it failed or is still building
    virtual bool Redraw(const std::string& pixel_hlsl, Picture& out) = 0;
    // starts reading one texel of a MakePicture picture; true when texel got one asked for some frames before
    virtual bool ReadTexel(Picture& p, uint32_t x, uint32_t y, void* texel) = 0;
    virtual void Capture(TargetBase& t, const char* tag) = 0;    // F3: saves t as NNNN_tag_base
    virtual float Scale() const = 0;                             // render scale
    virtual void GuestSize(uint32_t& w, uint32_t& h) const = 0;  // the title's back buffer
    virtual uint64_t Presents() const = 0;

protected:
    ~RenderContext() = default;
};

// all on the render thread
class RenderHooks {
public:
    virtual ~RenderHooks() = default;
    virtual const ShaderHooks* Shaders() const { return nullptr; }
    // false when BeginDraw to Drawn are left as they are: draws are then recorded on several threads
    virtual bool OnDraws() const { return true; }
    // settings at init and each present; true remakes every target
    virtual bool Settings() { return false; }
    // a renderer started, or dropped its targets for a remake: every Picture is gone
    virtual void Reset(RenderContext&) {}
    // a surface looked up as a target: false leaves it unbound, key picks another copy of it
    virtual bool TargetKey(const Edram&, bool /*depth*/, uint64_t& /*key*/) { return true; }
    // a new target of width x height title pixels: its scale and samples as the settings have them, fmt of a colour
    // target
    virtual void MakeTarget(const Edram&, bool /*depth*/, uint32_t /*width*/, uint32_t /*height*/, float& /*scale*/,
                            uint32_t& /*samples*/, DXGI_FORMAT& /*fmt*/) {}
    virtual void BeginDraw(const State&) {}
    virtual void EndDraw() {}
    // a draw's vertices and indices, which may be pointed at the hooks' own copies with fenced cleared; false leaves
    // the draw out
    virtual bool Geometry(const State&, DrawArgs&) { return true; }
    // targets bound for a draw; true when it used the context, which binds them again
    virtual bool Bound(RenderContext&, const State&, const BoundTargets&) { return false; }
    // each fetch of slot of stage at address: key picks which copy of a resolve there it reads, by the key of the
    // target it was resolved from
    virtual void Sample(uint32_t /*address*/, ShaderStage, uint32_t /*slot*/, uint64_t& /*key*/) {}
    // a texture or resolve bound: flags go to ShaderHooks::Fetched; decoded holds what Decoded set
    virtual void Sampled(const xenos::TextureFetch&, bool /*resolve*/, uint8_t /*decoded*/, uint8_t& /*flags*/) {}
    // a texture level decoded for upload
    virtual void Decoded(const xenos::TextureFetch&, uint32_t /*face*/, uint32_t /*level*/,
                         const std::vector<uint8_t>& /*px*/, uint32_t /*pitch*/, uint8_t& /*flags*/) {}
    virtual void Pipeline(const State&, DrawStates&) {}
    // a draw's float constants of each stage in host order, current where its shaders read them, then the host's own,
    // all filled in; src_blend 1 without blending
    virtual void Constants(float (*/*vs*/)[4], float (*/*ps*/)[4], DrawConstants&, const TargetBase* /*rt*/,
                           uint32_t /*src_blend*/) {}
    // a draw's viewport (x, y, width, height) and scissor, in pixels of the bound target
    virtual void Viewport(const State&, const TargetBase&, float /*view*/[4], tagRECT& /*scissor*/) {}
    // a draw is done
    virtual void Drawn(RenderContext&, const State&) {}
    // the rect a clear covers within the scissor, null for all of it
    virtual const Rect* Clear(const State&, const Rect* rect) { return rect; }
    // a target is about to be copied into the texture at ResolveArgs::dst_base; false leaves the copy out, its clear
    // still runs. A resolve of one tile of several comes twice, first for the copy its tile's draws read
    virtual bool Resolving(RenderContext&, const State&, TargetBase&, const ResolveArgs&) { return true; }
    // it is copied, and not cleared yet: FindResolve has the texture
    virtual void Resolved(RenderContext&, const State&, TargetBase&, const ResolveArgs&) {}
    // what the game sent with d3d::Post, in order with its draws: n values at p, the registers as they were then
    virtual void Command(RenderContext&, const State&, uint32_t /*id*/, const float* /*p*/, uint32_t /*n*/) {}
    // at present, the picture to show in place of front, in its channel order; null shows front, which is null itself
    // when the title's CPU drew the frame
    virtual Picture* Frame(RenderContext&, Picture* /*front*/) { return nullptr; }
};

inline std::unique_ptr<RenderHooks> g_render_hooks;

// from GameInfo::init
inline void SetRenderHooks(std::unique_ptr<RenderHooks> h) {
    g_render_hooks = std::move(h);
    g_shader_hooks = g_render_hooks ? g_render_hooks->Shaders() : nullptr;
}

}  // namespace gpu
