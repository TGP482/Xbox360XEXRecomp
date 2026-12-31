// xex_shaders: a title's shaders, translated and compiled for the three renderers into shader_cache.cpp. It uses the
// runtime's own shaders.cpp, recipes.cpp and compiler.cpp, so the game finds each by the HLSL it makes itself
#include <toml++/toml.hpp>

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/compiler.h"
#include "gpu/embedded.h"
#include "gpu/recipe_text.h"
#include "gpu/recipes.h"
#include "xdk/shader_files.h"
#include "xex/package.h"
#include "xex/xex.h"

namespace fs = std::filesystem;

namespace {

fs::path g_folder;  // the compiled shaders of earlier runs are in its cache folder
gpu::Embedded g_embedded;

}  // namespace

// what the runtime's files ask of the executable
std::filesystem::path app::ExeDir() { return g_folder; }
const gpu::Embedded& gpu::EmbeddedCache() { return g_embedded; }
void logx::Write(Level lv, const char* fmt, ...) {
    if (lv != Level::Error) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

namespace {

using gpu::ShaderTarget;

constexpr const char* kTargetNames[] = {"Direct3D 12", "Direct3D 11", "Vulkan"};

struct Args {
    std::string config, assets, xex, update, pipelines, folder, out;
    std::string microcode;  // what the title compiled itself, left by the game in its cache
    bool record = false;
};

std::vector<uint8_t> ReadFile(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// only on change, so nothing is compiled again
bool WriteFile(const fs::path& path, const std::string& text) {
    std::vector<uint8_t> old = ReadFile(path);
    if (old.size() == text.size() && !std::memcmp(old.data(), text.data(), text.size())) return true;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), std::streamsize(text.size()));
    return bool(f);
}

unsigned Threads() {
    constexpr uint64_t kBuildBytes = 256ull << 20;  // DXC's peak, with room
    MEMORYSTATUSEX m{sizeof(m)};
    uint64_t by_memory = GlobalMemoryStatusEx(&m) ? m.ullAvailPhys / kBuildBytes : 1;
    return unsigned(std::clamp<uint64_t>(by_memory, 1, std::max(std::thread::hardware_concurrency(), 1u)));
}

// a file of the game's folder, else of an arcade package there
bool ReadShaderFile(const fs::path& assets, std::string name, std::vector<uint8_t>& out) {
    out = ReadFile(assets / name);
    if (!out.empty()) return true;
    std::replace(name.begin(), name.end(), '/', '\\');
    for (const fs::path& game : xex::ArcadeGamesIn(assets)) {
        xex::Package package;
        std::string error;
        if (!package.Load(ReadFile(game), error)) continue;
        if (const xex::Package::File* f = package.Find(name)) {
            out = f->data;
            return true;
        }
    }
    return false;
}

// the image as the game loads it, with the title update when there is one
bool LoadImage(const Args& a, xex::Image& image) {
    std::vector<uint8_t> file;
    std::string error;
    if (!xex::ReadGameFile(a.xex, file)) error = "not found";
    if (!error.empty() || !image.Load(file, error)) {
        std::printf("%s: %s\n", a.xex.c_str(), error.c_str());
        return false;
    }
    if (a.update.empty()) return true;
    xex::Package package;
    if (!package.Load(ReadFile(a.update), error) ||
        !xex::ApplyUpdate(package, fs::path(a.xex).filename().string(), image, error)) {
        std::printf("%s: %s\n", a.update.c_str(), error.c_str());
        return false;
    }
    return true;
}

std::vector<uint64_t> Words(std::vector<uint8_t> bytes) {
    bytes.resize((bytes.size() + 7) / 8 * 8);
    std::vector<uint64_t> words(bytes.size() / 8);
    if (!bytes.empty()) std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

// the arrays of shader_cache.cpp, and the initializers naming them
struct Source {
    std::string arrays;

    std::string Add(const std::string& name, const std::vector<uint8_t>& bytes) {
        if (bytes.empty()) return "{}";
        std::vector<uint8_t> packed = gpu::Pack(bytes);
        std::vector<uint8_t> back;
        if (!gpu::Unpack(packed.data(), packed.size(), back, bytes.size()) || back != bytes) {
            throw std::runtime_error("the packed " + name + " does not read back");
        }
        arrays += "constexpr uint64_t " + name + "[] = {";
        char b[32];
        size_t i = 0;
        for (uint64_t v : Words(packed)) {
            std::snprintf(b, sizeof(b), "%s0x%llx,", i++ % 6 ? "" : "\n", static_cast<unsigned long long>(v));
            arrays += b;
        }
        arrays += "\n};\n";
        std::printf("%s: %.1f KB, packed %.1f KB\n", name.c_str(), double(bytes.size()) / 1024,
                    double(packed.size()) / 1024);
        return "{" + name + ", " + std::to_string(packed.size()) + ", " + std::to_string(bytes.size()) + "}";
    }
};

// by key, so the same shaders always make the same file
using Compiled = std::map<uint64_t, std::pair<uint64_t, std::vector<uint8_t>>>;

std::vector<uint8_t> Records(const Compiled& shaders) {
    std::vector<uint8_t> out;
    for (const auto& [key, shader] : shaders) {
        const auto& [check, code] = shader;
        const gpu::ShaderRecord r{key, check, uint32_t(code.size()), uint32_t(gpu::Hash64(code.data(), code.size()))};
        const auto* p = reinterpret_cast<const uint8_t*>(&r);
        out.insert(out.end(), p, p + sizeof(r));
        out.insert(out.end(), code.begin(), code.end());
    }
    return out;
}

// every shader the recipes and the game's files need, those of earlier runs taken from the folder's cache
void CompileAll(Compiled (&compiled)[gpu::kShaderTargets]) {
    std::vector<gpu::ShaderBuild> missing = gpu::Recipes::Shared().Builds(ShaderTarget::Dxil, true);
    if (!missing.empty()) std::printf("%zu shaders to compile for the three renderers\n", missing.size());
    std::fflush(stdout);
    std::atomic<size_t> next = 0;
    std::atomic<size_t> done = 0;
    std::atomic<size_t> failed = 0;
    std::vector<std::thread> threads;
    for (unsigned t = Threads(); t; t--) {
        threads.emplace_back([&] {
            for (size_t i; (i = next++) < missing.size();) {
                if (!missing[i].Run()) failed++;
                size_t n = ++done;
                if (n * 10 / missing.size() == (n - 1) * 10 / missing.size()) continue;
                std::printf("  %zu%%\n", n * 100 / missing.size());
                std::fflush(stdout);
            }
        });
    }
    for (std::thread& t : threads) t.join();
    if (failed) std::printf("%zu shaders did not compile, the game tries again when it draws\n", failed.load());

    for (const gpu::ShaderBuild& b : gpu::Recipes::Shared().Builds(ShaderTarget::Dxil, false)) {
        gpu::HlslKey key = gpu::KeyHlsl(b.hlsl, b.profile);
        std::vector<uint8_t> code;
        if (gpu::FindDxil(key, code, b.target)) compiled[size_t(b.target)][key.key] = {key.check, std::move(code)};
    }
}

int Build(const Args& a, const std::vector<std::string>& files, const std::string& recipes) {
    Compiled compiled[gpu::kShaderTargets];
    CompileAll(compiled);
    Source source;
    std::string table;
    for (size_t t = 0; t < gpu::kShaderTargets; t++) {
        std::printf("%s: %zu shaders\n", kTargetNames[t], compiled[t].size());
        table += "        " + source.Add("kShaders" + std::to_string(t), Records(compiled[t])) + ",\n";
    }
    std::string recipe_data = source.Add("kRecipes", {recipes.begin(), recipes.end()});
    std::string microcode = source.Add("kMicrocode", gpu::Recipes::Shared().OwnMicrocode());
    std::string names;
    for (const std::string& f : files) names += (names.empty() ? "R\"(" : ", R\"(") + f + ")\"";
    std::string cpp = "// Written by xex_shaders from the player's own game files: do not edit or publish\n"
                      "#include \"gpu/embedded.h\"\n\nnamespace gpu {\nnamespace {\n\n" + source.arrays +
                      "\n}  // namespace\n\nconst Embedded& EmbeddedCache() {\n    static const Embedded e = {\n"
                      "        {\n" + table + "        },\n        " + recipe_data + ",\n        " + microcode +
                      ",\n        {" + names + "},\n        " + (g_embedded.xex ? "true" : "false") + ",\n        " +
                      (gpu::g_half_pixel_offset ? "true" : "false") + ",\n    };\n    return e;\n}\n\n}  // namespace gpu\n";
    if (WriteFile(a.out, cpp)) return 0;
    std::printf("%s cannot be written\n", a.out.c_str());
    return 1;
}

int Run(const Args& a) {
    toml::table config = toml::parse_file(a.config);
    g_folder = fs::absolute(a.folder);
    gpu::g_half_pixel_offset = config["xex"]["half_pixel_offset"].value_or(false);

    std::vector<std::string> files;
    if (auto list = config["xex"]["shader_files"].as_array()) {
        for (const toml::node& n : *list) files.push_back(n.value_or(std::string()));
    }
    for (const std::string& name : files) {
        std::vector<uint8_t> file;
        if (ReadShaderFile(a.assets, name, file)) std::printf("%s: %zu shaders\n", name.c_str(), d3d::AddShaders(file));
        else std::printf("%s was not found, the game compiles its shaders\n", name.c_str());
    }
    xex::Image image;
    if (LoadImage(a, image)) {
        size_t found = d3d::AddShaders(image.memory);
        std::printf("%s: %zu shaders\n", fs::path(a.xex).filename().string().c_str(), found);
        g_embedded.xex = found != 0;
    }
    // the game does not record again what its executable has, so what earlier builds took is kept beside the source
    fs::path kept = a.record ? fs::path(config["xex"]["out"].value_or("generated/game")) : fs::path(a.out).parent_path();
    kept /= "microcode.bin";
    for (const fs::path& path : {fs::path(a.microcode), kept}) {
        std::vector<uint8_t> microcode = ReadFile(path);
        gpu::Recipes::Shared().AddMicrocode(microcode.data(), microcode.size());
    }

    std::vector<uint8_t> bytes = ReadFile(a.pipelines);
    std::string text(bytes.begin(), bytes.end());
    std::erase(text, '\r');
    gpu::RecipeText recipes = gpu::ReadRecipeText(text);
    if (a.record) {
        std::string now = gpu::WriteRecipeText(recipes, gpu::Recipes::Shared().All());
        std::printf("%zu recipes, %zu before\n", gpu::ReadRecipeText(now).recipes.size(), recipes.recipes.size());
        return WriteFile(a.pipelines, now) ? 0 : 1;
    }
    // Recipes reads them where the game does, in the executable's tables
    std::vector<uint8_t> packed = gpu::Pack({text.begin(), text.end()});
    std::vector<uint64_t> words = Words(packed);
    g_embedded.recipes = {words.data(), packed.size(), text.size()};
    size_t whole = gpu::Recipes::Shared().All().size();
    std::printf("%zu recipes, %zu with their shaders\n", recipes.recipes.size(), whole);
    if (whole < recipes.recipes.size()) {
        std::printf("the game compiles the others itself: play it, then build again to have them in the executable\n");
    }
    std::vector<uint8_t> all = gpu::Recipes::Shared().OwnMicrocode(true);
    if (!all.empty() && !WriteFile(kept, {all.begin(), all.end()})) {
        std::printf("%s cannot be written\n", kept.string().c_str());
    }
    return Build(a, files, text);
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    const std::map<std::string, std::string*> names = {
        {"--config", &a.config}, {"--assets", &a.assets}, {"--xex", &a.xex}, {"--update", &a.update},
        {"--pipelines", &a.pipelines}, {"--folder", &a.folder}, {"--microcode", &a.microcode}, {"--out", &a.out}};
    for (int i = 1; i < argc; i++) {
        auto it = names.find(argv[i]);
        if (!std::strcmp(argv[i], "--record")) a.record = true;
        else if (it != names.end() && i + 1 < argc) *it->second = argv[++i];
    }
    if (a.record) {
        auto or_else = [](std::string& s, std::string value) { if (s.empty()) s = std::move(value); };
        or_else(a.config, "config/game.toml");
        or_else(a.assets, "assets");
        or_else(a.xex, a.assets + "/default.xex");
        or_else(a.pipelines, "config/pipelines.txt");
        or_else(a.folder, fs::absolute(argv[0]).parent_path().string());
    }
    if (a.config.empty() || a.assets.empty() || a.xex.empty() || a.pipelines.empty() || a.folder.empty() ||
        (a.out.empty() && !a.record)) {
        std::printf("usage: xex_shaders --config <toml> --assets <folder> --xex <file> [--update <package>]\n"
                    "           --pipelines <txt> --folder <for its cache> [--microcode <microcode_all.bin>] --out <cpp>\n"
                    "       xex_shaders --record, from the project's folder with the game closed\n");
        return 1;
    }
    // the build's other work and the player's come first
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    try {
        return Run(a);
    } catch (const toml::parse_error& e) {
        std::printf("%s: %s\n", a.config.c_str(), std::string(e.description()).c_str());
    } catch (const std::exception& e) {
        std::printf("%s\n", e.what());
    }
    return 1;
}
