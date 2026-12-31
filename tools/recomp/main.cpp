#include <toml++/toml.hpp>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <tuple>

#include "analysis.h"
#include "codegen.h"
#include "import_names.h"
#include "kernel/crypto.h"
#include "update_map.h"
#include "xex/package.h"

namespace fs = std::filesystem;

// the options' paths, empty when not given
struct Paths {
    fs::path xdk;      // the SDK's xdk folder
    fs::path update;   // a title update package
    fs::path missing;  // the list of what the game still needs
};

static uint32_t ParseAddr(std::string_view s) { return uint32_t(std::stoul(std::string(s), nullptr, 0)); }

static std::optional<int64_t> Num(const toml::table* t, const char* key) {
    return t ? (*t)[key].value<int64_t>() : std::nullopt;
}

// "ret" or an address, as a number or a string
static bool ParseExit(const toml::node* n, Hook::Exit& e) {
    if (!n) return true;
    e.set = true;
    if (auto i = n->value<int64_t>()) {
        e.to = uint32_t(*i);
        return true;
    }
    auto s = n->value<std::string>();
    if (!s) return false;
    if (*s == "ret") {
        e.ret = true;
        return true;
    }
    try {
        e.to = ParseAddr(*s);
    } catch (...) {
        return false;
    }
    return true;
}

static bool LoadXex(const toml::table& t, Config& cfg) {
    auto x = t["xex"];
    if (auto v = x["path"].value<std::string>()) cfg.xex_path = *v;
    if (auto v = x["title"].value<int64_t>()) cfg.title = uint32_t(*v);
    if (auto v = x["entry"].value<int64_t>()) cfg.entry = uint32_t(*v);
    if (auto a = x["trace"].as_array())
        for (auto& i : *a) cfg.trace.insert(uint32_t(i.value_or(int64_t(0))));
    if (auto v = x["out"].value<std::string>()) cfg.out_dir = *v;
    if (auto v = x["library"].value<std::string>()) cfg.library = *v;
    if (auto v = x["partitions"].value<int64_t>()) cfg.partitions = uint32_t(*v);
    if (auto v = x["gap_fill"].value<bool>()) cfg.gap_fill = *v;
    if (auto v = x["pointer_seeds"].value<bool>()) cfg.pointer_seeds = *v;
    if (auto a = x["code_sections"].as_array())
        for (auto& i : *a)
            if (auto s = i.value<std::string>()) cfg.code_sections.push_back(*s);
    if (auto v = x["release_of"].value<std::string>()) cfg.release_of = *v;
    if (auto a = x["releases"].as_array())
        for (auto& i : *a)
            if (auto s = i.value<std::string>()) cfg.releases.push_back(*s);
    if (auto a = x["modules"].as_array())
        for (auto& i : *a)
            if (auto s = i.value<std::string>()) cfg.modules.push_back(*s);
    if (auto v = x["module_partitions"].value<int64_t>()) cfg.module_partitions = uint32_t(*v);
    if (auto a = x["data_ranges"].as_array())
        for (auto& i : *a)
            if (auto r = i.as_array(); r && r->size() == 2)
                cfg.data_ranges.push_back({uint32_t(r->get(0)->value<int64_t>().value_or(0)),
                                           uint32_t(r->get(1)->value<int64_t>().value_or(0))});
    return true;
}

static void LoadNames(const toml::table& t, Config& cfg) {
    if (auto f = t["functions"].as_table())
        for (auto& [k, v] : *f) cfg.functions[ParseAddr(k.str())] = v.value<std::string>().value_or("");
    for (auto [key, out] : {std::pair{"symbols", &cfg.symbols}, std::pair{"data", &cfg.data}})
        if (auto f = t[key].as_table())
            for (auto& [k, v] : *f) (*out)[std::string(k.str())] = uint32_t(v.value<int64_t>().value_or(0));
    if (auto f = t["layout"].as_table())
        for (auto& [k, v] : *f)
            if (auto i = v.value<int64_t>()) cfg.layout[std::string(k.str())] = uint32_t(*i);
}

// [update.addresses] base = update, for what the recompiler cannot match
static bool LoadAddresses(const toml::table& t, Update& update) {
    for (auto& [k, v] : t) {
        auto to = v.value<int64_t>();
        if (!to) return false;
        try {
            update.addresses[ParseAddr(k.str())] = uint32_t(*to);
        } catch (...) {
            return false;
        }
    }
    return true;
}

