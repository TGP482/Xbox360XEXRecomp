#pragma once
#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "gpu/state.h"

namespace gpu {

struct Picture;  // gpu/render_hooks.h

// where the title's Direct3D put a render target in EDRAM
struct Edram {
    uint32_t base = 0;    // EDRAM tile
    uint32_t format = 0;  // RB_COLOR_INFO or RB_DEPTH_INFO format
    uint32_t samples = 1;
    uint32_t pitch = 0;  // title pixels
};

// the colour target i (0 to 3) and the depth target the registers of s name
Edram ColorSurface(const State& s, uint32_t i);
Edram DepthSurface(const State& s);

// what every renderer keeps of a console render target
struct TargetBase {
    bool depth = false;
    Edram surface;
    uint32_t samples = 1;  // host samples: the title's, or the MSAA setting's on a multisampled target
    uint32_t width = 0;    // title pixels, wider than the pitch when tiles are drawn as one
    uint32_t height = 0;
    uint32_t w = 0;  // host pixels
    uint32_t h = 0;
    float scale = 1;  // host pixels per title pixel
    DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM;  // as draws write it
    uint64_t key = 0;       // the copy RenderHooks::TargetKey picked
    float range = 1;        // colour held divided by it, clears too; the hooks multiply it back as the target resolves
    uint64_t tag = ~0ull;   // the hooks'
    uint64_t used = 0;      // the present it was last bound, cleared or resolved in
    uint64_t written = 0;   // the renderer's steps_ at its last colour draw or clear
    uint32_t draws = 0;       // since its last resolve
    uint32_t soft_draws = 0;  // of those, passes that shrank or blurred an upscaled resolve
    // channels a depth target's bytes were drawn to, for the depth target at its place: red is stencil, the rest depth
    uint32_t depth_bytes = 0;
    bool gamma = false;          // an 8888 target holding sRGB for the gamma form's blends, not the console's bytes
    Picture* copy = nullptr;     // RenderContext::CopyTarget's
    Picture* stencil = nullptr;  // RenderContext::ReadStencil's

    // host samples for each of the title's
    float SamplesPerTitle() const { return scale * scale * float(samples) / float(std::max(surface.samples, 1u)); }
};

// an occlusion count as the title's own samples, a part of one still counted
inline uint32_t TitleSamples(uint64_t counted, float per_title) {
    return uint32_t(std::min<double>(std::ceil(double(counted) / per_title), UINT32_MAX));
}

constexpr uint32_t kColor8888Gamma = 1;  // RB_COLOR_INFO format, the bytes of 8888's

// s has colour target i in the gamma form of 8888
bool GammaInfo(const State& s, uint32_t i);
// s binds t as colour target i in that form: draws write it encoded and blend it linear
bool GammaForm(const State& s, uint32_t i, const TargetBase& t);
// color as the console's bytes when s clears t as colour target i
void HeldColor(const State& s, uint32_t i, const TargetBase& t, const float color[4], float held[4]);
// a red, green or blue of those bytes as t holds it
float ClearValue(const TargetBase& t, float v);

}  // namespace gpu
