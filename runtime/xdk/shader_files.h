#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace d3d {

// every shader container in a file or an image, whatever holds it, gzip members unpacked, as a source for the
// recipes; how many there are
size_t AddShaders(const std::vector<uint8_t>& bytes);

}  // namespace d3d