// [update.data] name = value, a [data] value the update changes
static bool LoadUpdateData(const toml::table& t, Update& update) {
    for (auto& [k, v] : t) {
        auto value = v.value<int64_t>();
        if (!value) return false;
        update.data[std::string(k.str())] = uint32_t(*value);
    }
    return true;
}

// entries naming the same package, such as one per included file, merge
static Update& UpdateFor(Config& cfg, const std::string& sha1) {
    for (Update& u : cfg.updates)
        if (u.sha1 == sha1) return u;
    return cfg.updates.emplace_back(Update{sha1, {}, {}});
}

static bool LoadUpdates(const toml::table& t, Config& cfg) {
    auto a = t["update"].as_array();
    if (!a) return true;
    for (auto& e : *a) {
        auto u = e.as_table();
        auto sha1 = u ? (*u)["sha1"].value<std::string>() : std::nullopt;
        if (!sha1) return false;
        Update& update = UpdateFor(cfg, *sha1);
        auto addresses = (*u)["addresses"].as_table();
        if (addresses && !LoadAddresses(*addresses, update)) return false;
        auto data = (*u)["data"].as_table();
        if (data && !LoadUpdateData(*data, update)) return false;
    }
    return true;
}

static bool LoadHooks(const toml::table& t, Config& cfg) {
    if (auto a = t["hook"].as_array())
        for (auto& e : *a) {
            auto h = e.as_table();
            auto at = Num(h, "at");
            auto call = h ? (*h)["call"].value<std::string>() : std::nullopt;
            Hook k;
            if (!at || !call || !ParseExit(h->get("on_true"), k.on_true) || !ParseExit(h->get("on_false"), k.on_false))
                return false;
            k.at = uint32_t(*at);
            k.call = *call;
            k.after = (*h)["after"].value_or(false);
            if (auto regs = (*h)["regs"].as_array()) {
                k.regs.emplace();
                for (auto& r : *regs) {
                    auto name = r.value<std::string>();
                    if (!name) return false;
                    k.regs->push_back(*name);
                }
            }
            cfg.hooks.emplace(k.at, k);
        }
    return true;
}

static bool LoadOverrides(const toml::table& t, Config& cfg) {
    if (auto a = t["function"].as_array())
        for (auto& e : *a) {
            auto at = Num(e.as_table(), "at");
            if (!at) return false;
            cfg.functions.emplace(uint32_t(*at), "");
            cfg.function_ends[uint32_t(*at)] = uint32_t(Num(e.as_table(), "end").value_or(0));
        }
    if (auto a = t["switch"].as_array())
        for (auto& e : *a) {
            auto h = e.as_table();
            auto at = Num(h, "at");
            auto ts = h ? (*h)["targets"].as_array() : nullptr;
            if (!at || !ts || ts->empty()) return false;
            auto& v = cfg.switches[uint32_t(*at)];
            v.clear();
            for (auto& x : *ts) {
                auto i = x.value<int64_t>();
                if (!i) return false;
                v.push_back(uint32_t(*i));
            }
        }
    return true;
}

