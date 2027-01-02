// The title's thread records what it draws and a render thread runs it on the renderer, one frame in flight as the
// console's back buffer allows. A draw's indices and vertices are read when it runs where fences keep them, copied when
// the title waits on a fence before then, else copied as recorded since the title may rewrite them at once; its
// registers and constants travel as the blocks that changed; textures are read when drawn. The renderer is swapped
// at a present with nothing left to run, when the setting names another or the GPU was lost.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <immintrin.h>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/capture.h"
#include "gpu/memexport.h"
#include "gpu/render_hooks.h"
#include "gpu/xenos_format.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace gpu {

namespace {

// State's banks
constexpr size_t kConstBytes = 512 * 16;
constexpr size_t kBoolBytes = 8 * 4;
constexpr size_t kLoopBytes = 32 * 4;
constexpr size_t kFetchBytes = 32 * 6 * 4;

constexpr uint64_t kNotEnded = UINT64_MAX;
// a renderer leaving answers its queries within this, and counts the rest as all seen
constexpr std::chrono::seconds kAnswerWait{1};
constexpr uint32_t kAllSeen = 1u << 24;  // more samples than any title target holds

// a State's banks in one place: regs, then the four from guest memory; they travel as the blocks that changed
enum : uint32_t { kRegs, kConsts, kBools, kLoops, kFetch, kBankCount };
constexpr uint32_t kRegBytes = sizeof(State::regs);
constexpr uint32_t kBankBytes[kBankCount] = {kRegBytes, kConstBytes, kBoolBytes, kLoopBytes, kFetchBytes};
constexpr uint32_t kBankAt[kBankCount] = {0, kRegBytes, kRegBytes + kConstBytes, kRegBytes + kConstBytes + kBoolBytes,
                                          kRegBytes + kConstBytes + kBoolBytes + kLoopBytes};
constexpr uint32_t kBankTotal = kBankAt[kFetch] + kFetchBytes;
constexpr uint32_t kBlock = 32;
static_assert(kBankTotal <= UINT16_MAX && kBoolBytes % kBlock == 0 && kRegBytes == 128 * kBlock);
static_assert(kConstBytes == 256 * kBlock && kFetchBytes <= 64 * kBlock);
static_assert(std::is_trivially_copyable_v<State>);

constexpr uint64_t kNoConstants[4] = {};  // clears and resolves read none
constexpr uint64_t kNoFetches[1] = {};
constexpr uint32_t kFetchConstBytes = 6 * 4;

struct Change {
    uint16_t at;  // in the banks
    uint8_t bytes[kBlock];
};

// draws, clears and queries go to the render thread this many at a time; every other command at once
constexpr size_t kWakeBatch = 32;
constexpr size_t kRunBatch = 32;  // commands the render thread takes per lock
constexpr size_t kBatchDraws = 512;  // draws in a row it takes past that for a renderer recording them side by side
constexpr uint32_t kSpins = 4096;  // pauses before a fence wait yields, about what a batch takes
constexpr std::chrono::microseconds kBatchWait{200};  // the render thread stays awake this long for the next batch

enum class Op { Draw, Clear, Resolve, Copy, Present, BeginQuery, EndQuery, Poll, Signal, Job, Hook };

struct Command {
    Op op = Op::Draw;
    uint64_t seq = 0;
    StateRest state;              // all but regs and the banks
    uint32_t banks = 0;           // bit per bank the state has
    std::vector<Change> changes;  // the banks' blocks that differ from the command before
    DrawArgs draw;
    std::vector<StreamFetch> streams;
    std::vector<uint8_t> data;  // indices, then each stream's vertices; Hook: its floats
    ExportStream exports;       // Draw: the guest memory its shader writes
    bool held = false;          // its buffers held read only until it runs, in place of a copy
    ResolveArgs resolve;
    CopyArgs copy;
    uint32_t flags = 0;
    float color[4] = {};
    float z = 1;
    uint32_t stencil = 0;
    Rect rect{};
    bool has_rect = false;
    uint32_t front[6] = {};
    bool capture = false;  // Present: the renderer saves the frame after it
    uint32_t query = 0;
    uint64_t ended = 0;  // Poll: the EndQuery it asks about
    uint32_t id = 0;     // Hook
    uint32_t* where = nullptr;  // Signal
    uint32_t value = 0;
    bool lands = false;  // Signal: draws before it exported memory the title reads without a lock
    std::function<void(Backend&, uint64_t)> job;
    std::shared_ptr<Gate> gate;  // Job: opens before it runs, null for none
};

struct EndedQuery {
    uint32_t query;
    uint64_t ended;  // its EndQuery's seq
};

const uint8_t* Bank(const State& s, uint32_t b) {
    const uint8_t* regs = reinterpret_cast<const uint8_t*>(s.regs);
    const uint8_t* from[kBankCount] = {regs, s.consts, s.bools, s.loops, s.fetch};
    return from[b];
}

// the banks of a State in one place, as each side of the queue last saw them
class Banks {
public:
    // the title's side: s's blocks that differ from the last recorded, kept as the new last; of the float constants
    // and fetch constants only the blocks in consts (a bit each, vertex then pixel) and fetches, as the renderer reads
    // only what the shaders read
    void Record(const State& s, Command& c, const uint64_t (&consts)[4], const uint64_t (&fetches)[1]) {
        c.state = s;
        c.banks |= 1u << kRegs;
        // recorded last, s left its unchanged blocks as they are here
        const uint64_t(&regs)[2] = &s == last_ ? s.changed_regs : s.kept_regs;
        last_ = &s;
        TakeBlocks(Bank(s, kRegs), kBankAt[kRegs], regs, c);
        for (uint32_t b = kConsts; b < kBankCount; b++) {
            const uint8_t* from = Bank(s, b);
            if (!from) continue;
            c.banks |= 1u << b;
            if (b == kConsts) {
                TakeBlocks(from, kBankAt[b], consts, c);
                continue;
            }
            if (b == kFetch) {
                TakeBlocks(from, kBankAt[b], fetches, c);
                continue;
            }
            if (std::memcmp(from, bytes_ + kBankAt[b], kBankBytes[b]) == 0) continue;
            for (uint32_t i = 0; i < kBankBytes[b]; i += kBlock) Take(from + i, kBankAt[b] + i, c);
        }
    }
    // the render thread's side: c's changes applied, its state in s with the banks pointing here
    void Apply(const Command& c, State& s) {
        // s is the state the command before left: of its registers only the changed blocks are copied
        uint8_t* regs = reinterpret_cast<uint8_t*>(s.regs);
        for (const Change& ch : c.changes) {
            std::memcpy(bytes_ + ch.at, ch.bytes, kBlock);
            if (ch.at < sizeof(s.regs)) std::memcpy(regs + ch.at, ch.bytes, kBlock);
        }
        static_cast<StateRest&>(s) = c.state;
        const uint8_t** to[kBankCount] = {nullptr, &s.consts, &s.bools, &s.loops, &s.fetch};
        for (uint32_t b = kConsts; b < kBankCount; b++) {
            bool carried = c.banks >> b & 1;
            *to[b] = carried ? bytes_ + kBankAt[b] : nullptr;
        }
    }

private:
    // the blocks of a bank with their bit set in mask
    template <size_t N>
    void TakeBlocks(const uint8_t* from, uint32_t bank_at, const uint64_t (&mask)[N], Command& c) {
        for (uint32_t w = 0; w < N; w++) {
            // a whole span read, as a relative read takes them, mostly matches: one compare first
            uint32_t span = w * 64 * kBlock;
            if (mask[w] == ~0ull && std::memcmp(from + span, bytes_ + bank_at + span, 64 * kBlock) == 0) continue;
            for (uint64_t m = mask[w]; m; m &= m - 1) {
                uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlock;
                Take(from + at, bank_at + at, c);
            }
        }
    }
    // the block at in the banks, when it differs from the last recorded
    void Take(const uint8_t* from, uint32_t at, Command& c) {
        uint8_t* last = bytes_ + at;
        if (std::memcmp(from, last, kBlock) == 0) return;
        std::memcpy(last, from, kBlock);
        Change& ch = c.changes.emplace_back();
        ch.at = uint16_t(at);
        std::memcpy(ch.bytes, last, kBlock);
    }

