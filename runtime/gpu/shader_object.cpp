#include "gpu/shader_object.h"

#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/backend_common.h"
#include "gpu/compiler.h"

namespace gpu {
namespace {

std::vector<std::unique_ptr<Shader>> g_shaders;  // the title's Direct3D makes them under its lock

void ReadAdjust(const State& s, const ShaderInfo& info, ShaderOptions& opt) {
    for (uint32_t i = 0; i < info.textures.size() && i < 32; i++) {
        uint32_t fetch[6];
        ReadFetch(s, info.textures[i].fetch, fetch);
        xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
        // the sign is the stored component's, the shader sees it past the swizzle
        for (uint32_t c = 0; c < 4; c++) {
            if (t.swizzle[c] < 4 && t.sign[t.swizzle[c]] == xenos::Sign::Biased) opt.biased[i] |= 1u << c;
        }
        // dword 3 bit 0: integer texels, whose exponent their resolve applied (IntegerResolve)
        if (!(fetch[3] & 1)) opt.exp[i] = int8_t(t.exp_adjust);
        opt.half[i] = xenos::Integer16(fetch);
        if (info.textures[i].texel_coords) opt.first_mip[i] = uint8_t(t.mip_min);
    }
}

}  // namespace

Shader* NewShader(ShaderStage stage, const uint32_t* code, size_t dwords, std::string& hlsl) {
    auto s = std::make_unique<Shader>();
    s->stage = stage;
    s->code.assign(code, code + dwords);
    s->hash = Hash64(code, dwords * 4);
    hlsl = TranslateShader(stage, code, dwords, ShaderOptions{}, s->info);
    if (s->info.unknown) LOGR("shader: %u instructions not understood", s->info.unknown);
    g_shaders.push_back(std::move(s));
    return g_shaders.back().get();
}

void ForEachShader(const std::function<void(Shader&, const std::string& hlsl)>& f) {
    for (const std::unique_ptr<Shader>& s : g_shaders) {
        ShaderInfo info;
        f(*s, TranslateShader(s->stage, s->code.data(), s->code.size(), ShaderOptions{}, info));
    }
}

void FillFetchLayouts(const DrawArgs& a, const ShaderInfo& vs, FetchLayouts& out) {
    out.clear();
    if (!a.streams) return;
    // the host's own fetch of a tessellated triangle's indices has no layout
    size_t count = vs.fetches.size() - (vs.control_points ? 1 : 0);
    for (size_t k = 0; k < count; k++) {
        const StreamFetch& sf = a.streams[k];
        out.push_back({sf.fetch.format | sf.endian << 8, sf.fetch.swizzle});
    }
}

void FetchAdjust(const State& s, ShaderOptions& vs_opt, ShaderOptions& ps_opt) {
    ReadAdjust(s, s.vs->info, vs_opt);
    if (s.ps) ReadAdjust(s, s.ps->info, ps_opt);
}

void TrimPair(const State& s, ShaderOptions& vs_opt, ShaderOptions& ps_opt) {
    // the hooks' own versions may read anything
    if (vs_opt.variant || ps_opt.variant) return;
    // bits 0 to 5 enable the user planes, 16 turns clipping off
    uint32_t clip = s.Reg(kPaClClipCntl);
    bool planes = (clip & 0x3F) && !(clip >> 16 & 1);
    int vpos = s.link.vpos_reg;
    int inputs = s.ps ? s.ps->info.inputs : 0;
    // VPOS takes the register past the title's interpolators
    if (vpos >= 0 && inputs == vpos + 1) inputs--;
    ps_opt.trim = uint8_t((inputs + 1) | (vpos >= 0 ? kTrimSprite : 0));
    vs_opt.trim = uint8_t(ps_opt.trim | (planes ? kTrimClip : 0));
}

Shader* Backend::CreateShader(ShaderStage stage, const uint32_t* code, size_t dwords) {
    std::string hlsl;
    Shader* s = NewShader(stage, code, dwords, hlsl);
    Adopt(*s, hlsl);
    return s;
}

}  // namespace gpu