// Keys beyond [xex], [functions], [symbols], [data] and [layout]:
//   [xex] data_ranges = [[lo, hi], ...]  words in code sections that are never code, hi exclusive
//   [xex] trace = [address, ...]  log each call of these functions (caller, arguments) and its r3
//   [[hook]] at, call, after, on_true, on_false  call a host function before or after a guest instruction;
//     on_true/on_false make it return bool and name "ret" or an instruction of the same function to jump to;
//     regs names every register it reads or writes, so only those are stored and reloaded around it
//   [[function]] at, end  an entry decoded no further than end (exclusive)
//   [[switch]] at, targets  the targets of a bctr, replacing table detection
//   [xex] xdk = build  includes <--xdk folder>/<build>/layout.toml
//   [xex] releases = ["<config>", ...]  other releases the executable runs; XDK_ values come from the DLL
//   [xex] release_of = "<config>"  this config is a release of that one: its names, at this image's addresses
//   [xex] modules = ["<path>", ...]  the title's own DLLs, paths from the xex's folder: --module builds one of them,
//     in module_partitions files
//   [[update]] sha1, [update.addresses], [update.data]  a title update package the image may be built patched with
//     (--update); [update.data] replaces [data] values the update changed, which addresses cannot show
static bool LoadConfig(const fs::path& path, Config& cfg, const fs::path& xdk_dir) {
    toml::table t;
    try {
        t = toml::parse_file(path.string());
    } catch (const toml::parse_error& e) {
        std::fprintf(stderr, "%s: %s\n", path.string().c_str(), std::string(e.description()).c_str());
        return false;
    }
    if (auto v = t["xex"]["xdk"].value<int64_t>()) {
        fs::path layout = xdk_dir / std::to_string(*v) / "layout.toml";
        if (xdk_dir.empty() || !fs::exists(layout)) {
            std::fprintf(stderr, "%s: [xex] xdk = %lld needs --xdk <the SDK's xdk folder> holding %lld/layout.toml\n",
                         path.string().c_str(), (long long)*v, (long long)*v);
            return false;
        }
        if (!LoadConfig(layout, cfg, xdk_dir)) return false;
    }
    if (auto includes = t["includes"].as_array())
        for (auto& i : *includes)
            if (auto s = i.value<std::string>())
                if (!LoadConfig(path.parent_path() / *s, cfg, xdk_dir)) return false;
    LoadXex(t, cfg);
    LoadNames(t, cfg);
    if (!LoadHooks(t, cfg) || !LoadOverrides(t, cfg) || !LoadUpdates(t, cfg)) {
        std::fprintf(stderr, "%s: bad [[hook]], [[function]], [[switch]] or [[update]] entry\n", path.string().c_str());
        return false;
    }
    for (auto& [name, va] : cfg.symbols)
        if (va) cfg.functions.emplace(va, name);
    return true;
}

// every key of the SDK's XDK layouts and the config's own, sorted: the order of the DLL's PPCLayout
static std::vector<std::string> LayoutKeys(const fs::path& xdk_dir, const Config& cfg) {
    std::set<std::string> keys;
    for (auto& [name, v] : cfg.layout) keys.insert(name);
    std::error_code ec;
    for (auto& e : fs::directory_iterator(xdk_dir, ec)) {
        try {
            toml::table t = toml::parse_file((e.path() / "layout.toml").string());
            if (auto f = t["layout"].as_table())
                for (auto& [k, v] : *f) keys.insert(std::string(k.str()));
        } catch (const toml::parse_error&) {
        }
    }
    return {keys.begin(), keys.end()};
}

// config/missed.txt, as the executable wrote it (runtime/cpu/dispatch.cpp)
static void LoadMissed(const fs::path& path, Config& cfg) {
    std::ifstream f(path);
    uint32_t entry = 0;
    uint32_t va = 0;
    while (f >> std::hex >> entry >> va) cfg.missed.emplace(entry, va);
}

// overrides that analysis could not apply are config mistakes
static bool CheckOverrides(const Analysis& an) {
    bool ok = true;
    for (auto& [entry, va] : an.cfg.missed)
        if (entry == an.img.entry && !an.functions.count(va))
            std::fprintf(stderr, "missed.txt: %08X is not code, the game called a bad pointer\n", va);
    for (auto& [at, end] : an.cfg.function_ends)
        if (!an.functions.count(at) || (end && end <= at)) {
            std::fprintf(stderr, "[[function]] %08X: not decodable code or end not above it\n", at);
            ok = false;
        }
    for (auto& [at, targets] : an.cfg.switches)
        if (!an.jump_tables.count(at)) {
            std::fprintf(stderr, "[[switch]] %08X: not a bctr reached by any function\n", at);
            ok = false;
        }
    // runs as an indirect jump: fine through a table of functions, a trap naming the target inside one
    for (uint32_t at : an.unresolved)
        std::fprintf(stderr, "bctr at %08X: table not understood, a [[switch]] gives its targets if it jumps inside its function\n", at);
    return ok;
}

