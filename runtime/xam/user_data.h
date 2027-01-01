// The title's typed values in guest memory, as stats and session properties carry them.
#pragma once
#include <cstdint>
#include <cstring>

#include "kernel/kernel.h"

namespace xam {

// XUSER_DATA: type, then the value 8 bytes on; XUSER_PROPERTY: id, then XUSER_DATA 8 bytes on
constexpr uint32_t kDataType = 0x0;
constexpr uint32_t kDataValue = 0x8;
constexpr uint32_t kPropertySize = 24;
constexpr uint32_t kPropertyData = 0x8;
enum : uint8_t { kInt32 = 1, kInt64 = 2, kDouble = 3, kUnicode = 4, kFloat = 5, kBinary = 6, kDateTime = 7 };

// guest memory handed out from a block, 0 once it runs out
struct Space {
    uint32_t next;
    uint32_t end;
    uint32_t Take(uint32_t bytes) {
        bytes = (bytes + 7) & ~7u;
        if (end - next < bytes) return 0;
        uint32_t at = next;
        next += bytes;
        std::memset(kernel::HostPtr(at), 0, bytes);
        return at;
    }
};

inline uint8_t TypeOfProperty(uint32_t property) { return uint8_t(property >> 28); }

}  // namespace xam
