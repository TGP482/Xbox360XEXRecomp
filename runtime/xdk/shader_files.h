#pragma once
#include <cstdint>
#include <vector>

#include "gpu/recipes.h"

namespace d3d {

// every shader container in a file or an image, whatever holds it, gzip members unpacked
void AddShaders(const std::vector<uint8_t>& bytes, gpu::GameShaders& shaders);

}  // namespace d3d
