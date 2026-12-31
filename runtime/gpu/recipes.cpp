#include "gpu/recipes.h"

#include <windows.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>
#include <utility>

#include "app/app.h"
#include "core/log.h"
#include "gpu/compiler.h"
#include "gpu/recipe_text.h"

namespace gpu {
namespace {

std::mutex g_set_lock;
RecipeSet g_set;  // under g_set_lock

std::filesystem::path RecipesPath() { return app::ExeDir() / "cache" / "recipes_all.bin"; }
std::filesystem::path DonePath() { return app::ExeDir() / "cache" / "recipes_done.bin"; }

std::vector<char> ReadWhole(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// this build of the executable, whose list and translation may differ from another's
uint64_t DoneKey(ShaderTarget target) {
    auto base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const uint32_t id[4] = {nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage,
                            nt->OptionalHeader.AddressOfEntryPoint, uint32_t(target)};
    return Hash64(id, sizeof(id));
}

uint64_t KeyOf(const Recipe& r) {
    uint64_t k = Hash64(&r.vs_opt, sizeof(r.vs_opt), r.vs);
    k = Hash64(&r.ps_opt, sizeof(r.ps_opt), k ^ r.ps);
    k = Hash64(&r.state, sizeof(r.state), k);
    return Hash64(r.layouts.data(), r.layouts.size() * sizeof(FetchLayout), k);
}

// what the list and recipes_all.bin hold, and the file open for more
struct Recorder {
    std::mutex lock;
    std::unordered_set<uint64_t> known;
    std::ofstream file;

    Recorder() {
        for (const Recipe& r : ReadRecipeText(kPipelines).recipes) known.insert(KeyOf(r));
        std::error_code ec;
        std::filesystem::create_directories(RecipesPath().parent_path(), ec);
        std::vector<char> bytes = ReadWhole(RecipesPath());
        size_t good = 0;
        for (const Recipe& r : ReadRecipeRecords(bytes, good)) known.insert(KeyOf(r));
        if (good && good < bytes.size()) std::filesystem::resize_file(RecipesPath(), good, ec);
        file.open(RecipesPath(), std::ios::binary | (good ? std::ios::app : std::ios::trunc));
        if (!good) file.write(reinterpret_cast<const char*>(kRecipeHeader), sizeof(kRecipeHeader)).flush();
    }
};

}  // namespace

bool RecipeSet::Build(size_t i) {
    Built& b = built[i];
    return CompileHlsl(b.hlsl, b.profile, b.code, target);
}

bool RecipesDone(ShaderTarget target) {
    std::vector<char> bytes = ReadWhole(DonePath());
    uint64_t want = DoneKey(target);
    for (size_t at = 0; at + sizeof(want) <= bytes.size(); at += sizeof(want)) {
        if (std::memcmp(&bytes[at], &want, sizeof(want)) == 0) return true;
    }
    return false;
}

void SetRecipesDone(ShaderTarget target) {
    uint64_t key = DoneKey(target);
    std::error_code ec;
    std::filesystem::create_directories(DonePath().parent_path(), ec);
    std::ofstream(DonePath(), std::ios::binary | std::ios::app).write(reinterpret_cast<const char*>(&key), sizeof(key));
}

RecipeSet TranslateRecipes(ShaderTarget target, bool barycentrics, const GameShaders& shaders) {
    RecipeSet set;
    set.target = target;
    std::unordered_map<uint64_t, size_t> places;
    auto place = [&](const Recipe& r, ShaderStage stage) {
        bool vertex = stage == ShaderStage::Vertex;
        uint64_t hash = vertex ? r.vs : r.ps;
        ShaderOptions opt = vertex ? r.vs_opt : r.ps_opt;
        opt.sampler_heap = target == ShaderTarget::Dxil;
        opt.barycentrics = barycentrics && !vertex;
        FetchLayouts layouts = vertex ? r.layouts : FetchLayouts{};
        uint64_t key = Hash64(layouts.data(), layouts.size() * sizeof(FetchLayout), Hash64(&opt, sizeof(opt), hash));
        auto [it, added] = places.emplace(key, set.built.size());
        if (added) {
            const std::vector<uint32_t>& code = shaders.at(hash);
            const wchar_t* profile = vertex ? L"vs_6_0" : opt.barycentrics ? L"ps_6_1" : L"ps_6_0";
            if (target == ShaderTarget::Dxbc) profile = vertex ? L"vs_5_0" : L"ps_5_0";
            ShaderInfo info;
            set.built.push_back({profile, TranslateShader(stage, code.data(), code.size(), opt, info, target, layouts)});
        }
        return it->second;
    };
    std::vector<Recipe> all = ReadRecipeText(kPipelines).recipes;
    for (Recipe& r : all) {
        if (!shaders.contains(r.vs) || (r.ps && !shaders.contains(r.ps))) continue;
        RecipeSet::Use u{place(r, ShaderStage::Vertex)};
        if (r.ps) u.ps = place(r, ShaderStage::Pixel);
        set.uses.push_back(u);
        set.recipes.push_back(std::move(r));
    }
    LOGR("Pipelines: %zu listed, the game's files have the shaders of %zu", all.size(), set.recipes.size());
    return set;
}

void HandOver(RecipeSet set) {
    std::lock_guard lock(g_set_lock);
    g_set = std::move(set);
}

RecipeSet TakeRecipes(ShaderTarget target) {
    std::lock_guard lock(g_set_lock);
    RecipeSet set = std::exchange(g_set, {});
    return set.target == target ? std::move(set) : RecipeSet{};
}

void Record(Recipe r, const Shader& vs, const Shader* ps) {
    static Recorder* recorder = new Recorder;  // never freed: render threads may still run at exit
    r.vs = vs.hash;
    r.ps = ps ? ps->hash : 0;
    if (!ps) r.ps_opt = {};
    // the renderer's own
    for (ShaderOptions* o : {&r.vs_opt, &r.ps_opt}) o->sampler_heap = o->barycentrics = false;
    if (r.layouts.size() > kMaxLayouts) return;
    std::lock_guard lock(recorder->lock);
    if (!recorder->known.insert(KeyOf(r)).second) return;
    // one write, so a crash or another instance never splits a record
    RecipeRecord h{r.vs, r.ps, r.vs_opt, r.ps_opt, r.state, uint32_t(r.layouts.size())};
    size_t bytes = r.layouts.size() * sizeof(FetchLayout);
    std::vector<char> record(sizeof(h) + bytes);
    std::memcpy(record.data(), &h, sizeof(h));
    if (bytes) std::memcpy(&record[sizeof(h)], r.layouts.data(), bytes);
    recorder->file.write(record.data(), std::streamsize(record.size())).flush();
}

}  // namespace gpu
