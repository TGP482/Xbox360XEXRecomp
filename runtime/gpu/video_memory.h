#pragma once
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>

#include "kernel/memory.h"

namespace gpu {

// a memory block's free ranges, handed out first fit
class Ranges {
public:
    Ranges() = default;
    explicit Ranges(uint64_t size) : size_(size), free_{{0, size}} {}

    // the rest of the range it is taken from stays free
    bool Take(uint64_t size, uint64_t align, uint64_t& at) {
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            uint64_t first = it->first;
            uint64_t end = first + it->second;
            uint64_t start = (first + align - 1) & ~(align - 1);
            if (start + size > end) continue;
            free_.erase(it);
            if (start > first) free_[first] = start - first;
            if (start + size < end) free_[start + size] = end - start - size;
            at = start;
            return true;
        }
        return false;
    }

    // joined to its free neighbours
    void Give(uint64_t start, uint64_t size) {
        auto next = free_.lower_bound(start);
        if (next != free_.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == start) {
                start = prev->first;
                size += prev->second;
                free_.erase(prev);
            }
        }
        if (next != free_.end() && start + size == next->first) {
            size += next->second;
            free_.erase(next);
        }
        free_[start] = size;
    }

    bool AllFree() const { return free_.size() == 1 && free_.begin()->second == size_; }

private:
    uint64_t size_ = 0;
    std::map<uint64_t, uint64_t> free_;  // offset to size
};

// A title that changes its resolution or moves its textures leaves targets and resolves behind at every size and
// address it used. One leaves video memory once it went unused this many presents and the console lost it as well
constexpr uint64_t kKeptUnused = 240;

// a resolve by ResolvedKey: a later one took some of its memory
template <class Resolves, class Resolved>
bool Overwritten(const Resolves& resolves, uint32_t base, const Resolved& r) {
    uint64_t first = base & (mem::kPhysicalSize - 1);
    return std::any_of(resolves.begin(), resolves.end(), [&](const auto& entry) {
        const Resolved& later = entry.second;
        uint64_t start = uint32_t(entry.first) & (mem::kPhysicalSize - 1);
        return later.written > r.written && start < first + r.guest_bytes && first < start + later.guest_bytes;
    });
}

// a target: another one was drawn over its place in EDRAM since; tiles gives how many it takes there
template <class Targets, class Target, class Tiles>
bool DrawnOver(const Targets& targets, const Target& t, Tiles tiles) {
    uint32_t first = t.surface.base;
    uint32_t last = first + tiles(t);
    return std::any_of(targets.begin(), targets.end(), [&](const auto& entry) {
        const Target& later = entry.second;
        uint32_t start = later.surface.base;
        return later.used > t.used && start < last && first < start + tiles(later);
    });
}

}  // namespace gpu
