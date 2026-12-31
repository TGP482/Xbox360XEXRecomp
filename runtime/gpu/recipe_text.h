#pragma once
#include <string>
#include <vector>

#include "gpu/recipes.h"

// config\pipelines.txt: the recipes as text, without any of the title's microcode
namespace gpu {

struct RecipeText {
    // each kept once, in the file's order, so new recipes change few lines
    std::vector<RecipeState> states;
    std::vector<ShaderOptions> options;
    std::vector<FetchLayouts> layouts;
    std::vector<Recipe> recipes;
};
RecipeText ReadRecipeText(const std::string& text);
// text's recipes and these; those it already has are left out
std::string WriteRecipeText(RecipeText text, const std::vector<Recipe>& recipes);

}  // namespace gpu