// the game's host overrides by address, PPC_FUNC(sub_X) anywhere in its sources, and the list the build left
// beside the config for the executable's own recompile, which has no sources
// src/<dir> holds the hooks of the image whose [xex] out is generated/<dir>, so another image's folder is skipped
static std::set<std::string> OtherImageDirs(const fs::path& cfg_path, const Config& cfg) {
    std::set<std::string> dirs;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(cfg_path.parent_path(), ec)) {
        if (e.path().extension() != ".toml") continue;
        try {
            toml::table t = toml::parse_file(e.path().string());
            std::optional<std::string> out = t["xex"]["out"].value<std::string>();
            if (out && !t["xex"]["release_of"] && *out != cfg.out_dir) dirs.insert(fs::path(*out).filename().string());
        } catch (const toml::parse_error&) {
        }
    }
    return dirs;
}

static void FindOverrides(const fs::path& src, const fs::path& cfg_path, Config& cfg) {
    static const std::string kOverride = "PPC_FUNC(sub_";
    std::ifstream saved(cfg_path.parent_path() / (cfg_path.stem().string() + ".overrides"));
    for (uint32_t va; saved >> std::hex >> va;) cfg.overridden.insert(va);
    if (!fs::is_directory(src)) return;
    std::set<std::string> others = OtherImageDirs(cfg_path, cfg);
    for (auto& e : fs::recursive_directory_iterator(src)) {
        if (!e.is_regular_file()) continue;
        if (others.count(e.path().lexically_relative(src).begin()->string())) continue;
        std::ifstream f(e.path(), std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(f)), {});
        for (size_t at = text.find(kOverride); at != std::string::npos; at = text.find(kOverride, at + 1)) {
            std::string hex = text.substr(at + kOverride.size(), 8);
            if (hex.size() == 8 && hex.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
                cfg.overridden.insert(uint32_t(std::stoul(hex, nullptr, 16)));
        }
    }
}

// the first argument of each use of a macro in the host's sources
static std::set<std::string> MacroArguments(const fs::path& sources, const std::string& macro) {
    std::set<std::string> arguments;
    for (auto& e : fs::recursive_directory_iterator(sources)) {
        if (e.path().extension() != ".cpp") continue;
        std::ifstream f(e.path(), std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(f)), {});
        for (size_t at = text.find(macro); at != std::string::npos; at = text.find(macro, at + 1)) {
            size_t argument = at + macro.size();
            arguments.insert(text.substr(argument, text.find_first_of(",)", argument) - argument));
        }
    }
    return arguments;
}

// the named functions the host's sources replace, whose recompiled bodies never run
static std::set<uint32_t> ReplacedByHost(const fs::path& sources, const Config& cfg) {
    std::set<uint32_t> replaced;
    for (std::string macro : {"HLE_FUNC(", "PPC_FUNC(GUEST("})
        for (const std::string& name : MacroArguments(sources, macro))
            if (auto symbol = cfg.symbols.find(name); symbol != cfg.symbols.end() && symbol->second)
                replaced.insert(symbol->second);
    return replaced;
}

// library and ordinal
static std::set<std::pair<std::string, uint32_t>> HostExports(const fs::path& sources) {
    std::set<std::pair<std::string, uint32_t>> exports;
    for (auto [macro, library] : {std::pair{"KERNEL_EXPORT(", "xboxkrnl.exe"}, std::pair{"XAM_EXPORT(", "xam.xex"},
                                  std::pair{"XBDM_EXPORT(", "xbdm.xex"}})
        for (const std::string& ordinal : MacroArguments(sources, macro)) exports.emplace(library, ParseAddr(ordinal));
    return exports;
}

// Kernel exports only reached through what the host never starts: the file system driver a title brings for its utility
// drive, which mounts as a plain folder, and transfers of USB devices, of which it has none.
static bool NeverStarted(const Function& import) {
    static const std::set<uint32_t> ordinals = {0x34, 0x35, 0x37, 0x39, 0x3B, 0x41, 0x45, 0x47,
                                                0x109, 0x6D, 0x7A, 0x2B1, 0x2E1};
    return import.library == "xboxkrnl.exe" && ordinals.count(import.ordinal);
}

static std::string Callers(const HostNeed& need) {
    std::string text = ", called by";
    for (uint32_t c : need.callers) text += Fmt(" %08X", c);
    return text + "\n";
}

// XamShowKeyboardUI (xam.xex 0x2C1), without the name when it is not known
static std::string ImportName(const Function& import) {
    std::string ordinal = import.library + Fmt(" 0x%X", import.ordinal);
    auto name = kImportNames.find({import.library, import.ordinal});
    return name == kImportNames.end() ? ordinal : name->second + (" (" + ordinal + ")");
}

