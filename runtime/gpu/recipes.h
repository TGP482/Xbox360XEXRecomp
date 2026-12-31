#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gpu/shader_object.h"
#include "gpu/shaders.h"
#include "gpu/state.h"

// The pipelines the title's draws used, by their microcode's hash, made before the first frame: those built into the
// executable (config\pipelines.txt) and those recorded in cache\ since, with the microcode the title's files lack
namespace gpu {

// the title's own values: no renderer, render scale or MSAA setting in them
struct RecipeState {
    uint32_t blend[4] = {};
    uint32_t color_mask = 0;
    uint32_t color_control = 0;
    uint32_t depth_control = 0;
    uint32_t stencil = 0;
    uint32_t su_mode = 0;
    float poly_offset[2] = {};
    uint32_t colors[4] = {};  // DXGI_FORMAT, 0 none
    uint32_t depth = 0;
    uint32_t samples = 1;
    uint32_t topology = 0;  // 1 points, 2 lines, 3 triangles
    uint32_t strip_cut = 0;
    uint32_t unused = 0;  // no padding: hashed and written as bytes
};
static_assert(sizeof(RecipeState) == 80);

struct Recipe {
    uint64_t vs = 0;  // Shader::hash
    uint64_t ps = 0;  // 0 none
    ShaderOptions vs_opt;
    ShaderOptions ps_opt;
    RecipeState state;
    FetchLayouts layouts;
};

uint64_t KeyOf(const Recipe& r);

// a recipe's shader for one renderer
struct ShaderBuild {
    ShaderTarget target = ShaderTarget::Dxil;
    const wchar_t* profile = nullptr;
    std::string hlsl;
    bool Run() const;  // any thread
};

class Recipes {
public:
    struct Built {
        const Recipe* recipe = nullptr;
        ShaderStage stage = ShaderStage::Vertex;
        std::vector<uint8_t> code;
    };
    // each recipe's shaders, as places in built
    struct Use {
        size_t vs = SIZE_MAX;
        size_t ps = SIZE_MAX;
    };
    struct Set {
        std::vector<Recipe> recipes;
        std::vector<Built> built;
        std::vector<Use> uses;
        size_t compiled = 0;  // those the cache did not hold
    };
    using Runner = std::function<void(size_t count, const std::function<void(size_t)>& job)>;

    static Recipes& Shared();
    // every renderer's, with and without barycentrics so the cache holds them for any GPU; first's come first.
    // missing: only those it lacks
    std::vector<ShaderBuild> Builds(ShaderTarget first, bool missing);
    // every recipe with its shaders for target
    Set Build(ShaderTarget target, bool barycentrics, const Runner& run);
    // a shader of the game's files. What the recipes don't draw a pixel shader with is guessed from those of shaders
    // with the same inputs, its container's semantics
    void AddVertexSource(std::vector<uint32_t> code);
    void AddPixelSource(std::vector<uint32_t> code, std::vector<uint32_t> inputs, int8_t vpos);
    // microcode_all.bin's bytes; how many of them are good
    size_t AddMicrocode(const uint8_t* bytes, size_t size);
    // the microcode the game's files lack, as microcode_all.bin: what the recipes use, or all of it
    std::vector<uint8_t> OwnMicrocode(bool all = false);
    std::vector<Recipe> All();
    // a shader the title made, so the next start builds it ahead even when it is not drawn. Any thread
    void Keep(ShaderStage stage, const std::vector<uint32_t>& code);
    // any thread
    void Record(Recipe r, const Shader& vs, const Shader* ps);

private:
    struct Microcode {
        ShaderStage stage = ShaderStage::Vertex;
        std::vector<uint32_t> code;
        bool in_files = false;
    };
    struct Source {
        std::vector<uint32_t> code;
        std::vector<uint32_t> inputs;
        int8_t vpos = -1;
        uint8_t trim = 0;
        bool samples = false;
    };
    // vs 0: only the pixel shader is known, for want of a shader like it in the recipes
    struct Guesses {
        std::vector<Recipe> recipes;
        std::vector<Recipe> alone;
    };
    Guesses Guess() const;
    const std::vector<uint32_t>& CodeOf(uint64_t hash) const;
    void Read();
    void ReadMicrocode();
    void ReadEmbeddedRecipes();
    void ReadRecipes();
    bool Knows(const Recipe& r) const;
    void KeepLocked(uint64_t hash, ShaderStage stage, const std::vector<uint32_t>& code);

    std::mutex lock_;
    bool read_ = false;
    std::vector<Recipe> recipes_;
    std::unordered_set<uint64_t> known_;
    std::unordered_map<uint64_t, Microcode> microcode_;
    std::unordered_map<uint64_t, Source> sources_;  // by hash, never written to the cache
};

constexpr uint32_t kSrgb8888 = 29;  // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, xex_shaders builds without DXGI

// a draw's; K and B: a renderer's state key and Bound, strip: its topology is one
template <class K, class B>
RecipeState RecipeOf(const State& s, const K& k, const B& b, uint32_t topology, bool strip) {
    RecipeState r;
    std::copy(std::begin(k.blend), std::end(k.blend), r.blend);
    r.color_mask = k.color_mask;
    r.color_control = k.color_control;
    r.depth_control = k.depth_control;
    r.stencil = k.stencil;
    r.su_mode = k.su_mode;
    if (k.su_mode >> 11 & 3) {
        r.poly_offset[0] = s.RegF(kPaSuPolyOffsetFrontScale) / 16;
        r.poly_offset[1] = k.poly_offset[1];
    }
    for (uint32_t i = 0; i < 4; i++) {
        if (!b.color[i]) continue;
        // an 8888 target is drawn through a view of either form
        r.colors[i] = GammaForm(s, i, *b.color[i]) ? kSrgb8888 : uint32_t(b.color[i]->fmt);
    }
    r.depth = b.ds != nullptr;
    r.samples = (b.rt ? b.rt : b.ds)->surface.samples;
    r.topology = topology;
    r.strip_cut = strip && (s.Reg(kPaSuScModeCntl) >> 21 & 1);
    return r;
}

}  // namespace gpu
