// The kernel's XMA functions a title decodes with directly: each context is a host object that decodes inside the
// calls, as far as the title's input packets and free output allow, into 16 bit big endian PCM as the console does.
#include <algorithm>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <utility>

#include "audio/xma.h"
#include "audio/xma_decoder.h"
#include "core/log.h"
#include "kernel/exports.h"
#include "kernel/memory.h"

namespace kernel {

namespace {

using Xma = audio::XmaDecoder;

constexpr uint32_t kOk = 0;
constexpr uint32_t kFail = 0x80004005;  // E_FAIL
constexpr uint32_t kPacketBytes = Xma::kPacketBytes;
constexpr uint32_t kBlockBytes = 256;        // the output buffer's offsets count these
constexpr uint32_t kSubframeSamples = 128;  // per channel, the unit the output is written in
constexpr uint32_t kSampleRates[] = {24000, 32000, 44100, 48000};
constexpr uint32_t kPacketBits = kPacketBytes * 8;
constexpr uint32_t kPacketHeaderBits = 32;
constexpr uint32_t kPacketSkip = 3;  // the header's byte of packets up to the stream's next one
constexpr uint32_t kLoopForever = 255;

// XMA_CONTEXT_INIT
constexpr uint32_t kInitInput0 = 0x00;
constexpr uint32_t kInitInput0Packets = 0x04;
constexpr uint32_t kInitInput1 = 0x08;
constexpr uint32_t kInitInput1Packets = 0x0C;
constexpr uint32_t kInitOutput = 0x14;
constexpr uint32_t kInitOutputBlocks = 0x18;
constexpr uint32_t kInitStereo = 0x24;
constexpr uint32_t kInitSampleRate = 0x28;
// the loop: the first and the last frame in it as bits into the input buffer, its count, the last subframe of the last
// frame, the first of the first
constexpr uint32_t kInitLoopStart = 0x2C;
constexpr uint32_t kInitLoopEnd = 0x30;
constexpr uint32_t kInitLoopCount = 0x34;
constexpr uint32_t kInitLoopLastSubframe = 0x35;
constexpr uint32_t kInitLoopFirstSubframe = 0x36;

struct Context {
    uint32_t input[2] = {};
    uint32_t packets[2] = {};
    bool input_valid[2] = {};
    uint32_t current = 0;  // the input buffer being read
    uint32_t packet = 0;   // in it
    uint32_t output = 0;
    uint32_t blocks = 0;
    uint32_t write = 0;  // blocks
    uint32_t read = 0;
    uint32_t taken = 0;        // bytes of the block at read consumed already
    bool interleaved = false;  // other streams' packets lie between its own
    bool output_valid = false;
    bool enabled = false;
    uint32_t channels = 1;
    uint32_t rate = 0;
    uint32_t loops = 0;
    uint32_t loop_bits[2] = {};
    uint32_t loop_subframes[2] = {};
    uint32_t loop_start = 0;  // samples into the input buffer
    uint32_t loop_end = 0;    // 0 where it ends in another
    uint32_t at = 0;          // samples of it written
    bool late_done = true;    // the decoder's next kLate samples were played already or come before the sound
    std::unique_ptr<Xma> decoder;
    std::vector<int16_t> pcm;  // decoded and not yet written, from pcm_at
    size_t pcm_at = 0;
};

// the console decodes them side by side: under one lock for all, a slow thread's sound held up the title's mixer
struct Held {
    std::mutex lock;
    Context context;
};

std::mutex g_lock;  // of the list
std::unordered_map<uint32_t, std::shared_ptr<Held>> g_contexts;  // by the handle the title holds

// a physical address as the title may pass one, else its own pointer
uint32_t Virtual(uint32_t address) {
    return address && address < mem::kPhysicalSize ? mem::VirtualFromPhysical(address) : address;
}

std::shared_ptr<Held> Find(uint32_t handle) {
    std::lock_guard lock(g_lock);
    auto it = g_contexts.find(handle);
    return it != g_contexts.end() ? it->second : nullptr;
}

// the loop's samples in the input buffer being read, once its data is there
void FindLoop(Context& c) {
    c.at = c.loop_end = 0;
    uint32_t bytes = c.packets[c.current] * kPacketBytes;
    if (!c.loops || !c.loop_bits[1] || c.loop_bits[1] >= bytes * 8) return;
    auto* buffer = static_cast<const uint8_t*>(HostPtr(c.input[c.current]));
    auto sample = [&](uint32_t bit, uint32_t subframe) {
        uint32_t frame = Xma::FrameAt(buffer, bytes, bit);
        return frame * Xma::kFrameSamples + subframe * kSubframeSamples;
    };
    c.loop_start = sample(c.loop_bits[0], c.loop_subframes[0]);
    c.loop_end = sample(c.loop_bits[1], c.loop_subframes[1] + 1);
}

bool Loops(const Context& c) { return c.loops && c.loop_end; }

// packets of the current input buffer decoded until count samples a channel wait; false where it has fewer
bool DecodeBuffer(Context& c, size_t count) {
    while (c.pcm.size() - c.pcm_at < count * c.channels) {
        if (c.packet >= c.packets[c.current]) return false;
        auto* packet = static_cast<const uint8_t*>(HostPtr(c.input[c.current] + c.packet * kPacketBytes));
        c.packet += c.interleaved ? 1 + packet[kPacketSkip] : 1;
        size_t before = c.pcm.size();
        c.decoder->Packet(packet, c.pcm);
        if (!c.late_done || c.pcm.size() == before) continue;
        auto first = c.pcm.begin() + ptrdiff_t(before);
        c.pcm.erase(first, first + ptrdiff_t(Xma::kLate * c.channels));
        c.late_done = false;
    }
    return true;
}

// the last frame's late samples while no frame follows, as the console gives every frame whole. A loop's tail comes
// after them
bool DecodeLate(Context& c) {
    if (c.late_done) return false;
    c.decoder->Finish(nullptr, 0, c.pcm);
    if (!Loops(c)) c.pcm.resize(c.pcm.size() - Xma::kTail * c.channels);
    c.late_done = true;
    return true;
}

// from the loop's end back to its start. The end dies away over it when that is where the sound starts
void Turn(Context& c) {
    if (!DecodeBuffer(c, Xma::kTail)) DecodeLate(c);
    std::vector<int16_t> tail(c.pcm.begin() + ptrdiff_t(c.pcm_at), c.pcm.end());
    tail.resize(c.loop_start < Xma::kFrameSamples ? Xma::kTail * c.channels : 0);
    if (c.loops != kLoopForever) c.loops--;
    c.decoder->Restart();
    c.late_done = true;
    c.pcm.clear();
    c.pcm_at = 0;
    c.packet = 0;
    c.at = c.loop_start;
    DecodeBuffer(c, c.loop_start + Xma::kTail);
    c.pcm_at = size_t(c.loop_start) * c.channels;
    c.pcm.resize(std::max(c.pcm.size(), c.pcm_at + tail.size()));
    audio::AddTail(tail, c.pcm.begin() + ptrdiff_t(c.pcm_at));
}

// the next packet decoded; false once both input buffers are spent
bool ReadPacket(Context& c) {
    if (!c.input_valid[c.current]) return false;
    if (!c.packet) FindLoop(c);
    bool more = DecodeBuffer(c, (c.pcm.size() - c.pcm_at) / c.channels + 1);
    // a buffer that loops is kept until it is done with that
    if (c.packet < c.packets[c.current] || (Loops(c) && (more || DecodeLate(c)))) return true;
    c.packet -= c.packets[c.current];  // skipped in the next buffer
    c.input_valid[c.current] = false;
    c.current ^= 1;
    return true;
}

// a bit offset into the input buffer; the decoder finds a packet's first whole frame itself
void SeekInput(Context& c, uint32_t bits) {
    // no frame starts in the packet when the offset is past the end
    uint32_t last = std::max(c.packets[c.current], 1u) - 1;
    c.packet = std::min(bits / kPacketBits, last);
    if (c.decoder) c.decoder->Jump();
}

uint32_t FreeBlocks(const Context& c) {
    if (!c.output_valid || !c.blocks) return 0;
    return c.read > c.write ? c.read - c.write : c.blocks - c.write + c.read;
}

// enough decoded for a subframe; false while the input is dry, the decoder keeping its place for the next packet
bool Decoded(Context& c, size_t samples) {
    while (c.pcm.size() - c.pcm_at < samples) {
        if (!ReadPacket(c) && !DecodeLate(c)) return false;
    }
    return true;
}

// what the decoder would have done by now: subframes out until the input runs dry or the output is full
void Run(Context& c) {
    if (!c.enabled || !c.decoder) return;
    size_t samples = kSubframeSamples * c.channels;
    uint32_t step = uint32_t(samples * 2 / kBlockBytes);
    uint32_t bytes = c.blocks * kBlockBytes;
    while (Decoded(c, samples)) {
        // write never catches up to read, as titles take equal offsets as empty
        if (FreeBlocks(c) <= step) {
            c.output_valid = false;
            break;
        }
        // a stereo subframe wraps past the end of an odd block count
        uint32_t at = c.write * kBlockBytes;
        for (size_t i = 0; i < samples; i++) {
            uint32_t offset = (at + uint32_t(i) * 2) % bytes;
            W16(c.output + offset, uint16_t(c.pcm[c.pcm_at + i]));
        }
        c.pcm_at += samples;
        c.write = (c.write + step) % c.blocks;
        c.at += kSubframeSamples;
        if (Loops(c) && c.at == c.loop_end) Turn(c);
    }
    c.pcm.erase(c.pcm.begin(), c.pcm.begin() + ptrdiff_t(c.pcm_at));
    c.pcm_at = 0;
}

template <typename F>
uint32_t WithContext(uint32_t handle, uint32_t fail, F f) {
    std::shared_ptr<Held> held = Find(handle);
    if (!held) return fail;
    std::lock_guard lock(held->lock);
    Run(held->context);
    return f(held->context);
}

}  // namespace

// (context out)
KERNEL_EXPORT(0x224, XMACreateContext) {
    uint32_t handle = mem::AllocSystem(16);
    if (!handle) return kFail;
    std::lock_guard lock(g_lock);
    g_contexts[handle] = std::make_shared<Held>();
    W32(a[0], handle);
    return kOk;
}

// (context, init)
KERNEL_EXPORT(0x225, XMAInitializeContext) {
    std::shared_ptr<Held> held = Find(a[0]);
    if (!held) return kFail;
    std::lock_guard lock(held->lock);
    Context* c = &held->context;
    uint32_t init = a[1];
    Context before = std::move(*c);
    *c = Context{};
    c->input[0] = Virtual(R32(init + kInitInput0));
    c->packets[0] = R32(init + kInitInput0Packets);
    c->input[1] = Virtual(R32(init + kInitInput1));
    c->packets[1] = R32(init + kInitInput1Packets);
    c->output = Virtual(R32(init + kInitOutput));
    c->blocks = R32(init + kInitOutputBlocks);
    c->channels = R32(init + kInitStereo) ? 2 : 1;
    c->loops = R8(init + kInitLoopCount);
    c->loop_bits[0] = R32(init + kInitLoopStart);
    c->loop_bits[1] = R32(init + kInitLoopEnd);
    c->loop_subframes[0] = R8(init + kInitLoopFirstSubframe);
    c->loop_subframes[1] = R8(init + kInitLoopLastSubframe);
    c->rate = kSampleRates[R32(init + kInitSampleRate) & 3];
    // some titles do this for every sound and seek, and a new decoder takes 0.3 ms
    if (before.decoder && before.rate == c->rate && before.channels == c->channels) {
        c->decoder = std::move(before.decoder);
        c->decoder->Restart();
    } else {
        c->decoder = std::make_unique<Xma>(c->rate, c->channels);
    }
    return kOk;
}

KERNEL_EXPORT(0x226, XMAReleaseContext) {
    std::lock_guard lock(g_lock);
    if (g_contexts.erase(a[0])) mem::FreeSystem(a[0]);
    return kOk;
}

KERNEL_EXPORT(0x227, XMAEnableContext) {
    return WithContext(a[0], kFail, [](Context& c) {
        c.enabled = true;
        Run(c);
        return kOk;
    });
}

// (context, wait): decoding happens inside the calls, so nothing is ever left to wait for
KERNEL_EXPORT(0x228, XMADisableContext) {
    return WithContext(a[0], kFail, [](Context& c) {
        c.enabled = false;
        return kOk;
    });
}

KERNEL_EXPORT(0x229, XMAGetOutputBufferWriteOffset) {
    return WithContext(a[0], 0, [](Context& c) { return c.write; });
}

KERNEL_EXPORT(0x22A, XMASetOutputBufferReadOffset) {
    uint32_t offset = a[1];
    return WithContext(a[0], kFail, [&](Context& c) {
        c.read = c.blocks ? offset % c.blocks : 0;
        return kOk;
    });
}

KERNEL_EXPORT(0x22B, XMAGetOutputBufferReadOffset) {
    return WithContext(a[0], 0, [](Context& c) { return c.read; });
}

KERNEL_EXPORT(0x22C, XMASetOutputBufferValid) {
    return WithContext(a[0], kFail, [](Context& c) {
        c.output_valid = true;
        Run(c);
        return kOk;
    });
}

KERNEL_EXPORT(0x22D, XMAIsOutputBufferValid) {
    return WithContext(a[0], 0, [](Context& c) { return uint32_t(c.output_valid); });
}

KERNEL_EXPORT(0x22E, XMASetInputBuffer0Valid) {
    return WithContext(a[0], kFail, [](Context& c) {
        c.input_valid[0] = true;
        Run(c);
        return kOk;
    });
}

KERNEL_EXPORT(0x22F, XMAIsInputBuffer0Valid) {
    return WithContext(a[0], 0, [](Context& c) { return uint32_t(c.input_valid[0]); });
}

KERNEL_EXPORT(0x230, XMASetInputBuffer1Valid) {
    return WithContext(a[0], kFail, [](Context& c) {
        c.input_valid[1] = true;
        Run(c);
        return kOk;
    });
}

KERNEL_EXPORT(0x231, XMAIsInputBuffer1Valid) {
    return WithContext(a[0], 0, [](Context& c) { return uint32_t(c.input_valid[1]); });
}

// (context, bits into the input buffer)
KERNEL_EXPORT(0x237, XMASetInputBufferReadOffset) {
    uint32_t bits = a[1];
    return WithContext(a[0], kFail, [&](Context& c) {
        SeekInput(c, bits);
        return kOk;
    });
}

// a packet not read yet starts past its header
KERNEL_EXPORT(0x238, XMAGetInputBufferReadOffset) {
    return WithContext(a[0], 0, [](Context& c) { return c.packet * kPacketBits + kPacketHeaderBits; });
}

namespace xma {

uint32_t Open(const Output& output) {
    uint32_t handle = mem::AllocSystem(16);
    if (!handle) return 0;
    auto held = std::make_shared<Held>();
    Context* c = &held->context;
    c->output = output.buffer;
    c->blocks = output.blocks;
    c->channels = output.channels;
    c->rate = kSampleRates[output.rate & 3];
    c->output_valid = true;
    c->interleaved = true;
    c->decoder = std::make_unique<Xma>(c->rate, c->channels);
    std::lock_guard lock(g_lock);
    g_contexts[handle] = std::move(held);
    return handle;
}

void Close(uint32_t context) {
    std::lock_guard lock(g_lock);
    if (g_contexts.erase(context)) mem::FreeSystem(context);
}

void Enable(uint32_t context, bool on) {
    std::shared_ptr<Held> held = Find(context);
    if (!held) return;
    std::lock_guard lock(held->lock);
    held->context.enabled = on;
    Run(held->context);
}

bool TakesInput(uint32_t context) {
    return WithContext(context, 0, [](Context& c) { return uint32_t(!c.input_valid[0] || !c.input_valid[1]); });
}

bool Submit(uint32_t context, uint32_t data, uint32_t packets) {
    return WithContext(context, 0, [&](Context& c) {
        uint32_t to = c.input_valid[c.current] ? c.current ^ 1 : c.current;
        if (c.input_valid[to]) return 0u;
        c.input[to] = data;
        c.packets[to] = packets;
        c.input_valid[to] = true;
        return 1u;
    });
}

bool Idle(uint32_t context) {
    return WithContext(context, 1, [](Context& c) {
        return uint32_t(!c.input_valid[0] && !c.input_valid[1] && c.pcm.empty() && c.late_done);
    });
}

namespace {
uint32_t BytesOut(const Context& c) {
    if (!c.blocks) return 0;
    return (c.write + c.blocks - c.read) % c.blocks * kBlockBytes - c.taken;
}
}  // namespace

uint32_t Available(uint32_t context) {
    return WithContext(context, 0, [](Context& c) { return BytesOut(c); });
}

uint32_t Consume(uint32_t context, uint32_t bytes, uint32_t& at) {
    return WithContext(context, 0, [&](Context& c) {
        uint32_t from = c.read * kBlockBytes + c.taken;
        at = c.output + from;
        uint32_t to_end = c.blocks * kBlockBytes - from;
        uint32_t count = std::min({bytes, BytesOut(c), to_end});
        if (!count) return 0u;
        c.read = (from + count) / kBlockBytes % c.blocks;
        c.taken = (from + count) % kBlockBytes;
        c.output_valid = true;
        return count;
    });
}

void Flush(uint32_t context) {
    WithContext(context, 0, [](Context& c) {
        c.input_valid[0] = c.input_valid[1] = false;
        c.current = c.packet = 0;
        c.write = c.read = c.taken = 0;
        c.output_valid = true;
        c.pcm.clear();
        c.pcm_at = 0;
        c.late_done = true;
        c.decoder->Restart();
        return 0u;
    });
}

void Seek(uint32_t context, uint32_t bits) {
    WithContext(context, 0, [&](Context& c) {
        SeekInput(c, bits);
        return 0u;
    });
}

}  // namespace xma

}  // namespace kernel