    alignas(64) uint8_t bytes_[kBankTotal] = {};
    const State* last_ = nullptr;  // the State recorded last
};

// the fetch bank's blocks holding the texture fetch constants a shader samples
void AddFetchBlocks(const ShaderInfo& info, uint64_t& blocks) {
    for (const TextureBinding& t : info.textures) {
        uint32_t first = t.fetch * kFetchConstBytes;
        for (uint32_t b = first / kBlock; b <= (first + kFetchConstBytes - 1) / kBlock; b++) blocks |= 1ull << b;
    }
}

// a 32 bit index in host order; the swaps of xenos::SwapEndian, inline
uint32_t SwapIndex32(uint32_t v, xenos::Endian e) {
    switch (e) {
        case xenos::Endian::Swap8In16: return (v & 0xFF00FF00u) >> 8 | (v & 0x00FF00FFu) << 8;
        case xenos::Endian::Swap8In32: return __builtin_bswap32(v);
        case xenos::Endian::Swap16In32: return v >> 16 | v << 16;
        default: return v;
    }
}

// the vertices a draw reads, strip cuts left out; false for none
bool VertexRange(const DrawArgs& a, int64_t& low, int64_t& high) {
    if (!a.indices) {
        low = a.start;
        high = int64_t(a.start) + a.count;
        return a.count != 0;
    }
    uint32_t min = UINT32_MAX;
    uint32_t max = 0;
    auto take = [&](uint32_t v) {
        if (v == 0xFFFF || v == 0xFFFFFFFF) return;
        min = std::min(min, v);
        max = std::max(max, v);
    };
    xenos::Endian e = xenos::Endian(a.index_endian);
    if (a.index32) {
        for (uint32_t i = 0; i < a.count; i++) {
            uint32_t v;
            std::memcpy(&v, a.indices + i * 4, 4);
            take(SwapIndex32(v, e));
        }
    } else {
        // of the swaps only 8 in 16 stays within a 16 bit index; a cut (0xFFFF) never lowers the minimum and counts
        // as 0 for the maximum, which keeps the loop free of branches
        bool swap = e == xenos::Endian::Swap8In16;
        uint16_t lo = 0xFFFF;
        uint16_t hi = 0;
        for (uint32_t i = 0; i < a.count; i++) {
            uint16_t v;
            std::memcpy(&v, a.indices + i * 2, 2);
            v = swap ? __builtin_bswap16(v) : v;
            lo = std::min(lo, v);
            hi = std::max(hi, uint16_t(v == 0xFFFF ? 0 : v));
        }
        min = lo;
        max = hi;
    }
    low = int64_t(min) + a.base_vertex;
    high = int64_t(max) + a.base_vertex + 1;
    return min <= max;
}

// the bytes of each stream the draw reads, once per stream and stride
void CopyDraw(const DrawArgs& a, size_t stream_count, bool whole, Command& c) {
    c.draw = a;
    c.streams.assign(a.streams, a.streams + (a.streams ? stream_count : 0));
    c.draw.streams = c.streams.empty() ? nullptr : c.streams.data();
    // read as the draw runs, before the render thread signals a fence past it
    if (a.fenced) return;
    int64_t low = 0;
    int64_t high = UINT32_MAX;
    // a shader computing its fetch indices may read any vertex of a stream
    bool any = whole || VertexRange(a, low, high);
    size_t index_bytes = a.indices ? size_t(a.count) * (a.index32 ? 4 : 2) : 0;

    // a draw has a few streams: a linear search, in memory kept from draw to draw
    struct Span {
        const uint8_t* data;
        uint32_t stride;
        uint32_t first, end;
        size_t at;
    };
    static thread_local std::vector<Span> spans;
    spans.clear();
    auto find = [&](const StreamFetch& sf) {
        uint32_t stride = std::max(sf.fetch.stride, 4u);
        auto same = [&](const Span& p) { return p.data == sf.data && p.stride == stride; };
        return std::find_if(spans.begin(), spans.end(), same);
    };
    size_t total = index_bytes;
    for (const StreamFetch& sf : c.streams) {
        uint32_t stride = std::max(sf.fetch.stride, 4u);
        if (find(sf) != spans.end()) continue;
        Span& span = spans.emplace_back();
        uint64_t first = std::max<uint64_t>(uint64_t(std::max<int64_t>(low, 0)) * stride, sf.first);
        uint64_t end = std::min<uint64_t>(uint64_t(std::max<int64_t>(high, 0)) * stride, sf.size);
        if (!sf.data || !any || end <= first) first = end = sf.first;
        span = {sf.data, stride, uint32_t(first), uint32_t(end), total};
        total += end - first;
    }

    c.data.resize(total);
    if (index_bytes) {
        std::memcpy(c.data.data(), a.indices, index_bytes);
        c.draw.indices = c.data.data();
    }
    for (StreamFetch& sf : c.streams) {
        const Span& span = *find(sf);
        uint8_t* to = c.data.data() + span.at;
        if (span.end > span.first) std::memcpy(to, sf.data + (span.first - sf.first), span.end - span.first);
        sf.data = to;
        sf.first = span.first;
        sf.size = span.end;
    }
}

// the 32 byte blocks of mask, a bit each, from one bank into another
void CopyBlocks(const uint8_t* from, uint8_t* to, const uint64_t (&mask)[4]) {
    for (uint32_t w = 0; w < 4; w++) {
        for (uint64_t m = mask[w]; m;) {
            uint32_t first = uint32_t(std::countr_zero(m));
            uint32_t run = uint32_t(std::countr_one(m >> first));
            uint32_t at = (w * 64 + first) * kBlock;
            std::memcpy(to + at, from + at, run * kBlock);
            m = first + run < 64 ? m & (~0ull << (first + run)) : 0;
        }
    }
}

// a queued draw's buffers copied into it, as for a draw whose buffers the title may rewrite at once
void Detach(Command& c, bool whole) {
    static thread_local std::vector<StreamFetch> streams;
    streams = c.streams;
    DrawArgs a = c.draw;
    a.streams = streams.empty() ? nullptr : streams.data();
    a.fenced = false;
    CopyDraw(a, streams.size(), whole, c);
}

// a queued draw's buffers held read only until the render thread runs it, in place of a copy; false when any of them
// is written too often to hold
bool HoldDraw(const Command& c, bool whole) {
    const DrawArgs& a = c.draw;
    auto hold = [&](const uint8_t* bytes, uint64_t size) {
        if (!bytes || !size) return true;
        uint64_t at = uint64_t(bytes - mem::Base());
        if (at != uint32_t(at) || !mem::InPhysical(uint32_t(at))) return false;
        return mem::Hold(mem::PhysicalFromVirtual(uint32_t(at)), uint32_t(size), c.seq);
    };
    int64_t low = 0;
    int64_t high = UINT32_MAX;
    bool any = whole || VertexRange(a, low, high);
    bool held = !a.indices || hold(a.indices, uint64_t(a.count) * (a.index32 ? 4 : 2));
    for (const StreamFetch& sf : c.streams) {
        uint32_t stride = std::max(sf.fetch.stride, 4u);
        uint64_t first = std::max<uint64_t>(uint64_t(std::max<int64_t>(low, 0)) * stride, sf.first);
        uint64_t end = std::min<uint64_t>(uint64_t(std::max<int64_t>(high, 0)) * stride, sf.size);
        if (any && end > first) held = hold(sf.data + (first - sf.first), end - first) && held;
    }
    return held;
}

// a fence, or a write into a held page: the render thread runs on until it has run the draws before; its own writes go
// on
std::atomic<uint64_t>* g_ran = nullptr;
std::thread::id g_render_thread;
std::atomic<bool> g_render_running{false};  // a stopped render thread runs nothing more, so nothing waits on it

void WaitForRan(uint64_t until) {
    if (!g_ran || std::this_thread::get_id() == g_render_thread) return;
    auto start = std::chrono::steady_clock::now();
    bool reported = false;
    for (uint32_t spins = 0; g_render_running && g_ran->load(std::memory_order_acquire) < until; spins++) {
        if (spins < kSpins) {
            _mm_pause();
            continue;
        }
        std::this_thread::yield();
        if (!reported && std::chrono::steady_clock::now() - start > std::chrono::seconds(1)) {
            reported = true;
            LOGE("GPU: the title waits on draw %llu, the render thread is at %llu",
                 (unsigned long long)until, (unsigned long long)g_ran->load());
        }
    }
}

// a big endian fence stored at where, unless a later one is there already
void PassFence(uint32_t* where, uint32_t value) {
    std::atomic_ref<uint32_t> at(*where);
    uint32_t now = at.load(std::memory_order_relaxed);
    auto later = [&] { return int32_t(__builtin_bswap32(value) - __builtin_bswap32(now)) > 0; };
    while (later() && !at.compare_exchange_weak(now, value, std::memory_order_release)) {
    }
}

class ThreadedBackend final : public Backend {
public:
    explicit ThreadedBackend(app::Renderer renderer) : renderer_(renderer) {
        std::fill(std::begin(answered_), std::end(answered_), kNotEnded);
        std::fill(std::begin(polled_), std::end(polled_), kNotEnded);
    }
    ~ThreadedBackend() override {
        {
            std::lock_guard lock(queue_lock_);
            stop_ = true;
            for (Gated& g : gates_) {
                *g.gate = true;
                g.gate->notify_all();
            }
        }
        g_render_running = false;
        ready_.notify_all();
        if (thread_.joinable()) thread_.join();
        g_ran = nullptr;
    }

