#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "xdk/shader_containers.h"

// The files of a game's folder, or of the arcade package there, that hold compiled shaders its image lacks: as few
// bytes as hold them all, since the game reads them at each start. In any of the layouts, as each container names its
// own. None when there is nothing to search
std::optional<std::vector<std::string>> FindShaderFiles(const std::filesystem::path& xex,
                                                        const std::vector<uint8_t>& image,
                                                        const std::vector<d3d::ContainerLayout>& layouts);