// the SDK's runtime folder, empty on the player's PC, which has no SDK
static fs::path HostSources(const Paths& paths) {
    fs::path sources = paths.xdk.parent_path() / "runtime";
    return fs::is_directory(sources / "xdk") ? sources : fs::path();
}

// prints a report and adds it to the list the build shows again at its end
static void Report(const std::string& text, const Paths& paths) {
    std::fputs(text.c_str(), stderr);
    if (!paths.missing.empty()) std::ofstream(paths.missing, std::ios::app) << text;
}

// what the image may reach that the host does not have
static void ReportHostNeeds(const Analysis& an, const Paths& paths, const std::string& image) {
    fs::path sources = HostSources(paths);
    if (sources.empty()) return;
    std::string hardware;
    std::string imports;
    std::set<std::pair<std::string, uint32_t>> exports = HostExports(sources);
    for (const HostNeed& need : an.HostNeeds(ReplacedByHost(sources, an.cfg))) {
        const Function& f = an.functions.at(need.function);
        if (need.reg) {
            const char* what = need.reg >> 16 == 0x7FEA ? "XMA decoder" : "GPU register";
            hardware += Fmt("  %08X, %s %08X", need.function, what, need.reg) + Callers(need);
        } else if (!exports.count({f.library, f.ordinal}) && !NeverStarted(f)) {
            imports += "  " + ImportName(f) + Callers(need);
        }
    }
    std::string report;
    if (!hardware.empty()) {
        report += image + ": library code that uses the console's hardware itself, the game crashes if it runs. Name "
                          "its functions in [symbols]:\n" + hardware;
    }
    if (!imports.empty())
        report += image + ": console functions the SDK does not have yet, the game crashes if it calls one:\n" + imports;
    Report(report, paths);
}

static bool ReadFile(const fs::path& path, std::vector<uint8_t>& data) {
    if (xex::ReadGameFile(path, data)) return true;
    std::fprintf(stderr, "cannot open %s\n", path.string().c_str());
    return false;
}

static bool ReadImage(const fs::path& path, xex::Image& img) {
    std::vector<uint8_t> data;
    if (!ReadFile(path, data)) return false;
    std::string err;
    if (!img.Load(data, err)) {
        std::fprintf(stderr, "%s: %s\n", path.string().c_str(), err.c_str());
        return false;
    }
    return true;
}

// the [[update]] naming the package, null when none does
static const Update* FindUpdate(const std::vector<uint8_t>& package, const Config& cfg) {
    std::string sha1 = crypto::Sha1Hex(package);
    for (const Update& u : cfg.updates)
        if (u.sha1 == sha1) return &u;
    return nullptr;
}

// each updated function that is a moved base function keeps the base name, so the host overrides still bind; returns
// the overrides left without one
static Unmatched NameFunctions(const Analysis& base, const Analysis& updated, const UpdateMap& map,
                               std::unordered_map<uint32_t, uint32_t>& names) {
    std::set<uint32_t> named;
    for (auto& [va, f] : updated.functions) {
        std::optional<uint32_t> from = map.BaseCode(va);
        if (!from || !base.functions.count(*from)) continue;
        // only the copy the base function moved to: another may merely start with the same instructions
        if (map.Code(*from) != va) continue;
        names[va] = *from;
        named.insert(*from);
    }
    Unmatched missing;
    for (uint32_t va : base.cfg.overridden)
        if (base.functions.count(va) && !named.count(va)) missing.emplace(va, Fmt("host override sub_%08X", va));
    return missing;
}

// the lines [update.addresses] needs, to paste and fill in
static void ReportUnmatched(const Unmatched& missing, const Paths& paths, const std::string& image) {
    std::string report = image + ": " + paths.update.filename().string() + " can't be built in yet, these addresses have "
                         "no match. Add where it moved each one to [update.addresses]:\n";
    for (auto& [va, what] : missing) report += Fmt("  0x%08X =   # ", va) + what + "\n";
    Report(report, paths);
}

