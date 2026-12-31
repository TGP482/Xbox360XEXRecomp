#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "gpu/recipes.h"

// config\pipelines.txt: the recipes as text, without any of the title's microcode
namespace gpu {

// cache\recipes_all.bin: the header, raised when a record's layout changes, then per recipe its record, layouts and
// bound fetches
constexpr uint32_t kRecipeHeader[4] = {0x35525058, sizeof(RecipeState), sizeof(ShaderOptions), sizeof(FetchLayout)};
constexpr uint32_t kMaxLayouts = 256;
struct RecipeRecord {
    uint64_t vs = 0;
    uint64_t ps = 0;
    ShaderOptions vs_opt;
    ShaderOptions ps_opt;
    RecipeState state;
    uint32_t layouts = 0;
    uint32_t bound = 0;
};
std::vector<Recipe> ReadRecipeRecords(const std::vector<char>& file, size_t& good);  // good: where the whole ones end

struct RecipeText {
    // each kept once, in the file's order, so new recipes change few lines
    std::vector<RecipeState> states;
    std::vector<ShaderOptions> options;
    std::vector<FetchLayouts> layouts;
    std::vector<BoundFetches> bound;
    std::vector<Recipe> recipes;
};
RecipeText ReadRecipeText(const std::string& text);
// text's recipes and these; those it already has are left out
std::string WriteRecipeText(RecipeText text, const std::vector<Recipe>& recipes);

}  // namespace gpu