    bool Init(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
        LogSupport();
        if (!Start(renderer_) && !StartOther(renderer_)) return false;
        thread_ = std::thread([this] {
            kernel::UseHostCores();
            Run();
        });
        g_render_thread = thread_.get_id();
        g_ran = &ran_;
        g_render_running = true;
        mem::SetHoldWait(WaitForRan);
        return true;
    }
    void Adopt(Shader& s, const std::string& hlsl) override { inner_->Adopt(s, hlsl); }

    void Draw(const State& s, const DrawArgs& a) override {
        if (g_calls) NoteDraw(s, a);
        if (!s.vs) return;
        std::unique_ptr<Command> c = New(Op::Draw);
        const ShaderInfo& vs = inner_->Info(s.vs);
        uint64_t consts[4] = {vs.constants[0], vs.constants[1]};
        uint64_t fetches[1] = {};
        AddFetchBlocks(vs, fetches[0]);
        if (s.ps) {
            const ShaderInfo& ps = inner_->Info(s.ps);
            consts[2] = ps.constants[0];
            consts[3] = ps.constants[1];
            AddFetchBlocks(ps, fetches[0]);
        }
        recorded_banks_.Record(s, *c, consts, fetches);
        CopyDraw(a, vs.fetches.size(), vs.fetch_anywhere, *c);
        ExportStream& e = c->exports = FindExportStream(s);
        if (e.count) {
            exports_.insert(e.base);
            if (!locked_exports_.contains(e.base)) {
                exported_ = true;
                last_export_ = recorded_ + 1;
            }
        }
        Push(std::move(c));
    }
    void Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
               const Rect* rect) override {
        if (g_calls) g_calls.Add("clear flags %X colour %g %g %g %g z %g", flags, color[0], color[1], color[2], color[3], z);
        std::unique_ptr<Command> c = New(Op::Clear);
        recorded_banks_.Record(s, *c, kNoConstants, kNoFetches);
        c->flags = flags;
        std::memcpy(c->color, color, sizeof(c->color));
        c->z = z;
        c->stencil = stencil;
        c->has_rect = rect != nullptr;
        if (rect) c->rect = *rect;
        Push(std::move(c));
    }
    void Resolve(const State& s, const ResolveArgs& r) override {
        if (g_calls) g_calls.Add("resolve %u to %08X format %u clear %X", r.source, r.dst_base, r.dst_format, r.clear);
        std::unique_ptr<Command> c = New(Op::Resolve);
        recorded_banks_.Record(s, *c, kNoConstants, kNoFetches);
        // titles end a pass with the same copy two or three times over; a game's hooks may count them
        bool again = resolve_seq_ == recorded_ && c->changes.empty() && !r.clear && r == resolve_;
        if (again && !s.tiled_width && !g_render_hooks) {
            spare_.push_back(std::move(c));
            return;
        }
        resolve_ = r;
        c->resolve = r;
        resolve_seq_ = Push(std::move(c));
    }
    void HookCommand(const State& s, uint32_t id, const float* p, uint32_t n) override {
        if (g_calls) g_calls.Add("hook command %u", id);
        std::unique_ptr<Command> c = New(Op::Hook);
        recorded_banks_.Record(s, *c, kNoConstants, kNoFetches);
        c->id = id;
        const uint8_t* values = reinterpret_cast<const uint8_t*>(p);
        c->data.assign(values, values + n * sizeof(float));
        Push(std::move(c));
    }
    void Copy(const CopyArgs& a) override {
        if (g_calls) {
            uint32_t from = xenos::DecodeTextureFetch(a.src).base;
            uint32_t to = xenos::DecodeTextureFetch(a.dst).base;
            g_calls.Add("cpu copies or locks: reads %08X writes %08X", from, to);
        }
        std::unique_ptr<Command> c = New(Op::Copy);
        c->copy = a;
        Push(std::move(c));
    }
    void ReadExports(uint32_t base) override {
        if (!exports_.count(base)) return;
        // the caller's lock would keep the gate's opener out; the exports are read at a later call
        if (GateShut()) return;
        if (g_calls) g_calls.Add("cpu waits for the memory exports at %08X", base);
        exports_.clear();
        locked_exports_.insert(base);
        Run([this](Backend&, uint64_t) { LandExports(); });
        WaitForRan(recorded_);
    }
    void MoveBytes(uint32_t to, uint32_t from, uint32_t bytes) override {
        if (g_calls) g_calls.Add("move %u bytes from %08X to %08X", bytes, from, to);
        Run([=, this](Backend&, uint64_t) {
            if (!exported_ranges_.empty()) LandExports();
            mem::Unwatch(to, bytes);
            std::memmove(mem::Base() + to, mem::Base() + from, bytes);
            fences_.fetch_add(1, std::memory_order_release);  // what draws uploaded of that memory is old
        });
    }
    void Present(const uint32_t front[6]) override {
        QueuePresent(front);
        WaitForPresent();
        EndPresent();
    }
    void QueuePresent(const uint32_t front[6]) override {
        bool capture = !g_calls && g_capture.exchange(false);
        if (g_calls) FinishCalls(front);
        std::unique_ptr<Command> c = New(Op::Present);
        std::memcpy(c->front, front, sizeof(c->front));
        c->capture = capture;
        // the renderer numbers its frames from its start
        if (capture) g_calls.Open(call_dir_ = CaptureFolder(queued_presents_ - renderer_first_));
        Push(std::move(c));
        std::lock_guard lock(queue_lock_);
        queued_presents_++;
        last_present_ = recorded_;
    }
    void WaitForPresent() override {
        std::unique_lock lock(queue_lock_);
        presented_.wait(lock, [&] { return presents_ + 1 >= queued_presents_; });
    }
    void EndPresent() override {
        if (GateShut()) return;  // a renderer leaves with nothing left to run
        if (inner_->Lost()) {
            Recover();
        } else if (app::Get().renderer != renderer_) {
            Swap();
        }
    }
    void SetGamma(const uint16_t* ramp) override {
        constexpr size_t kEntries = 3 * 256;
        ramp_.assign(ramp, ramp + kEntries);
        Run([ramp = ramp_](Backend& b, uint64_t) { b.SetGamma(ramp.data()); });
    }
    void BeginQuery(uint32_t query) override {
        if (g_calls) g_calls.Add("begin query %u", query);
        {
            std::lock_guard lock(queue_lock_);
            uint32_t slot = query % kQuerySlots;
            ended_[slot] = kNotEnded;
            open_[slot] = true;
            queries_[slot] = query;
            carried_[slot] = 0;
        }
        std::unique_ptr<Command> c = New(Op::BeginQuery);
        c->query = query;
        Push(std::move(c));
    }
    void EndQuery(uint32_t query) override {
        if (g_calls) g_calls.Add("end query %u", query);
        std::unique_ptr<Command> c = New(Op::EndQuery);
        c->query = query;
        uint64_t seq = Push(std::move(c));
        std::lock_guard lock(queue_lock_);
        ended_[query % kQuerySlots] = seq;
        open_[query % kQuerySlots] = false;
    }
    // pending until the render thread answered, after a present or for a poll the title queues and never waits on;
    // a title polling again without drawing still gets its end and poll run
    bool QueryResult(uint32_t query, uint32_t& samples) override {
        uint32_t slot = query % kQuerySlots;
        uint64_t ended;
        bool queued;
        {
            std::lock_guard lock(queue_lock_);
            ended = ended_[slot];
            queued = ended > ran_ || polled_[slot] == ended;
            if (!queued) {
                if (answered_[slot] == ended) {
                    samples = answers_[slot];
                    return true;
                }
                polled_[slot] = ended;
            }
        }
        if (queued) {
            Flush();
            return false;
        }
        std::unique_ptr<Command> c = New(Op::Poll);
        c->query = query;
        c->ended = ended;
        Push(std::move(c));
        return false;
    }
    void Signal(uint32_t* where, uint32_t value) override {
        std::unique_ptr<Command> c = New(Op::Signal);
        c->where = where;
        c->value = value;
        c->lands = std::exchange(exported_, false);
        {
            std::lock_guard lock(queue_lock_);
            signal_where_ = where;
            signal_value_ = value;
        }
        Push(std::move(c));
    }
    void Run(std::function<void(Backend&, uint64_t)> job) override {
        // a command buffer the title recorded, whose draws only draws.txt lists
        if (g_calls) g_calls.Add("run a job");
        std::unique_ptr<Command> c = New(Op::Job);
        c->job = std::move(job);
        Push(std::move(c));
    }
    void RunAfter(std::shared_ptr<Gate> gate, std::function<void(Backend&, uint64_t)> job) override {
        if (g_calls) g_calls.Add("run a job once its gate opens");
        std::unique_ptr<Command> c = New(Op::Job);
        c->job = std::move(job);
        c->gate = gate;
        {
            std::lock_guard lock(queue_lock_);
            gates_.push_back({recorded_ + 1, std::move(gate)});
        }
        Push(std::move(c));
    }
    bool FencesShut() override {
        std::lock_guard lock(queue_lock_);
        return SignalShut();
    }
    void WaitForGates() override {
        bool leaves = inner_->Lost() || app::Get().renderer != renderer_;
        for (;;) {
            std::shared_ptr<Gate> gate;
            {
                std::lock_guard lock(queue_lock_);
                const Gated* shut = FirstShut();
                if (!shut || (!leaves && shut->seq > last_present_)) return;
                gate = shut->gate;
            }
            gate->wait(false);
        }
    }
    void PassSignals() override {
        while (!FencesShut() && PassNextSignal()) {
        }
    }
    // draws queued before the signal copy what they read now, so the title never waits on the render thread behind
    // it; a queued job can't, so it is waited for, nor draws while exports they may read are not in memory. Draws after
    // it keep reading the title's buffers.
    FenceWait NextFence() override {
        FenceWait f;
        Flush();
        std::lock_guard lock(queue_lock_);
        if (!signal_where_) return f;
        f.more = SignalShut();
        if (f.more) return f;
        auto signal = std::find_if(queue_.begin(), queue_.end(), IsSignal);
        if (signal != queue_.end()) f.more = std::any_of(std::next(signal), queue_.end(), IsSignal);
        if (signal != queue_.end() && (*signal)->lands) {
            f.until = (*signal)->seq;  // it passes once the exports are in memory
            return f;
        }
        bool landed = landed_ >= last_export_;
        uint64_t job = 0;
        for (auto it = queue_.begin(); it != signal; ++it) {
            Command& c = **it;
            if (c.op == Op::Draw && c.draw.fenced && !c.held && !landed) job = c.seq;
            if (c.op == Op::Draw && c.draw.fenced && !c.held && landed) {
                bool whole = c.state.vs->info.fetch_anywhere;
                c.held = HoldDraw(c, whole);
                if (!c.held) Detach(c, whole);
            }
            if (c.op == Op::Job) job = c.seq;
        }
        // none queued: the last one is running or ran
        f.where = signal_where_;
        f.value = signal_value_;
        if (signal != queue_.end()) {
            f.where = (*signal)->where;
            f.value = (*signal)->value;
            free_.push_back(std::move(*signal));
            queue_.erase(signal);
        }
        f.until = std::max(reading_, job);
        return f;
    }
    void WaitForFence(const FenceWait& f) override {
        // the running batch ends sooner than a sleep and its wake would
        WaitForRan(f.until);
        if (!f.where) return;
        fences_.fetch_add(1, std::memory_order_release);
        PassFence(f.where, f.value);
    }
    bool PassNextSignal() override {
        FenceWait f = NextFence();
        WaitForFence(f);
        return f.more;
    }

private:
    struct Exported {
        uint64_t first, end;  // physical
        int64_t low = 0;      // vertices
        int64_t high = 0;
    };
    struct Gated {
        uint64_t seq;
        std::shared_ptr<Gate> gate;
    };