// [data] values that are no addresses, such as field offsets: an update may change them and nothing shows it
static void ReportOffsets(const Analysis& base, const Paths& paths, const std::string& image) {
    std::string offsets;
    for (auto& [name, value] : base.cfg.data)
        if (value && !base.img.Contains(value)) offsets += Fmt("  %s = 0x%X\n", name.c_str(), value);
    if (offsets.empty()) return;
    Report(image + ": check these [data] offsets against the title update, set the ones it changed in [update.data]:\n" +
           offsets, paths);
}

enum class UpdateBuild { kDone, kFailed, kUnmatched };

// The image as the console runs it with the title update installed, recompiled from the base image's config: its
// addresses moved where the update keeps them, the executable's side unchanged.
static UpdateBuild BuildUpdated(const Analysis& base, const Update& update, const std::vector<uint8_t>& data,
                                const Paths& paths, const fs::path& xex_path, const fs::path& out_dir) {
    xex::Package package;
    xex::Image updated = base.img;
    std::string err;
    if (!package.Load(data, err) || !xex::ApplyUpdate(package, xex_path.filename().string(), updated, err)) {
        std::fprintf(stderr, "%s: %s\n", paths.update.string().c_str(), err.c_str());
        return UpdateBuild::kFailed;
    }
    std::fprintf(stderr, "%s: title update %s, entry %08X\n", xex_path.filename().string().c_str(),
                 paths.update.filename().string().c_str(), updated.entry);
    UpdateMap map(base.img, updated);
    for (auto& [from, to] : update.addresses) map.Set(from, to);
    Config cfg;
    if (update.data.empty()) ReportOffsets(base, paths, xex_path.filename().string());
    Unmatched missing = Translate(base.cfg, base.img, map, cfg);
    for (uint32_t va : base.cfg.overridden)
        if (base.functions.count(va) && !map.Code(va)) missing.emplace(va, Fmt("host override sub_%08X", va));
    if (!missing.empty()) {
        ReportUnmatched(missing, paths, xex_path.filename().string());
        return UpdateBuild::kUnmatched;
    }
    for (auto& [name, value] : update.data) {
        if (!cfg.data.count(name)) {
            std::fprintf(stderr, "update: [update.data] %s is not in [data]\n", name.c_str());
            return UpdateBuild::kFailed;
        }
        cfg.data[name] = value;
    }
    Analysis an(updated, cfg);
    an.Run();
    if (!CheckOverrides(an)) return UpdateBuild::kFailed;
    ReportHostNeeds(an, paths, xex_path.filename().string() + " with its title update");
    Canonical canon{&base.cfg, {}, update.sha1, {}};
    for (auto& [va, f] : base.functions) canon.stubs.push_back(va);
    missing = NameFunctions(base, an, map, canon.names);
    if (!missing.empty()) {
        ReportUnmatched(missing, paths, xex_path.filename().string());
        return UpdateBuild::kUnmatched;
    }
    return CodeGen(an, out_dir, &canon).Run() ? UpdateBuild::kDone : UpdateBuild::kFailed;
}

// A release takes the base config's names: each function named in both is called by its base address, every base
// name has a slot, 0 where the release has none. The executable binds to it by those names only.
static bool MatchNames(const Config& base, Config& cfg, std::unordered_map<uint32_t, uint32_t>& names) {
    bool ok = true;
    for (auto [mine, theirs, what] : {std::tuple{&cfg.symbols, &base.symbols, "[symbols]"},
                                      std::tuple{&cfg.data, &base.data, "[data]"}}) {
        for (auto& [name, va] : *mine)
            if (!theirs->count(name)) {
                std::fprintf(stderr, "%s %s: not in the base config\n", what, name.c_str());
                ok = false;
            }
        for (auto& [name, va] : *theirs)
            if (mine->emplace(name, 0).second) std::fprintf(stderr, "%s %s: not in this release\n", what, name.c_str());
    }
    if (!ok) return false;
    for (auto& [name, va] : cfg.symbols) {
        uint32_t to = base.symbols.at(name);
        if (!va || !to) continue;
        auto [at, fresh] = names.emplace(va, to);
        if (!fresh && at->second != to) {
            std::fprintf(stderr, "[symbols] %s: %08X already has another base function's name\n", name.c_str(), va);
            ok = false;
        }
    }
    std::set<std::string> calls;
    for (auto& [at, h] : base.hooks) calls.insert(h.call);
    for (auto& [at, h] : cfg.hooks)
        if (!calls.count(h.call)) {
            std::fprintf(stderr, "[[hook]] %s: the executable has no such hook, the base config names none\n",
                         h.call.c_str());
            ok = false;
        }
    std::set<uint32_t> named;
    for (auto& [name, va] : base.symbols) named.insert(va);
    for (uint32_t va : base.overridden)
        if (!named.count(va)) {
            std::fprintf(stderr, "host override sub_%08X: a release needs it named in [symbols]\n", va);
            ok = false;
        }
    return ok;
}

