#include "gpu/recipes.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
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

// that and the MSAA setting, which the pipelines are made for; Direct3D 11 has none
uint64_t ListKey(ShaderTarget target) {
    uint32_t msaa = target == ShaderTarget::Dxbc ? 0 : app::Get().msaa;
    return Hash64(&msaa, sizeof(msaa), DoneKey(target));
}

uint64_t KeyOf(const Recipe& r) {
    uint64_t k = Hash64(&r.vs_opt, sizeof(r.vs_opt), r.vs);
    k = Hash64(&r.ps_opt, sizeof(r.ps_opt), k ^ r.ps);
    k = Hash64(&r.state, sizeof(r.state), k);
    k = Hash64(r.layouts.data(), r.layouts.size() * sizeof(FetchLayout), k);
    return Hash64(r.bound.data(), r.bound.size() * sizeof(BoundFetch), k);
}

constexpr uint32_t kFetchWords = 3;
constexpr uint32_t kSwizzleBits = 0xFFF;  // of a fetch's second word
constexpr uint32_t kMiniShift = 30;

// what binding a declaration leaves of a fetch: its registers, predicate and rounding
bool SameFetch(const uint32_t* a, const uint32_t* b) {
    constexpr uint32_t kKept[kFetchWords] = {0xC00FFFFF, 0xBFC0C000, 0x80000000};
    for (uint32_t i = 0; i < kFetchWords; i++) {
        if ((a[i] ^ b[i]) & kKept[i]) return false;
    }
    return true;
}

// the file's code with its fetches as D3D bound them, but for the constants, offsets and formats, which the
// translation leaves to the draw
void Bind(std::vector<uint32_t>& code, const BoundFetches& bound) {
    const std::vector<uint32_t> file = code;
    for (const BoundFetch& f : bound) {
        size_t at = size_t(f.at) * kFetchWords;
        size_t from = size_t(f.from) * kFetchWords;
        if (std::max(at, from) + kFetchWords > code.size()) continue;
        std::copy_n(&file[from], kFetchWords, &code[at]);
        uint32_t& w = code[at + 1];
        w = (w & ~(kSwizzleBits | 1u << kMiniShift)) | (f.swizzle & kSwizzleBits) | (f.mini & 1u) << kMiniShift;
    }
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

// cache\recipes_done.bin: what this start and earlier ones went through, each a ListKey or a hash over a DoneKey
class DoneList {
public:
    DoneList() {
        std::error_code ec;
        std::filesystem::create_directories(DonePath().parent_path(), ec);
        std::vector<char> bytes = ReadWhole(DonePath());
        for (size_t at = 0; at + sizeof(uint64_t) <= bytes.size(); at += sizeof(uint64_t)) {
            uint64_t key = 0;
            std::memcpy(&key, &bytes[at], sizeof(key));
            keys_.insert(key);
        }
        file_.open(DonePath(), std::ios::binary | std::ios::app);
    }
    bool Has(uint64_t key) {
        std::lock_guard lock(lock_);
        return keys_.contains(key);
    }
    void Add(uint64_t key) {
        std::lock_guard lock(lock_);
        if (keys_.insert(key).second) file_.write(reinterpret_cast<const char*>(&key), sizeof(key)).flush();
    }

private:
    std::mutex lock_;
    std::unordered_set<uint64_t> keys_;
    std::ofstream file_;
};

// never freed: build threads may still run at exit
DoneList& Done() {
    static DoneList* done = new DoneList;
    return *done;
}

// pipelines.txt, and its recipes by each of their shaders
struct List {
    std::vector<Recipe> recipes = ReadRecipeText(kPipelines).recipes;
    std::unordered_multimap<uint64_t, const Recipe*> by_shader;

    List() {
        for (const Recipe& r : recipes) {
            by_shader.emplace(r.vs, &r);
            if (r.ps) by_shader.emplace(r.ps, &r);
        }
    }
};

const List& Listed() {
    static const List* list = new List;  // never freed either
    return *list;
}

// fills a set, each version of a shader translated once
struct Translator {
    RecipeSet set;
    bool barycentrics = false;
    std::unordered_map<uint64_t, size_t> places;

    Translator(ShaderTarget target, bool barycentrics) : barycentrics(barycentrics) { set.target = target; }

    // the recipe's version of the shader, as a place in set.built
    size_t Place(const Recipe& r, ShaderStage stage, const std::vector<uint32_t>& file_code) {
        bool vertex = stage == ShaderStage::Vertex;
        uint64_t hash = vertex ? r.vs : r.ps;
        ShaderOptions opt = vertex ? r.vs_opt : r.ps_opt;
        opt.sampler_heap = set.target == ShaderTarget::Dxil;
        opt.barycentrics = barycentrics && !vertex;
        FetchLayouts layouts = vertex ? r.layouts : FetchLayouts{};
        BoundFetches bound = vertex ? r.bound : BoundFetches{};
        uint64_t key = Hash64(layouts.data(), layouts.size() * sizeof(FetchLayout), Hash64(&opt, sizeof(opt), hash));
        key = Hash64(bound.data(), bound.size() * sizeof(BoundFetch), key);
        auto [it, added] = places.emplace(key, set.built.size());
        if (added) {
            std::vector<uint32_t> code = file_code;
            Bind(code, bound);
            const wchar_t* profile = vertex ? L"vs_6_0" : opt.barycentrics ? L"ps_6_1" : L"ps_6_0";
            if (set.target == ShaderTarget::Dxbc) profile = vertex ? L"vs_5_0" : L"ps_5_0";
            ShaderInfo info;
            std::string hlsl = TranslateShader(stage, code.data(), code.size(), opt, info, set.target, layouts);
            set.built.push_back({profile, std::move(hlsl)});
        }
        return it->second;
    }
};

std::mutex g_made_lock;
GameShaders g_made;  // listed shaders the title made, which its files may lack; under g_made_lock

std::atomic<size_t> g_late_left = 0;   // listed shaders on their way to the build threads
std::atomic<size_t> g_late_built = 0;  // since the last time none were

void LateBuilt() {
    g_late_built++;
    if (--g_late_left) return;
    if (size_t n = g_late_built.exchange(0)) LOGR("Shaders: %zu listed ones built as the game made them", n);
}

}  // namespace

