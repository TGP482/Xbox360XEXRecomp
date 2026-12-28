#pragma once
#include <cstdint>
#include <functional>
#include <vector>

#include "gpu/state.h"

namespace gpu {

constexpr uint32_t kStillBytes = 64u << 20;  // the renderer's buffer in video memory

// where a draw's buffers are in it
struct StillDraw {
    static constexpr size_t kFetches = 16;
    bool vertices = false;  // every stream the draw reads
    bool indices = false;
    uint32_t streams[kFetches] = {};  // by ShaderInfo::fetches, where a fetch's address 0 is
    uint32_t index_at = 0;
    uint32_t count = 0;
    uint32_t min = 0;  // the indices' range, before a point's corners go in
    uint32_t max = 0;
};

// Vertex and index buffers the title leaves alone, kept in video memory. The upload ring is system memory, so the GPU
// fetches what it reads there over the bus, again for every draw. On the render thread
class StillBuffers {
public:
    // bytes to go to at in the buffer before the draw runs
    using Store = std::function<void(uint32_t at, const void* bytes, uint32_t size)>;

    // direct: the host draws the title's indices as they are
    StillDraw Place(const DrawArgs& a, const ShaderInfo& vs, bool direct, uint64_t present, const Store& store);
    // it ran full a while ago: true empties it, and the renderer makes its buffer again
    bool Renew(uint64_t present);

private:
    static constexpr uint32_t kNowhere = ~0u;
    static constexpr uint32_t kFirstWait = 8;
    static constexpr size_t kEntries = 16384;  // a power of two

    // guest bytes drawn from
    struct Entry {
        uint64_t key = 0;
        uint32_t pa = 0;
        uint32_t size = 0;
        uint32_t at = kNowhere;
        uint32_t min = 0;
        uint32_t max = 0;
        uint64_t writes = 0;       // to its pages, as mem counts them
        uint64_t writes_seen = 0;  // to any page, when last checked
        uint64_t present = 0;      // last drawn in
        uint32_t presents = 0;     // drawn in without a write
        uint32_t wait = kFirstWait;  // how many of them it takes, doubled by each write
    };

    bool PlaceStreams(const DrawArgs& a, const ShaderInfo& vs, const Store& store, StillDraw& d);
    bool PlaceIndices(const DrawArgs& a, const Store& store, StillDraw& d);
    bool PlacePoints(const DrawArgs& a, const Store& store, StillDraw& d);
    Entry& Find(uint64_t key);
    bool Held(Entry& e);
    bool Settled(Entry& e);
    bool Ready(Entry& e, uint32_t bytes);
    uint32_t Room(uint32_t bytes);
    bool Written(Entry& e);

    std::vector<Entry> entries_ = std::vector<Entry>(kEntries);
    std::vector<uint32_t> indices_;  // in host order, on their way
    uint32_t used_ = 0;
    uint64_t present_ = 0;
    uint32_t stored_ = 0;  // bytes this present
    uint32_t stores_ = 0;
    uint64_t renewed_ = 0;
    bool full_ = false;
};

}  // namespace gpu
