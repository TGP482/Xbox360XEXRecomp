#pragma once
// What every renderer shares: register decoding, guest texture spans, index copies and the draw's constants, none of
// it tied to a graphics API
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcommon.h>
#include <dxgiformat.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "app/app.h"
#include "gpu/shaders.h"
#include "gpu/state.h"
#include "gpu/target.h"
#include "gpu/xenos_format.h"
#include "kernel/memory.h"

namespace gpu {

inline uint32_t Bits(uint32_t v, uint32_t at, uint32_t n) { return v >> at & ((1u << n) - 1); }
inline int32_t SignedBits(uint32_t v, uint32_t at, uint32_t n) {
    return int32_t(Bits(v, at, n) << (32 - n)) >> (32 - n);
}

inline uint32_t Be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

// GPU addresses are physical, read through the 4 KB page window
inline const uint8_t* Guest(uint32_t address) { return mem::Base() + mem::VirtualFromPhysical(address); }

// render target formats (RB_COLOR_INFO), held in the closest host format with at least their range
inline DXGI_FORMAT ColorFormat(uint32_t f) {
    switch (f) {
        case 0: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 1: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case 2:
        case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 4:
        case 6: return DXGI_FORMAT_R16G16_FLOAT;
        case 14: return DXGI_FORMAT_R32_FLOAT;
        case 15: return DXGI_FORMAT_R32G32_FLOAT;
        default: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
}

inline DXGI_FORMAT ColorResourceFormat(uint32_t f) { return f <= 1 ? DXGI_FORMAT_R8G8B8A8_TYPELESS : ColorFormat(f); }

inline DXGI_FORMAT ColorReadFormat(uint32_t f) { return f <= 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : ColorFormat(f); }

inline bool WideColor(uint32_t f) { return f == 5 || f == 7 || f == 15; }

inline uint64_t ResolvedKey(uint32_t base, uint64_t key) { return uint64_t(base) | key << 32; }

// RB_SURFACE_INFO: pitch in pixels, samples 1, 2 or 4
inline uint32_t SurfacePitch(const State& s) { return Bits(s.Reg(kRbSurfaceInfo), 0, 14); }

inline uint32_t SurfaceSamples(const State& s) {
    return 1u << std::min<uint32_t>(Bits(s.Reg(kRbSurfaceInfo), 16, 2), 2);
}

inline uint32_t TargetWidth(const State& s) { return std::max(SurfacePitch(s), s.tiled_width); }

inline uint32_t ColorInfo(const State& s, uint32_t i) { return s.Reg(i == 0 ? kRbColorInfo : kRbColor1Info + i - 1); }

// the _AS_ formats keep the same EDRAM bytes as their base format, so they are one target with it
inline uint32_t EdramColorFormat(uint32_t f) {
    constexpr uint32_t k2_10_10_10_As10_10_10_10 = 10;
    constexpr uint32_t k2_10_10_10_FloatAs16_16_16_16 = 12;
    if (f == k2_10_10_10_As10_10_10_10) return 2;
    if (f == k2_10_10_10_FloatAs16_16_16_16) return 3;
    return f;
}

// RB_COLOR_INFO formats
constexpr uint32_t kColor2_10_10_10 = 2;
constexpr uint32_t kColor2_10_10_10Float = 3;

// colour target i is bound as the integer form of the float target held there
inline bool IntegerForm(const State& s, uint32_t i, uint32_t held_format) {
    return held_format == kColor2_10_10_10Float &&
           EdramColorFormat(Bits(ColorInfo(s, i), 16, 4)) == kColor2_10_10_10;
}

// a float target's bytes copied out through their integer form: the texture keeps the float texels. A copy drawn back
// through that form takes them as they are, any other shader reads their bits (DrawConstants::float10_ps)
inline bool RawResolve(const State& s, const ResolveArgs& r, bool depth, uint32_t held_format) {
    return !depth && IntegerForm(s, r.source, held_format);
}

// the last source column or row a resolve reads, plus a half, where its texture ends: a pass drawn half a title pixel up
// and left leaves the host pixels past it undrawn, as does a scale that is no whole number. They take their neighbour's
inline float LastTexel(int32_t edge, float scale, bool texture_ends) {
    float undrawn = app::kGame.half_pixel_offset ? 0.5f : scale / 2;
    return texture_ends ? std::ceil(edge * scale - undrawn) - 0.5f : 1e6f;
}

// RB_DEPTHCONTROL bits the pipeline reads; the unread ones made a pipeline per value
inline uint32_t PipelineDepthControl(uint32_t c) {
    uint32_t used = 0;
    if (Bits(c, 1, 1)) used |= 0x76;
    if (Bits(c, 0, 1)) used |= Bits(c, 7, 1) ? 0xFFFFFF81 : 0x000FFF01;
    return c & used;
}

inline void ReadFetch(const State& s, uint32_t index, uint32_t out[6]) {
    for (uint32_t k = 0; k < 6; k++) out[k] = Be32(s.fetch + (index * 6 + k) * 4);
}

inline bool FlatFetch(const TextureBinding& b, const xenos::TextureFetch& t) {
    return b.dimension == uint8_t(xenos::Dimension::D3) && t.dimension == xenos::Dimension::D2;
}

// a 2D fetch whose fetch constant holds a volume: sampled as 3D
inline bool DeepFetch(const TextureBinding& b, const xenos::TextureFetch& t) {
    return b.dimension == uint8_t(xenos::Dimension::D2) && t.dimension == xenos::Dimension::D3;
}

// the fetch constant's filters, overridden by the instruction's where it sets them, are point both ways
inline bool PointFiltered(const TextureBinding& b, const xenos::TextureFetch& t) {
    uint32_t mag = b.mag != kFilterFromFetch ? b.mag : t.mag_filter;
    uint32_t min = b.min != kFilterFromFetch ? b.min : t.min_filter;
    return !(mag & 1) && !(min & 1);
}

// a stage's textures that are resolves and their shift (DrawConstants::resolved_ps)
struct ResolveShift {
    uint32_t slots = 0;
    uint32_t point = 0;  // of slots, those point filtered (DrawConstants::point_ps)
    uint32_t depth = 0;  // of point, depth textures (DrawConstants::depth_ps)
    uint32_t float10 = 0;  // of slots, Resolved::float10 ones (DrawConstants::float10_ps)
    uint32_t half = 0;     // of slots, 16 bit floats read as their bits (DrawConstants::float10_ps)
    float shift = 0;
    uint32_t screens = 0;  // of slots, colour resolves past scale 1
    uint32_t soft = 0;     // of screens, Resolved::soft ones
    uint32_t width = 0;    // the largest of screens as fetched, title texels
    uint32_t height = 0;
    uint32_t soft_width = 0;  // the largest of soft
    uint32_t soft_height = 0;
};

// slot reads a 2D resolve at scale: host texel i holds title position i / scale, the console's texel i title position
// i. Below 1 the shift is negative, so point reads land on whole texels at 1:1 too
inline void AddResolve(ResolveShift& r, uint32_t slot, float scale, bool point, bool depth = false) {
    r.slots |= 1u << slot;
    if (point) r.point |= 1u << slot;
    if (point && depth) r.depth |= 1u << slot;
    r.shift = (scale - 1) / 2;
}

inline void NoteScreen(ResolveShift& r, const xenos::TextureFetch& t, bool soft, uint32_t slot) {
    r.screens |= 1u << slot;
    r.width = std::max(r.width, t.width);
    r.height = std::max(r.height, t.height);
    if (!soft) return;
    r.soft |= 1u << slot;
    r.soft_width = std::max(r.soft_width, t.width);
    r.soft_height = std::max(r.soft_height, t.height);
}

// a draw into w by h title pixels: its upscaled colour resolves read filtered take wide taps, and blur taps when
// the shader reads a soft one more than once. True when it shrinks one or reads a soft one at its size: soft too
inline bool WidenTaps(const ResolveShift& r, uint32_t taps, uint32_t w, uint32_t h, DrawConstants& c) {
    c.wide_ps = r.screens & ~r.point;
    c.wide_scale = 2 * r.shift + 1;
    c.blur_ps = c.wide_ps & r.soft & taps;
    bool shrinks = c.wide_ps && (r.width > w || r.height > h);
    bool grows = w > r.soft_width && h > r.soft_height;
    return shrinks || (r.soft && !grows);
}

inline uint32_t PhysicalOf(uint32_t address) { return address & (mem::kPhysicalSize - 1); }

// the title never says how tall a target is: the scissor it draws with is its height
inline uint32_t TargetHeight(const State& s) {
    uint32_t br = s.Reg(kPaScWindowScissorBr);
    return std::max<uint32_t>({Bits(br, 16, 15), s.tiled_height, 1});
}

// a target in EDRAM as a renderer keeps it: key picks another copy of it
inline uint64_t TargetMapKey(uint32_t base, uint32_t format, uint32_t samples, bool depth, uint32_t width,
                             uint64_t key) {
    uint64_t k = uint64_t(base) | uint64_t(format) << 12 | uint64_t(depth) << 16 | uint64_t(samples) << 17 |
                 uint64_t(width) << 24;
    return k ^ key * 0x9E3779B97F4A7C15ull;
}

// the target a 4x resolve reads when its pixels were last drawn without multisampling, twice as wide: the console's
// four samples a pixel are 2x2 of its pixels, so the title halves a picture with one resolve. Null for any other
template <class Targets>
typename Targets::mapped_type* DrawnAs1x(Targets& targets, const TargetBase& src) {
    const Edram& sf = src.surface;
    if (src.depth || sf.samples != 4) return nullptr;
    auto made = targets.find(TargetMapKey(sf.base, sf.format, 1, false, src.width * 2, src.key));
    bool newer = made != targets.end() && made->second.written > src.written;
    return newer ? &made->second : nullptr;
}

// an untested draw of a float texture's bits into an 8888 target: a title puts its scene's depth back this way,
// through a table from distance to depth. The channels it writes, 0 for any other draw
inline uint32_t DepthBytesDrawn(const State& s, const ResolveShift& read) {
    Edram sf = ColorSurface(s, 0);
    bool tests = Bits(s.Reg(kRbDepthControl), 0, 2);
    return read.half && !tests && sf.format == 0 && sf.samples == 1 ? Bits(s.Reg(kRbColorMask), 0, 4) : 0;
}

// the target whose bytes the depth target s names takes, null for none
template <class Targets, class Hooks>
typename Targets::mapped_type* DepthBytesFor(Targets& targets, const State& s, Hooks* hooks) {
    Edram sf = DepthSurface(s);
    uint64_t key = 0;
    if (hooks && !hooks->TargetKey(sf, true, key)) return nullptr;
    auto made = targets.find(TargetMapKey(sf.base, 0, sf.samples, false, TargetWidth(s), key));
    return made != targets.end() && made->second.depth_bytes ? &made->second : nullptr;
}

constexpr uint32_t kPutDepthPasses = 9;  // depth, then each stencil bit

// host pixel i holds title position i / scale, as the scaled geometry rasterizes, so tiles meet without a gap
inline RECT HostRect(const Rect& r, float scale) {
    auto edge = [scale](int32_t v) { return LONG(std::ceil(v * scale)); };
    return {edge(r.x1), edge(r.y1), edge(r.x2), edge(r.y2)};
}

struct IndexRange {
    uint32_t min;
    uint32_t max;
};

// the guest bytes a texture covers, levels and faces included, as address and size
template <class F>
void EachSpan(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels, F f) {
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    uint32_t last = 0;
    for (const xenos::Level& l : levels) {
        if (std::exchange(last, l.address) == l.address) continue;  // the packed tail is one tile
        uint64_t bytes = uint64_t(l.pitch_blocks) * l.rows_blocks * fi.bytes;
        uint64_t total = l.face_stride ? uint64_t(l.face_stride) * (t.depth - 1) + bytes : bytes;
        f(l.address, uint32_t(std::min<uint64_t>(total, UINT32_MAX - l.address)));
    }
}

// checks a texture's bytes hold before its pages are watched for writes: well past a 15 fps video even at 2000 fps
constexpr uint32_t kWatchAfter = 240;

// a texture's guest pages: tex holds guest, guest_levels, watched, writes_seen, write_sum and stable
template <class T>
uint64_t PageWrites(const T& tex) {
    uint64_t sum = 0;
    EachSpan(tex.guest, tex.guest_levels, [&](uint32_t address, uint32_t size) {
        sum += mem::WriteSum(PhysicalOf(address), size);
    });
    return sum;
}

// nothing wrote a watched texture's pages since it was watched; a write ends the watch
template <class T>
bool Unwritten(T& tex) {
    if (!tex.watched) return false;
    uint64_t writes = mem::Writes();
    if (writes == tex.writes_seen) return true;
    if (PageWrites(tex) != tex.write_sum) {
        tex.watched = false;
        tex.stable = 0;
        return false;
    }
    tex.writes_seen = writes;
    return true;
}

// counts before protection: a write that lands after the hash that follows still moves them
template <class T>
bool WatchPages(T& tex) {
    tex.writes_seen = mem::Writes();
    tex.write_sum = PageWrites(tex);
    bool ok = true;
    EachSpan(tex.guest, tex.guest_levels, [&](uint32_t address, uint32_t size) {
        ok = ok && mem::Watch(PhysicalOf(address), size);
    });
    tex.watched = ok;
    return ok;
}

// BMP: BITMAPFILEHEADER then BITMAPINFOHEADER, 32 bit top down
constexpr uint32_t kBmpHeaderBytes = 54;
constexpr uint32_t kBmpInfoBytes = 40;

// runs a job over an index range on the workers, with the caller (Run) or in the background (Start, then Wait)
class WorkPool {
public:
    WorkPool() {
        uint32_t workers = std::max(1u, std::thread::hardware_concurrency() / 2) - 1;
        for (uint32_t i = 0; i < workers; i++) threads_.emplace_back([this] { Work(); });
    }
    ~WorkPool() {
        {
            std::lock_guard lock(lock_);
            stop_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_) t.join();
    }

    void Run(size_t count, const std::function<void(size_t)>& job) {
        Start(count, job);
        Take();
        Wait();
    }
    // job lives until Wait returns
    void Start(size_t count, const std::function<void(size_t)>& job) {
        Wait();
        if (!count) return;
        {
            std::lock_guard lock(lock_);
            job_ = &job;
            count_ = count;
            next_ = 0;
            busy_ = threads_.size();
            generation_++;
        }
        wake_.notify_all();
    }
    void Wait() {
        std::unique_lock lock(lock_);
        done_.wait(lock, [&] { return busy_ == 0; });
    }

private:
    void Take() {
        for (size_t i = next_++; i < count_; i = next_++) (*job_)(i);
    }

    void Work() {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock lock(lock_);
                wake_.wait(lock, [&] { return stop_ || generation_ != seen; });
                if (stop_) return;
                seen = generation_;
            }
            Take();
            std::lock_guard lock(lock_);
            if (--busy_ == 0) done_.notify_one();
        }
    }

