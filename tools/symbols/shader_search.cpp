#include "shader_search.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <thread>

#include "xex/package.h"

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kMaxFile = 64ull << 20;  // the game reads what is listed whole
constexpr uint64_t kMaxListed = 64ull << 20;
constexpr unsigned kMaxThreads = 4;

using Shaders = std::set<uint64_t>;
using Layouts = std::vector<d3d::ContainerLayout>;

struct GameFile {
    std::string name;  // from the game's folder, with /
    fs::path path;
    const std::vector<uint8_t>* data = nullptr;  // in a package
    uint64_t size = 0;
    Shaders shaders;
};

Shaders ShadersIn(const std::vector<uint8_t>& bytes, const Layouts& layouts) {
    Shaders found;
    auto shader = [&](d3d::ContainedShader&& s) {
        uint64_t h = 0xCBF29CE484222325ull;  // FNV-1a
        auto add = [&](uint32_t w) { h = (h ^ w) * 0x100000001B3ull; };
        add(s.vertex);
        add(uint8_t(s.vpos));
        add(uint32_t(s.code.size()));
        for (uint32_t w : s.code) add(w);
        for (uint32_t w : s.inputs) add(w);
        found.insert(h);
    };
    d3d::EachPart(bytes, [&](const std::vector<uint8_t>& part) {
        for (const d3d::ContainerLayout& l : layouts) d3d::EachContainer(part, l, shader);
    });
    return found;
}

// as the config, CMake and the executable's list can all hold it
bool Listable(const std::string& name) {
    return std::all_of(name.begin(), name.end(),
                       [](char c) { return c >= ' ' && c <= '~' && !std::strchr("\"\\[];#$()", c); });
}

std::vector<uint8_t> ReadFile(const fs::path& path, uint64_t size) {
    std::vector<uint8_t> bytes(size);
    std::ifstream f(path, std::ios::binary);
    f.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(size));
    bytes.resize(size_t(f.gcount()));
    return bytes;
}

std::vector<GameFile> FolderFiles(const fs::path& dir) {
    std::vector<GameFile> files;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code failed;
        if (!it->is_regular_file(failed)) continue;
        std::u8string name = it->path().lexically_relative(dir).generic_u8string();
        files.push_back({std::string(name.begin(), name.end()), it->path(), nullptr, it->file_size(failed), {}});
        if (failed) files.pop_back();
    }
    return files;
}

std::vector<GameFile> PackageFiles(const xex::Package& package) {
    std::vector<GameFile> files;
    for (const xex::Package::File& f : package.files) {
        std::string name = f.name;
        std::replace(name.begin(), name.end(), '\\', '/');
        files.push_back({name, {}, &f.data, f.data.size(), {}});
    }
    return files;
}

void Search(std::vector<GameFile>& files, const Layouts& layouts) {
    std::atomic<size_t> next = 0;
    std::vector<std::thread> threads;
    for (unsigned t = std::clamp(std::thread::hardware_concurrency(), 1u, kMaxThreads); t; t--) {
        threads.emplace_back([&] {
            for (size_t i; (i = next++) < files.size();) {
                GameFile& f = files[i];
                if (f.data) {
                    f.shaders = ShadersIn(*f.data, layouts);
                    continue;
                }
                std::vector<uint8_t> bytes = ReadFile(f.path, f.size);
                // a title update, or the game's own package beside its files
                if (!xex::IsPackage(bytes.data(), bytes.size())) f.shaders = ShadersIn(bytes, layouts);
            }
        });
    }
    for (std::thread& t : threads) t.join();
}

size_t New(const GameFile& f, const Shaders& have) {
    return size_t(std::count_if(f.shaders.begin(), f.shaders.end(), [&](uint64_t h) { return !have.count(h); }));
}

// the most new shaders for its bytes, each time
std::vector<std::string> Choose(std::vector<GameFile>& files, Shaders have) {
    std::vector<std::string> chosen;
    uint64_t listed = 0;
    for (;;) {
        const GameFile* best = nullptr;
        double best_rate = 0;
        for (const GameFile& f : files) {
            size_t fresh = New(f, have);
            double rate = double(fresh) / double(f.size + 4096);
            if (!fresh || listed + f.size > kMaxListed || !Listable(f.name) || rate <= best_rate) continue;
            best = &f;
            best_rate = rate;
        }
        if (!best) break;
        std::fprintf(stderr, "  %s: %zu shaders\n", best->name.c_str(), New(*best, have));
        have.insert(best->shaders.begin(), best->shaders.end());
        listed += best->size;
        chosen.push_back(best->name);
    }
    for (const GameFile& f : files) {
        if (size_t left = New(f, have)) {
            std::fprintf(stderr, "  not listed: %s, %zu more shaders\n", f.name.c_str(), left);
            have.insert(f.shaders.begin(), f.shaders.end());
        }
    }
    std::sort(chosen.begin(), chosen.end());
    return chosen;
}

}  // namespace

std::optional<std::vector<std::string>> FindShaderFiles(const fs::path& xex, const std::vector<uint8_t>& image,
                                                        const Layouts& layouts) {
    std::vector<GameFile> files;
    xex::Package package;
    std::error_code ec;
    if (fs::exists(xex, ec)) {
        files = FolderFiles(xex.parent_path());
    } else {
        std::string wanted = xex.filename().string();
        for (const fs::path& game : xex::ArcadeGamesIn(xex.parent_path())) {
            std::string error;
            if (package.Load(ReadFile(game, fs::file_size(game, ec)), error) && package.Find(wanted)) break;
            package = {};
        }
        files = PackageFiles(package);
    }
    if (files.empty()) return {};
    std::sort(files.begin(), files.end(), [](auto& a, auto& b) { return a.name < b.name; });
    size_t large = std::erase_if(files, [](const GameFile& f) { return f.size > kMaxFile; });
    std::fprintf(stderr, "  searching %zu game files for shaders ...\n", files.size());
    if (large) std::fprintf(stderr, "  %zu files over %llu MB are not searched\n", large, kMaxFile >> 20);
    Search(files, layouts);
    return Choose(files, ShadersIn(image, layouts));
}
