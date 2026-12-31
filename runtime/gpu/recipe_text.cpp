#include "gpu/recipe_text.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <utility>

namespace gpu {
namespace {

constexpr size_t kStateWords = sizeof(RecipeState) / 4;

// ShaderOptions by name, all of them bytes: a file outlives new fields
struct Field {
    const char* name;
    size_t at;
    size_t size;
};
#define FIELD(name) {#name, offsetof(ShaderOptions, name), sizeof(ShaderOptions::name)}
constexpr Field kFields[] = {FIELD(export_map), FIELD(vpos_reg),  FIELD(alpha_test), FIELD(tex_flags),
                             FIELD(flat),       FIELD(deep),      FIELD(gamma),      FIELD(exp),
                             FIELD(biased),     FIELD(first_mip), FIELD(plain),      FIELD(half),
                             FIELD(motion),     FIELD(title_depth), FIELD(variant),  FIELD(trim)};
#undef FIELD
constexpr size_t FieldBytes() {
    size_t n = 0;
    for (const Field& f : kFields) n += f.size;
    return n;
}
// all but sampler_heap and barycentrics, the renderer's own
static_assert(FieldBytes() + 2 == sizeof(ShaderOptions), "a new ShaderOptions field belongs in kFields");

std::string StateText(const RecipeState& s) {
    uint32_t words[kStateWords];
    std::memcpy(words, &s, sizeof(words));
    std::string text;
    char b[16];
    for (uint32_t w : words) {
        std::snprintf(b, sizeof(b), " %x", w);
        text += b;
    }
    return text;
}

RecipeState ReadState(std::istringstream& in) {
    uint32_t words[kStateWords] = {};
    for (uint32_t& w : words) in >> std::hex >> w;
    RecipeState s;
    std::memcpy(&s, words, sizeof(words));
    return s;
}

// name=hex bytes of what differs from the default, up to its last such byte
std::string OptionsText(const ShaderOptions& o) {
    const ShaderOptions plain;
    const auto* p = reinterpret_cast<const uint8_t*>(&o);
    const auto* def = reinterpret_cast<const uint8_t*>(&plain);
    std::string text;
    char b[4];
    for (const Field& f : kFields) {
        size_t n = f.size;
        while (n && p[f.at + n - 1] == def[f.at + n - 1]) n--;
        if (!n) continue;
        text += std::string(" ") + f.name + "=";
        for (size_t i = 0; i < n; i++) {
            std::snprintf(b, sizeof(b), "%02x", p[f.at + i]);
            text += b;
        }
    }
    return text;
}

ShaderOptions ReadOptions(std::istringstream& in) {
    ShaderOptions o;
    auto* p = reinterpret_cast<uint8_t*>(&o);
    std::string word;
    while (in >> word) {
        size_t eq = word.find('=');
        if (eq == std::string::npos) continue;
        for (const Field& f : kFields) {
            if (word.compare(0, eq, f.name) != 0) continue;
            for (size_t i = 0; i < f.size && eq + 3 + i * 2 <= word.size(); i++) {
                p[f.at + i] = uint8_t(std::strtoul(word.substr(eq + 1 + i * 2, 2).c_str(), nullptr, 16));
            }
        }
    }
    return o;
}

// format:swizzle of each vertex fetch
std::string LayoutText(const FetchLayouts& l) {
    std::string text;
    char b[32];
    for (const FetchLayout& f : l) {
        std::snprintf(b, sizeof(b), " %x:%x", f.format, f.swizzle);
        text += b;
    }
    return text;
}

FetchLayouts ReadLayout(std::istringstream& in) {
    FetchLayouts l;
    std::string word;
    while (in >> word) {
        char* at = nullptr;
        FetchLayout f;
        f.format = uint32_t(std::strtoul(word.c_str(), &at, 16));
        if (*at == ':') f.swizzle = uint32_t(std::strtoul(at + 1, nullptr, 16));
        l.push_back(f);
    }
    return l;
}

// at:from:swizzle:mini of each vertex fetch
std::string BoundText(const BoundFetches& bound) {
    std::string text;
    char b[40];
    for (const BoundFetch& f : bound) {
        std::snprintf(b, sizeof(b), " %x:%x:%x:%x", f.at, f.from, f.swizzle, f.mini);
        text += b;
    }
    return text;
}

BoundFetches ReadBound(std::istringstream& in) {
    BoundFetches bound;
    std::string word;
    while (in >> word) {
        unsigned at, from, swizzle, mini;
        if (std::sscanf(word.c_str(), "%x:%x:%x:%x", &at, &from, &swizzle, &mini) != 4) continue;
        bound.push_back({uint16_t(at), uint16_t(from), uint16_t(swizzle), uint16_t(mini)});
    }
    return bound;
}

// value's place in list, added when it is not there
template <class T, class Text>
size_t PlaceIn(std::vector<T>& list, std::map<std::string, size_t>& at, const T& value, Text text) {
    if (at.size() < list.size()) {
        for (size_t i = 0; i < list.size(); i++) at.emplace(text(list[i]), i);
    }
    auto [it, added] = at.emplace(text(value), list.size());
    if (added) list.push_back(value);
    return it->second;
}

}  // namespace

std::vector<Recipe> ReadRecipeRecords(const std::vector<char>& file, size_t& good) {
    std::vector<Recipe> recipes;
    good = sizeof(kRecipeHeader);
    if (file.size() < good || std::memcmp(file.data(), kRecipeHeader, good)) good = 0;
    while (good && file.size() - good >= sizeof(RecipeRecord)) {
        RecipeRecord h;
        std::memcpy(&h, &file[good], sizeof(h));
        if (h.layouts > kMaxLayouts || h.bound > kMaxLayouts) break;
        size_t layouts = h.layouts * sizeof(FetchLayout);
        size_t bound = h.bound * sizeof(BoundFetch);
        if (file.size() - good - sizeof(h) < layouts + bound) break;
        Recipe r{h.vs, h.ps, h.vs_opt, h.ps_opt, h.state, FetchLayouts(h.layouts), BoundFetches(h.bound)};
        const char* p = file.data() + good + sizeof(h);
        if (layouts) std::memcpy(r.layouts.data(), p, layouts);
        if (bound) std::memcpy(r.bound.data(), p + layouts, bound);
        good += sizeof(h) + layouts + bound;
        recipes.push_back(std::move(r));
    }
    return recipes;
}

RecipeText ReadRecipeText(const std::string& text) {
    RecipeText t;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream in(line);
        std::string word;
        if (!(in >> word) || word[0] == '#') continue;
        if (word == "state") {
            t.states.push_back(ReadState(in));
        } else if (word == "options") {
            t.options.push_back(ReadOptions(in));
        } else if (word == "layout") {
            t.layouts.push_back(ReadLayout(in));
        } else if (word == "bound") {
            t.bound.push_back(ReadBound(in));
        } else {
            Recipe r;
            r.vs = std::strtoull(word.c_str(), nullptr, 16);
            in >> word;
            r.ps = std::strtoull(word.c_str(), nullptr, 16);
            while (in >> word) {
                unsigned state, vs, ps, layout, bound;
                int found = std::sscanf(word.c_str(), "%u,%u,%u,%u,%u", &state, &vs, &ps, &layout, &bound);
                if (found < 4 || (found == 5 && bound >= t.bound.size())) continue;
                if (state >= t.states.size() || vs >= t.options.size() || ps >= t.options.size() ||
                    layout >= t.layouts.size()) {
                    continue;
                }
                r.state = t.states[state];
                r.vs_opt = t.options[vs];
                r.ps_opt = t.options[ps];
                r.layouts = t.layouts[layout];
                r.bound = found == 5 ? t.bound[bound] : BoundFetches{};
                t.recipes.push_back(r);
            }
        }
    }
    return t;
}