    static bool IsSignal(const std::unique_ptr<Command>& c) { return c->op == Op::Signal; }

    // the first job whose gate is shut, null for none; under queue_lock_
    const Gated* FirstShut() {
        while (!gates_.empty() && *gates_.front().gate) gates_.pop_front();
        return gates_.empty() ? nullptr : &gates_.front();
    }
    bool GateShut() {
        std::lock_guard lock(queue_lock_);
        return FirstShut() != nullptr;
    }
    // under queue_lock_; with no signal queued the last one runs or ran, and the render thread may stand at the gate
    bool SignalShut() {
        const Gated* shut = FirstShut();
        if (!shut) return false;
        auto signal = std::find_if(queue_.begin(), queue_.end(), IsSignal);
        return signal == queue_.end() || shut->seq < (*signal)->seq;
    }

    void NoteDraw(const State& s, const DrawArgs& a) {
        if (!s.vs) return g_calls.Add("draw prim %u count %u without a vertex shader, left out", a.prim, a.count);
        ExportStream e = FindExportStream(s);
        char exports[64] = "";
        if (e.count) std::snprintf(exports, sizeof(exports), " exports %u to %08X", e.count, e.base);
        g_calls.Add("draw prim %u count %u vs %016llx ps %016llx%s", a.prim, a.count,
                   static_cast<unsigned long long>(s.vs->hash), s.ps ? static_cast<unsigned long long>(s.ps->hash) : 0,
                   exports);
    }