// [xex] release_of: another release of the game, built as the executable made from the base config sees it. The base
// image's functions come from the list its build left beside the config.
static bool BuildRelease(Config& cfg, const fs::path& cfg_path, const fs::path& xdk_dir, const fs::path& src,
                         const xex::Image& img, const fs::path& out_dir) {
    Config base;
    fs::path base_path = cfg_path.parent_path() / cfg.release_of;
    if (!LoadConfig(base_path, base, xdk_dir)) return false;
    for (auto& [name, va] : base.symbols)
        if (va) base.overridden.insert(va);
    fs::path beside = base_path.parent_path() / base_path.stem();
    FindOverrides(src, base_path, base);
    Canonical canon{&base, {}, "", {}};
    std::ifstream stubs(beside.string() + ".stubs");
    for (uint32_t va; stubs >> std::hex >> va;) canon.stubs.push_back(va);
    if (canon.stubs.empty()) {
        std::fprintf(stderr, "%s.stubs: missing, the base image's build writes it\n", beside.string().c_str());
        return false;
    }
    // the sources' PPC_FUNC(sub_X) that name no base function, such as one in a comment
    std::set<uint32_t> functions(canon.stubs.begin(), canon.stubs.end());
    std::erase_if(base.overridden, [&](uint32_t va) { return !functions.count(va); });
    if (!MatchNames(base, cfg, canon.names)) return false;
    if (xdk_dir.empty()) {
        std::fprintf(stderr, "%s: [xex] release_of needs --xdk <the SDK's xdk folder>\n", cfg_path.string().c_str());
        return false;
    }
    base.layout_keys = cfg.layout_keys = LayoutKeys(xdk_dir, base);
    for (auto& [name, va] : cfg.symbols)
        if (va) cfg.overridden.insert(va);
    Analysis an(img, cfg);
    an.Run();
    if (!CheckOverrides(an)) return false;
    fs::create_directories(out_dir);
    return CodeGen(an, out_dir, &canon).Run();
}

// A DLL of the title's own that XexLoadImage loads, recompiled into a DLL of its own. The config's names are the
// title's, so it takes none.
static bool BuildModule(const Config& title, const Paths& paths, const fs::path& xex_path, const fs::path& out_dir) {
    xex::Image img;
    if (!ReadImage(xex_path, img)) return false;
    std::fprintf(stderr, "%s: entry %08X base %08X\n", xex_path.filename().string().c_str(), img.entry, img.base);
    Config cfg;
    cfg.library = xex_path.filename().string();
    cfg.partitions = title.module_partitions;
    cfg.missed = title.missed;
    Analysis an(img, cfg);
    an.Run();
    if (!CheckOverrides(an)) return false;
    ReportHostNeeds(an, paths, xex_path.filename().string());
    fs::create_directories(out_dir);
    return CodeGen(an, out_dir, nullptr, true).Run();
}