    std::vector<std::thread> threads_;
    std::mutex lock_;
    std::condition_variable wake_;
    std::condition_variable done_;
    const std::function<void(size_t)>* job_ = nullptr;
    size_t count_ = 0;
    std::atomic<size_t> next_ = 0;
    size_t busy_ = 0;
    uint64_t generation_ = 0;
    bool stop_ = false;
};

void WriteBmp(const std::filesystem::path& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra);
// change detection over large spans
uint64_t SpanHash(const void* data, size_t n, uint64_t seed);
uint64_t GuestHash(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels);
DXGI_FORMAT HostTextureFormat(const xenos::TextureFetch& t);
// which of the stage's fetches are flat (FlatFetch) or deep (DeepFetch), and the components each reads as gamma
void FlatFetches(const State& s, const ShaderInfo& info, bool flat[32], bool deep[32], uint8_t gamma[32]);
// the window scissor in the target's pixels, within w x h
Rect GuestScissor(const State& s, uint32_t w, uint32_t h);
// an integer destination: the host format holding it and the resolve pass's ints (range, exponent adjust)
bool IntegerResolve(const ResolveArgs& r, DXGI_FORMAT& held, float ints[4]);
// the title's viewport over a w x h target of scale host pixels per title pixel
void FillDrawConstants(const State& s, uint32_t width, uint32_t height, float scale, DrawConstants& c);
// a point list drawn as quads: its size and limits
void FillPointConstants(const State& s, DrawConstants& c);
// the topology of a primitive type the host draws as the title gives it; false for the ones made lists
bool DirectTopology(uint32_t prim, D3D_PRIMITIVE_TOPOLOGY& topo);
// 16 bit indices widened, a strip cut as the host's 32 bit one; their range without cuts
IndexRange CopyIndices16(const uint8_t* in, uint32_t count, bool swap, uint32_t* out);
IndexRange CopyIndices32(const uint8_t* in, uint32_t count, xenos::Endian e, uint32_t* out);
// a host copy at scale into guest memory as the texture lays it out; with a pool, rows in bands side by side
void WriteTexels(const uint8_t* p, uint32_t row_pitch, float scale, const xenos::TextureFetch& t);
void WriteTexels(WorkPool& pool, const uint8_t* p, uint32_t row_pitch, float scale, const xenos::TextureFetch& t);

// F3: draws.txt lines
void CapState(FILE* out, const State& s);
void CapFetch(FILE* out, const uint32_t fetch[6], const xenos::TextureFetch& t);
void CapConstants(FILE* out, const char* stage, const uint8_t* be, const ShaderInfo& info);
void CapStreams(FILE* out, const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max);
// F3: the draw's guest indices and the vertex bytes it reads, raw, as files under buffers that draws.txt names
void CapBuffers(FILE* out, const std::filesystem::path& dir, uint32_t step, const DrawArgs& a, const ShaderInfo& vs,
                uint32_t min, uint32_t max);

}  // namespace gpu