    // the title stands still here with the frame's calls made, so its memory is what they were made from
    void FinishCalls(const uint32_t front[6]) {
        g_calls.Add("present %08X", xenos::DecodeTextureFetch(front).base);
        g_calls.Close();
        kernel::WriteState(call_dir_);
    }

    // inner_ made and started, given every shader and the open queries; on the title's thread with the render thread
    // idle
    bool Start(app::Renderer r) {
        inner_ = CreateRenderer(r);
        if (!inner_ || !inner_->Init(width_, height_)) {
            LOGE("Renderer: %s could not be started", app::RendererName(r));
            inner_.reset();
            return false;
        }
        renderer_ = r;
        renderer_first_ = queued_presents_;
        LOGR("Renderer: %s", app::RendererName(r));
        ForEachShader([&](Shader& s, const std::string& hlsl) { inner_->Adopt(s, hlsl); });
        if (!ramp_.empty()) inner_->SetGamma(ramp_.data());
        std::lock_guard lock(queue_lock_);
        for (uint32_t slot = 0; slot < kQuerySlots; slot++)
            if (open_[slot]) inner_->BeginQuery(queries_[slot]);
        return true;
    }

    // the first renderer in order that starts, skip aside; the settings keep it
    bool StartOther(app::Renderer skip) {
        for (app::Renderer r : {app::Renderer::D3D12, app::Renderer::D3D11, app::Renderer::Vulkan}) {
            if (r == skip) continue;
            if (Supported(r)) app::PrepareShaders(r);
            if (!Start(r)) continue;
            LOGR("Renderer: %s in place of %s", app::RendererName(r), app::RendererName(skip));
            app::Get().renderer = r;
            app::Save();
            return true;
        }
        return false;
    }

