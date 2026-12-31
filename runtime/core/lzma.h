#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// an LZMA stream at p: its properties, dictionary size and data, as archives that keep the length elsewhere store it
bool IsLzma(const uint8_t* p, size_t n);
// what it holds into out, up to most bytes or to where its data ends or breaks off in the n bytes; false when nothing
bool Unlzma(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t most);
