#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// one gzip member at p, of up to n bytes, into out; false when it is none, broken or larger than most unpacked
bool Gunzip(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most);
// the same for one compressed file of a zip, p at its local header
bool Unzip(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most);
// the same for a zlib stream
bool Unzlib(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most);