    // every command run and every query the title may poll answered, then the renderer gone; the title's other
    // threads stay out, as d3d9 holds its lock through Present
    void Stop() {
        std::promise<void> ran;
        Run([&ran](Backend&, uint64_t) { ran.set_value(); });
        ran.get_future().wait();
        AnswerQueries();
        unanswered_.clear();
        inner_.reset();
    }

    // the leaving renderer answers each ended query not answered yet and counts what each open one saw so far; one it
    // can't answer in time counts as all seen
    void AnswerQueries() {
        auto until = std::chrono::steady_clock::now() + kAnswerWait;
        std::lock_guard lock(queue_lock_);
        for (uint32_t slot = 0; slot < kQuerySlots; slot++) {
            bool ended = ended_[slot] && ended_[slot] != kNotEnded && answered_[slot] != ended_[slot];
            if (!open_[slot] && !ended) continue;
            if (open_[slot]) inner_->EndQuery(queries_[slot]);
            uint32_t samples = 0;
            bool done = inner_->QueryResult(queries_[slot], samples);
            while (!done && std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
                done = inner_->QueryResult(queries_[slot], samples);
            }
            if (!done) samples = kAllSeen;
            if (open_[slot]) {
                carried_[slot] = samples;
                continue;
            }
            answered_[slot] = ended_[slot];
            answers_[slot] = samples + carried_[slot];
            polled_[slot] = kNotEnded;
        }
    }

    void Swap() {
        app::Renderer want = app::Get().renderer;
        app::Renderer was = renderer_;
        LOGR("Renderer: %s to %s", app::RendererName(was), app::RendererName(want));
        // before the old one goes, so its last frame stays on screen
        app::PrepareShaders(want);
        Stop();
        if (Start(want)) return;
        app::Get().renderer = was;
        if (Start(was)) {
            app::Save();
        } else if (!StartOther(was)) {
            NoRenderer();
        }
    }

    // the same renderer again only when none of the others starts
    void Recover() {
        app::Renderer lost = renderer_;
        LOGE("Renderer: %s lost the GPU", app::RendererName(lost));
        Stop();
        if (!StartOther(lost) && !Start(lost)) NoRenderer();
    }

    // spare_ refills with every command the render thread finished, in one lock
    std::unique_ptr<Command> New(Op op) {
        if (spare_.empty()) {
            std::lock_guard lock(queue_lock_);
            std::swap(spare_, free_);
        }
        std::unique_ptr<Command> c;
        if (!spare_.empty()) {
            c = std::move(spare_.back());
            spare_.pop_back();
        }
        // the next one, which the render thread read last, is in this core's cache by the next draw
        if (!spare_.empty()) {
            const char* next = reinterpret_cast<const char*>(spare_.back().get());
            for (size_t at = 0; at < sizeof(Command); at += 64) __builtin_prefetch(next + at, 1);
        }
        if (!c) c = std::make_unique<Command>();
        c->op = op;
        c->banks = 0;
        c->changes.clear();
        c->held = false;
        return c;
    }

    // a lock and a wake per draw cost the title more than the render thread waits for a batch; whatever the title
    // may wait on next (present, resolve, copy, fence, job) goes at once, a query's result only when polled again
    uint64_t Push(std::unique_ptr<Command> c) {
        constexpr Op kBatched[] = {Op::Draw, Op::Clear, Op::BeginQuery, Op::EndQuery, Op::Poll, Op::Hook};
        bool now = std::find(std::begin(kBatched), std::end(kBatched), c->op) == std::end(kBatched);
        uint64_t seq = c->seq = ++recorded_;
        pending_.push_back(std::move(c));
        if (now || pending_.size() >= kWakeBatch) Flush();
        return seq;
    }

    void Flush() {
        if (pending_.empty()) return;
        {
            std::lock_guard lock(queue_lock_);
            for (std::unique_ptr<Command>& c : pending_) queue_.push_back(std::move(c));
            queued_.store(recorded_, std::memory_order_release);
        }
        pending_.clear();
        ready_.notify_one();
    }

    // c's banks into state_, the register blocks written noted for Keep
    void ApplyBanks(const Command& c) {
        ran_banks_.Apply(c, state_);
        written_regs_[0] |= state_.kept_regs[0];
        written_regs_[1] |= state_.kept_regs[1];
    }

    void Execute(Command& c) {
        if (c.banks) ApplyBanks(c);
        switch (c.op) {
            case Op::Draw:
                c.draw.fences = fences_.load(std::memory_order_acquire);
                inner_->Draw(state_, c.draw);
                break;
            case Op::Clear:
                inner_->Clear(state_, c.flags, c.color, c.z, c.stencil, c.has_rect ? &c.rect : nullptr);
                break;
            case Op::Resolve: inner_->Resolve(state_, c.resolve); break;
            case Op::Copy: inner_->Copy(c.copy); break;
            case Op::Present:
                if (c.capture) g_capture = true;
                inner_->Present(c.front);
                if (c.capture) g_capture = false;  // a renderer without a capture leaves it
                AnswerEnded();
                break;
            case Op::BeginQuery: inner_->BeginQuery(c.query); break;
            case Op::EndQuery:
                inner_->EndQuery(c.query);
                unanswered_.push_back({c.query, c.seq});
                break;
            case Op::Poll: Answer({c.query, c.ended}); break;
            case Op::Signal:
                if (c.lands) LandExports();
                fences_.fetch_add(1, std::memory_order_release);
                PassFence(c.where, c.value);
                break;
            case Op::Hook:
                inner_->HookCommand(state_, c.id, reinterpret_cast<const float*>(c.data.data()),
                                    uint32_t(c.data.size() / sizeof(float)));
                break;
            case Op::Job:
                if (c.gate) c.gate->wait(false);
                c.gate = nullptr;
                c.job(*inner_, fences_.load(std::memory_order_acquire));
                c.job = nullptr;  // what it holds is the title's again
                break;
        }
    }