bool RecipeSet::Build(size_t i) {
    Built& b = built[i];
    return CompileHlsl(b.hlsl, b.profile, b.code, target);
}

bool RecipesDone(ShaderTarget target) { return Done().Has(ListKey(target)); }
void SetRecipesDone(ShaderTarget target) { Done().Add(ListKey(target)); }

RecipeSet TranslateRecipes(ShaderTarget target, bool barycentrics, const GameShaders& shaders) {
    Translator to(target, barycentrics);
    const std::vector<Recipe>& all = Listed().recipes;
    for (const Recipe& r : all) {
        if (!shaders.contains(r.vs) || (r.ps && !shaders.contains(r.ps))) continue;
        RecipeSet::Use u{to.Place(r, ShaderStage::Vertex, shaders.at(r.vs))};
        if (r.ps) u.ps = to.Place(r, ShaderStage::Pixel, shaders.at(r.ps));
        to.set.uses.push_back(u);
        to.set.recipes.push_back(r);
    }
    LOGR("Pipelines: %zu listed, the game's files have the shaders of %zu", all.size(), to.set.recipes.size());
    return std::move(to.set);
}

void BuildListed(std::vector<uint32_t> code) {
    Post([code = std::move(code)] {
        uint64_t hash = Hash64(code.data(), code.size() * 4);
        auto [first, last] = Listed().by_shader.equal_range(hash);
        if (first == last) return;
        {
            std::lock_guard lock(g_made_lock);
            g_made.try_emplace(hash, code);
        }
        app::Renderer renderer = app::Get().renderer;
        ShaderTarget target = TargetOf(renderer);
        uint64_t done = Hash64(&hash, sizeof(hash), DoneKey(target));
        if (Done().Has(done)) return;
        Translator to(target, Barycentrics(renderer));
        for (auto it = first; it != last; ++it) {
            const Recipe& r = *it->second;
            to.Place(r, r.vs == hash ? ShaderStage::Vertex : ShaderStage::Pixel, code);
        }
        auto set = std::make_shared<RecipeSet>(std::move(to.set));
        auto left = std::make_shared<std::atomic<size_t>>(set->built.size());
        g_late_left += set->built.size();
        // one job each, so a draw's own shader never waits for all of them
        for (size_t i = 0; i < set->built.size(); i++) {
            Post([set, left, done, i] {
                set->Build(i);
                if (--*left == 0) Done().Add(done);
                LateBuilt();
            });
        }
    });
}

void AddMade(GameShaders& shaders) {
    std::lock_guard lock(g_made_lock);
    shaders.insert(g_made.begin(), g_made.end());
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

void FindFileCode(Shader& s, const std::vector<uint32_t>& elements, const std::vector<uint32_t>& compiled) {
    constexpr uint32_t kIndex = 0xFFF;
    std::vector<uint32_t> file = s.code;
    BoundFetches bound;
    std::vector<bool> taken(elements.size());
    for (size_t i = 0; i < elements.size(); i++) {
        size_t at = elements[i] & kIndex;
        if ((at + 1) * kFetchWords > s.code.size()) return;
        const uint32_t* drawn = &s.code[at * kFetchWords];
        size_t j = 0;
        while (j < elements.size() && (taken[j] || !SameFetch(drawn, &compiled[j * kFetchWords]))) j++;
        if (j == elements.size()) return;
        taken[j] = true;
        bound.push_back({uint16_t(at), uint16_t(elements[j] & kIndex), uint16_t(drawn[1] & kSwizzleBits),
                         uint16_t(drawn[1] >> kMiniShift & 1)});
        std::copy_n(&compiled[i * kFetchWords], kFetchWords, &file[at * kFetchWords]);
    }
    s.file_hash = Hash64(file.data(), file.size() * 4);
    s.bound = std::move(bound);
}

void Record(Recipe r, const Shader& vs, const Shader* ps) {
    static Recorder* recorder = new Recorder;  // never freed: render threads may still run at exit
    r.vs = vs.file_hash ? vs.file_hash : vs.hash;
    r.bound = vs.bound;
    r.ps = ps ? ps->hash : 0;
    if (!ps) r.ps_opt = {};
    // the renderer's own
    for (ShaderOptions* o : {&r.vs_opt, &r.ps_opt}) o->sampler_heap = o->barycentrics = false;
    if (r.layouts.size() > kMaxLayouts) return;
    std::lock_guard lock(recorder->lock);
    if (!recorder->known.insert(KeyOf(r)).second) return;
    // one write, so a crash or another instance never splits a record
    RecipeRecord h{r.vs, r.ps, r.vs_opt, r.ps_opt, r.state, uint32_t(r.layouts.size()), uint32_t(r.bound.size())};
    std::vector<char> record;
    auto add = [&](const void* p, size_t n) {
        record.insert(record.end(), static_cast<const char*>(p), static_cast<const char*>(p) + n);
    };
    add(&h, sizeof(h));
    add(r.layouts.data(), r.layouts.size() * sizeof(FetchLayout));
    add(r.bound.data(), r.bound.size() * sizeof(BoundFetch));
    recorder->file.write(record.data(), std::streamsize(record.size())).flush();
}

}  // namespace gpu