std::string WriteRecipeText(RecipeText t, const std::vector<Recipe>& recipes) {
    std::map<std::string, size_t> states, options, layouts, bound;
    std::map<std::pair<uint64_t, uint64_t>, std::string> pairs;
    for (const auto* list : {&std::as_const(t.recipes), &recipes}) {
        for (const Recipe& r : *list) {
            size_t at[] = {PlaceIn(t.states, states, r.state, StateText),
                           PlaceIn(t.options, options, r.vs_opt, OptionsText),
                           PlaceIn(t.options, options, r.ps_opt, OptionsText),
                           PlaceIn(t.layouts, layouts, r.layouts, LayoutText)};
            char b[96];
            std::snprintf(b, sizeof(b), " %zu,%zu,%zu,%zu", at[0], at[1], at[2], at[3]);
            std::string use = b;
            if (!r.bound.empty()) use += "," + std::to_string(PlaceIn(t.bound, bound, r.bound, BoundText));
            std::string& uses = pairs[{r.vs, r.ps}];
            if ((uses + " ").find(use + " ") == std::string::npos) uses += use;
        }
    }
    std::string text = "# The pipelines the game draws with, made before its first frame. Recorded while playing,\n"
                       "# build.bat adds the new ones\n"
                       "# state: RecipeState's words, options: ShaderOptions' fields, layout: a format:swizzle a fetch\n"
                       "# bound: at:from:swizzle:mini a fetch, of a vertex shader the game binds a declaration to\n"
                       "# below, vertex shader, pixel shader and their state,vertex options,pixel options,layout,bound\n";
    for (const RecipeState& s : t.states) text += "state" + StateText(s) + "\n";
    for (const ShaderOptions& o : t.options) text += "options" + OptionsText(o) + "\n";
    for (const FetchLayouts& l : t.layouts) text += "layout" + LayoutText(l) + "\n";
    for (const BoundFetches& l : t.bound) text += "bound" + BoundText(l) + "\n";
    for (const auto& [pair, uses] : pairs) {
        char b[64];
        std::snprintf(b, sizeof(b), "%016llx %016llx", static_cast<unsigned long long>(pair.first),
                      static_cast<unsigned long long>(pair.second));
        text += b + uses + "\n";
    }
    return text;
}

}  // namespace gpu