    // what the draws exported into guest memory, where the console's GPU has it by now
    void LandExports() {
        inner_->ReadExports(0);
        exported_ranges_.clear();
        landed_ = ran_.load();
        fences_.fetch_add(1, std::memory_order_release);  // what draws uploaded of that memory is old
    }

    // one of the draw's streams is memory a draw before it exported
    bool ReadsExported(const Command& c) const {
        if (exported_ranges_.empty()) return false;
        return std::any_of(c.streams.begin(), c.streams.end(), [&](const StreamFetch& f) {
            uintptr_t at = reinterpret_cast<uintptr_t>(f.data) - reinterpret_cast<uintptr_t>(mem::Base());
            if (!f.data || at > UINT32_MAX) return false;
            uint64_t first = mem::PhysicalFromVirtual(uint32_t(at));
            uint64_t end = first + f.size - f.first;
            return std::any_of(exported_ranges_.begin(), exported_ranges_.end(),
                               [&](const Exported& r) { return first < r.end && r.first < end; });
        });
    }

    static Exported ExportedBy(const Command& c) {
        Exported x{c.exports.base, uint64_t(c.exports.base) + uint64_t(c.exports.count) * c.exports.bytes};
        if (!VertexRange(c.draw, x.low, x.high)) x.high = x.low;
        return x;
    }

    // a draw before it exported to the same memory: the host's GPU runs the two side by side, the console's in order.
    // Draws of other vertices to one stream write elements of their own
    bool ExportsAgain(const Command& c) const {
        if (!c.exports.count || exported_ranges_.empty()) return false;
        Exported x = ExportedBy(c);
        return std::any_of(exported_ranges_.begin(), exported_ranges_.end(), [&](const Exported& r) {
            bool same = r.first == x.first && r.end == x.end;
            return same ? x.low < r.high && r.low < x.high : x.first < r.end && r.first < x.end;
        });
    }

    void NoteExports(const Command& c) {
        if (!c.exports.count) return;
        Exported x = ExportedBy(c);
        auto same = [&](const Exported& r) { return r.first == x.first && r.end == x.end; };
        auto noted = std::find_if(exported_ranges_.begin(), exported_ranges_.end(), same);
        if (noted == exported_ranges_.end()) {
            exported_ranges_.push_back(x);
            return;
        }
        noted->low = std::min(noted->low, x.low);
        noted->high = std::max(noted->high, x.high);
    }

    // a draw with the state it runs in, kept for the renderer to record with the draws around it; of the float
    // constants only the blocks its shaders read
    void Keep(Command& c) {
        Kept& k = kept_[kept_count_++];
        static_cast<StateRest&>(k.state) = state_;
        // a block never written is 0 in both
        const uint8_t* regs = reinterpret_cast<const uint8_t*>(state_.regs);
        CopyBlocks(regs, reinterpret_cast<uint8_t*>(k.state.regs), written_regs_);
        const ShaderInfo& vs = inner_->Info(state_.vs);
        uint64_t read[4] = {vs.constants[0], vs.constants[1]};
        uint64_t fetches[4] = {};
        AddFetchBlocks(vs, fetches[0]);
        if (state_.ps) {
            const ShaderInfo& ps = inner_->Info(state_.ps);
            read[2] = ps.constants[0];
            read[3] = ps.constants[1];
            AddFetchBlocks(ps, fetches[0]);
        }
        uint8_t* banks = k.banks;
        if (state_.consts) {
            CopyBlocks(state_.consts, banks, read);
            k.state.consts = banks;
        }
        auto keep = [&](const uint8_t* from, const uint8_t*& to, uint32_t bank) {
            if (!from) return;
            uint8_t* at = banks + kBankAt[bank] - kRegBytes;
            std::memcpy(at, from, kBankBytes[bank]);
            to = at;
        };
        keep(state_.bools, k.state.bools, kBools);
        keep(state_.loops, k.state.loops, kLoops);
        // only the sampled textures' fetch constants, as Record sends no others
        if (state_.fetch) {
            uint8_t* at = banks + kBankAt[kFetch] - kRegBytes;
            CopyBlocks(state_.fetch, at, fetches);
            k.state.fetch = at;
        }
        k.draw = &c.draw;
        kept_last_ = c.seq;
    }

    // the kept draws recorded, then counted as run
    void DrawKept() {
        if (!kept_count_) return;
        inner_->DrawBatch(kept_count_, [&](size_t i, const State*& s, const DrawArgs*& a) {
            s = &kept_[i].state;
            a = kept_[i].draw;
        });
        kept_count_ = 0;
        ran_.store(kept_last_, std::memory_order_release);
    }

    // a title that polls only its oldest query each frame would never catch up on polls alone
    void AnswerEnded() {
        {
            std::lock_guard lock(queue_lock_);
            std::erase_if(unanswered_, [&](const EndedQuery& q) {
                uint32_t slot = q.query % kQuerySlots;
                return ended_[slot] != q.ended || answered_[slot] == q.ended;
            });
        }
        // the GPU counts them in order, so the first it still counts ends the walk
        auto counted = [&](const EndedQuery& q) { return Answer(q); };
        auto pending = std::find_if_not(unanswered_.begin(), unanswered_.end(), counted);
        unanswered_.erase(unanswered_.begin(), pending);
    }

    // the renderer's result kept for the title, unless the query began again since. False while the GPU counts
    bool Answer(const EndedQuery& q) {
        uint32_t samples = 0;
        // a lost GPU never answers, and a title waiting for it would never present, where the next renderer starts
        bool done = inner_->QueryResult(q.query, samples) || inner_->Lost();
        uint32_t slot = q.query % kQuerySlots;
        std::lock_guard lock(queue_lock_);
        if (ended_[slot] != q.ended) return true;
        polled_[slot] = kNotEnded;
        if (!done) return false;
        answered_[slot] = q.ended;
        answers_[slot] = samples + carried_[slot];
        return true;
    }