int main(int argc, char** argv) {
    std::vector<std::string> args;
    Paths paths;
    const std::map<std::string, fs::path*> options = {
        {"--xdk", &paths.xdk}, {"--update", &paths.update}, {"--missing", &paths.missing}};
    bool usage = false;
    bool module = false;
    for (int i = 1; i < argc; i++) {
        auto option = options.find(argv[i]);
        if (!std::strcmp(argv[i], "--module")) module = true;
        else if (option == options.end()) args.push_back(argv[i]);
        else if (++i >= argc) usage = true;
        else *option->second = argv[i];
    }
    if (args.empty() || usage || (module && args.size() != 3)) {
        std::fprintf(stderr, "usage: xex_recomp <config.toml> [xex override] [out override] [--xdk <SDK xdk folder>] "
                             "[--update <title update package>] [--missing <list>]\n"
                             "       xex_recomp <config.toml> <title DLL> <out> --module [--xdk <SDK xdk folder>] "
                             "[--missing <list>]\n");
        return 1;
    }
    Config cfg;
    fs::path cfg_path = args[0];
    if (!LoadConfig(cfg_path, cfg, paths.xdk)) return 1;
    LoadMissed(cfg_path.parent_path() / "missed.txt", cfg);
    if (!paths.missing.empty()) std::ofstream{paths.missing};  // starts empty
    if (module) return BuildModule(cfg, paths, args[1], args[2]) ? 0 : 1;
    if (!cfg.releases.empty()) {
        if (paths.xdk.empty()) {
            std::fprintf(stderr, "%s: [xex] releases needs --xdk <the SDK's xdk folder>\n", args[0].c_str());
            return 1;
        }
        cfg.layout_keys = LayoutKeys(paths.xdk, cfg);
    }
    if (cfg.library.empty()) {
        std::fprintf(stderr, "%s: [xex] needs library = \"<exe>.dll\", the game code DLL the executable loads\n",
                     args[0].c_str());
        return 1;
    }
    fs::path root = cfg_path.parent_path().parent_path();  // the config sits in <game>/config
    fs::path xex_path = args.size() > 1 ? fs::path(args[1]) : root / cfg.xex_path;
    xex::Image img;
    if (!ReadImage(xex_path, img)) return 1;
    std::fprintf(stderr, "%s: title %08X entry %08X base %08X\n", xex_path.filename().string().c_str(), img.title_id,
                 img.entry, img.base);
    if ((cfg.title && cfg.title != img.title_id) || (cfg.entry && cfg.entry != img.entry)) {
        if (!cfg.releases.empty()) {
            std::fprintf(stderr, "%s builds from title %08X entry %08X: put that release in assets to build, the "
                                 "executable compiles the other releases when it first starts them\n",
                         args[0].c_str(), cfg.title, cfg.entry);
            return 1;
        }
        std::fprintf(stderr, "%s was written for title %08X entry %08X, not this image: delete it so build.bat writes a new one\n",
                     args[0].c_str(), cfg.title, cfg.entry);
        return 1;
    }
    fs::path out_dir = args.size() > 2 ? fs::path(args[2]) : root / cfg.out_dir;
    if (!cfg.release_of.empty()) return BuildRelease(cfg, cfg_path, paths.xdk, root / "src", img, out_dir) ? 0 : 1;
    for (auto& [name, va] : cfg.symbols)
        if (va) cfg.overridden.insert(va);
    FindOverrides(root / "src", cfg_path, cfg);
    Analysis an(img, cfg);
    an.Run();
    if (!CheckOverrides(an)) return 1;
    ReportHostNeeds(an, paths, xex_path.filename().string());
    fs::create_directories(out_dir);
    std::ofstream list(out_dir / "overrides.txt");
    for (uint32_t va : cfg.overridden) list << std::hex << va << "\n";
    // the executable checks the game it finds is this image
    std::vector<uint8_t> xex_bytes;
    if (!ReadFile(xex_path, xex_bytes)) return 1;
    std::string sha1 = crypto::Sha1Hex(xex_bytes);
    std::ofstream(out_dir / "image_sha1.cpp") << "extern const char kImageSha1[] = \"" << sha1 << "\";\n";
    std::vector<uint8_t> package;
    if (!paths.update.empty() && !ReadFile(paths.update, package)) return 1;
    const Update* update = package.empty() ? nullptr : FindUpdate(package, cfg);
    if (update) {
        UpdateBuild built = BuildUpdated(an, *update, package, paths, xex_path, out_dir);
        if (built == UpdateBuild::kDone) return 0;
        // the player's executable asked for the update, code without it would not fit the patched memory
        if (built == UpdateBuild::kFailed || HostSources(paths).empty()) return 1;
        std::fprintf(stderr, "%s: built without it\n", paths.update.string().c_str());
        // not in IMAGE_UPDATES either, so the executable leaves the package alone
        std::erase_if(cfg.updates, [sha1 = update->sha1](const Update& u) { return u.sha1 == sha1; });
    } else if (!package.empty()) {
        std::fprintf(stderr, "%s: not a title update the config names in [[update]], built without it\n",
                     paths.update.string().c_str());
    }
    return CodeGen(an, out_dir).Run() ? 0 : 1;
}
