#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpu/shader_object.h"
#include "gpu/shaders.h"
#include "gpu/state.h"

// The pipelines the title's draws used, by their microcode's hash (config\pipelines.txt). The first start builds the
// shaders in the game's files into every renderer's own cache, and a renderer makes its pipelines of them as it first
// starts; every later start reads the caches instead. The other shaders are built once the title makes them
namespace gpu {

// written by CMake
extern const char kPipelines[];                          // config\pipelines.txt
extern const std::vector<const char*> kGameShaderFiles;  // the config's shader_files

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
    uint32_t samples = 1;     // over 1 follows the MSAA setting
    uint32_t topology = 0;  // 1 points, 2 lines, 3 triangles
    uint32_t strip_cut = 0;
    uint32_t unused = 0;  // no padding: hashed and written as bytes
};
static_assert(sizeof(RecipeState) == 80);

struct Recipe {
    uint64_t vs = 0;  // Shader::hash, or file_hash when it is bound
    uint64_t ps = 0;  // 0 none
    ShaderOptions vs_opt;
    ShaderOptions ps_opt;
    RecipeState state;
    FetchLayouts layouts;
    BoundFetches bound;
};

// microcode by Shader::hash
using GameShaders = std::unordered_map<uint64_t, std::vector<uint32_t>>;

// the recipes whose shaders the game's files have, for one renderer
struct RecipeSet {
    struct Built {
        const wchar_t* profile = nullptr;
        std::string hlsl;
        std::vector<uint8_t> code;  // empty until built
    };
    // each recipe's shaders, as places in built
    struct Use {
        size_t vs = SIZE_MAX;
        size_t ps = SIZE_MAX;
    };
    ShaderTarget target = ShaderTarget::Dxil;
    std::vector<Recipe> recipes;
    std::vector<Use> uses;
    std::vector<Built> built;

    bool Build(size_t i);  // built[i], from the cache or compiled; any thread
};

// the renderer went through the list with this executable, its pipelines at the MSAA setting too
bool RecipesDone(ShaderTarget target);
void SetRecipesDone(ShaderTarget target);
RecipeSet TranslateRecipes(ShaderTarget target, bool barycentrics, const GameShaders& shaders);
// a game with renderers of its own: adds the shaders its own list draws with to set.built, for set.target, in place of
// pipelines.txt. Set before main
inline void (*g_list_shaders)(const GameShaders& shaders, RecipeSet& set) = nullptr;
// from the start to the renderer, which makes the pipelines; an empty set for another target
void HandOver(RecipeSet set);
RecipeSet TakeRecipes(ShaderTarget target);

// a shader the title just made, as its container holds it: the listed versions no start has built yet go to the build
// threads, behind those a draw waits for. Any thread
void BuildListed(std::vector<uint32_t> code);
// those so far, for a renderer the game changes to
void AddMade(GameShaders& shaders);

// sets a bound vertex shader's file_hash and bound; compiled: its fetches before that, three words for each of elements,
// which name their instructions in the low 12 bits
void FindFileCode(Shader& s, const std::vector<uint32_t>& elements, const std::vector<uint32_t>& compiled);

// a draw's, written to cache\recipes_all.bin unless it is known; build.bat adds those to the list. Any thread
void Record(Recipe r, const Shader& vs, const Shader* ps);

constexpr uint32_t kHookedSamples = 4;  // of a target the title has without MSAA and the game's hooks with
constexpr uint32_t kSrgb8888 = 29;  // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, xex_symbols builds without DXGI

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
    const auto& target = *(b.rt ? b.rt : b.ds);
    r.samples = target.surface.samples;
    if (r.samples == 1 && target.samples > 1) r.samples = kHookedSamples;
    r.topology = topology;
    r.strip_cut = strip && (s.Reg(kPaSuScModeCntl) >> 21 & 1);
    return r;
}

}  // namespace gpu