    // one lock per batch: the last one finished, the next one taken
    void Run() {
        std::vector<std::unique_ptr<Command>> batch;
        bool gather = false;
        for (;;) {
            {
                std::unique_lock lock(queue_lock_);
                Retire(batch);
                if (queue_.empty()) AwaitBatch(lock);
                ready_.wait(lock, [&] { return stop_ || !queue_.empty(); });
                if (queue_.empty()) return;
                gather = inner_->BatchesDraws();
                Take(batch, gather);
            }
            // draws in a row go to the renderer together, the rest in order between them
            for (std::unique_ptr<Command>& c : batch) {
                if (c->op == Op::Draw && (ReadsExported(*c) || ExportsAgain(*c))) {
                    DrawKept();
                    LandExports();
                }
                if (c->op == Op::Draw && gather && kept_count_ < kBatchDraws) {
                    if (c->banks) ApplyBanks(*c);
                    c->draw.fences = fences_.load(std::memory_order_acquire);
                    Keep(*c);
                    NoteExports(*c);
                    continue;
                }
                DrawKept();
                Execute(*c);
                if (c->op == Op::Draw) NoteExports(*c);
                ran_.store(c->seq, std::memory_order_release);
                // Stop frees the renderer as soon as its job has run
                if (c->op != Op::Job) gather = inner_->BatchesDraws();
            }
            DrawKept();
        }
    }

    // while the title draws the next batch comes within this wait, and it pays for every wake of a sleeping thread
    void AwaitBatch(std::unique_lock<std::mutex>& lock) {
        uint64_t last = queued_.load(std::memory_order_relaxed);
        auto until = std::chrono::steady_clock::now() + kBatchWait;
        lock.unlock();
        while (queued_.load(std::memory_order_acquire) == last && std::chrono::steady_clock::now() < until) _mm_pause();
        lock.lock();
    }

    // under queue_lock_; a present ends the batch, the title waits on it; with gather draws in a row run on past
    // kRunBatch
    void Take(std::vector<std::unique_ptr<Command>>& batch, bool gather) {
        reading_ = 0;
        auto more = [&] {
            if (queue_.empty()) return false;
            if (batch.size() < kRunBatch) return true;
            return gather && batch.size() < kBatchDraws && queue_.front()->op == Op::Draw;
        };
        while (more()) {
            std::unique_ptr<Command>& c = batch.emplace_back(std::move(queue_.front()));
            queue_.pop_front();
            bool lands = c->op == Op::Signal && c->lands;
            if ((c->op == Op::Draw && c->draw.fenced) || c->op == Op::Job || lands) reading_ = c->seq;
            if (c->op == Op::Present) break;
        }
    }

    // under queue_lock_
    void Retire(std::vector<std::unique_ptr<Command>>& batch) {
        for (std::unique_ptr<Command>& c : batch) {
            if (c->op == Op::Present) {
                presents_++;
                presented_.notify_all();
            }
            free_.push_back(std::move(c));
        }
        batch.clear();
    }

    std::unique_ptr<Backend> inner_;
    app::Renderer renderer_;  // inner_'s
    uint32_t width_ = 0;      // the title's back buffer, for a renderer started later
    uint32_t height_ = 0;
    std::vector<uint16_t> ramp_;  // the title's gamma ramp, given again to each renderer started
    Banks recorded_banks_;  // as the title last recorded them
    Banks ran_banks_;       // as the render thread last ran them, for state_
    State state_;           // the command running
    uint64_t written_regs_[4] = {};  // blocks of state_.regs any command wrote, a bit each
    // draws in a row kept with their state for DrawBatch, each its own banks as kBankAt lays them out past regs
    struct Kept {
        State state;
        alignas(64) uint8_t banks[kBankTotal - kRegBytes];
        const DrawArgs* draw = nullptr;
    };
    std::vector<Kept> kept_ = std::vector<Kept>(kBatchDraws);
    size_t kept_count_ = 0;
    uint64_t kept_last_ = 0;  // seq of the last kept draw
    std::vector<Exported> exported_ranges_;  // not in guest memory yet
    std::vector<EndedQuery> unanswered_;  // the render thread's
    std::thread thread_;
    std::mutex queue_lock_;  // the rest below
    std::condition_variable ready_;
    std::condition_variable presented_;
    std::deque<std::unique_ptr<Command>> queue_;
    std::atomic<uint64_t> queued_{0};  // the last command queued
    std::vector<std::unique_ptr<Command>> free_;
    // recording's own, outside the lock: the caller records from one thread at a time
    std::vector<std::unique_ptr<Command>> spare_;
    std::vector<std::unique_ptr<Command>> pending_;  // recorded, not queued yet
    uint64_t recorded_ = 0;
    ResolveArgs resolve_;  // the last one recorded, and its command
    uint64_t resolve_seq_ = 0;
    std::unordered_set<uint32_t> exports_;  // where draws exported memory the title has not read yet
    std::unordered_set<uint32_t> locked_exports_;  // of these, what the title locked before
    bool exported_ = false;  // since the last Signal, to memory it never locked
    uint64_t ended_[kQuerySlots] = {};  // the command that ends each query
    uint64_t answered_[kQuerySlots];    // the EndQuery each answer is for
    uint32_t answers_[kQuerySlots] = {};
    uint64_t polled_[kQuerySlots];  // the EndQuery a queued poll asks about
    bool open_[kQuerySlots] = {};       // begun, not ended
    uint32_t queries_[kQuerySlots] = {};  // the title's number, by slot
    uint32_t carried_[kQuerySlots] = {};  // samples a renderer swapped out counted before the query ended
    std::atomic<uint64_t> ran_{0};
    std::atomic<uint64_t> last_export_{0};  // the last draw that exported to memory the title never locked
    std::atomic<uint64_t> landed_{0};       // exports up to this command are in guest memory
    std::atomic<uint64_t> fences_{0};  // passed, by either thread
    uint64_t queued_presents_ = 0;
    uint64_t renderer_first_ = 0;  // queued_presents_ as inner_ started
    std::filesystem::path call_dir_;  // where g_calls writes
    uint64_t presents_ = 0;
    uint64_t last_present_ = 0;  // its command
    std::deque<Gated> gates_;    // the jobs waiting for one, in order
    uint32_t* signal_where_ = nullptr;  // the last Signal's
    uint32_t signal_value_ = 0;
    uint64_t reading_ = 0;  // the last command of the running batch that reads the title's buffers
    bool stop_ = false;
};

}  // namespace

std::unique_ptr<Backend> Threaded(app::Renderer renderer) {
    return std::make_unique<ThreadedBackend>(renderer);
}

}  // namespace gpu
