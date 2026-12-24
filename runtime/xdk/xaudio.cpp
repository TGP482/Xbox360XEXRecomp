// XAudio (the XDK's audio engine) entry points the title calls, implemented on a host mixer that plays through
// XAudio2. The library's own engine programs the audio hardware, so none of it runs: voices, packets and submixes live
// here, a frame of 256 samples at 48 kHz at a time, as the console mixes. Effects are the title's code, the library's
// reverb among them, and run as such.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "audio/xaudio2.h"
#include "audio/xma_decoder.h"
#include "core/log.h"
#include "cpu/dispatch.h"
#include "kernel/memory.h"
#include "xdk/hle.h"
#include "xdk/layout.h"
#include "xdk/sound_capture.h"

// a title with no XAudio named leaves the engine out
#ifdef SUB_XAudioInitialize

using namespace kernel;

namespace xaudio {

// a running capture keeps the guest memory calls read
using sound::GF;
using sound::R16;
using sound::R32;
using sound::R8;
using sound::W16;
using sound::W32;
using sound::W8;

namespace {

constexpr uint32_t kRate = audio::kOutputRate;
constexpr uint32_t kFrame = sound::kFrame;  // samples per channel the engine mixes at a time
constexpr uint32_t kMasterChannels = 6;  // front left, front right, centre, LFE, back left, back right
constexpr uint32_t kMaxChannels = 8;
constexpr uint32_t kHandleBytes = 0x100;
constexpr uint32_t kSourcePartAt = 0x80;  // the source methods' object, inside the voice's block
constexpr uint32_t kVtableBytes = 0x80;
constexpr uint32_t kOk = 0;
constexpr uint32_t kFail = 0x80004005;        // E_FAIL
constexpr uint32_t kInvalidArg = 0x80070057;  // E_INVALIDARG
constexpr int kEnginePriority = 15;  // the library's own thread sets it
constexpr uint32_t kXmaPacketBytes = audio::XmaDecoder::kPacketBytes;
constexpr uint32_t kXmaPacketsPerFrame = 16;  // a working stream needs one or two

// an effect table: {u8 count, entries of 12 bytes {u8 id, GetSize, Create}}. An effect's vtable has GetInfo(this,
// {u8 flags, u16 at 2, the frames it rings on after its input ends} out) at 8, GetParam and SetParam(this, param, type,
// value) and Process(this, in, out)
constexpr uint32_t kTableEntryBytes = 12;
constexpr uint32_t kTableCreate = 0x08;
constexpr uint32_t kInitTable = 0x04;  // in XAudioInitialize's init
constexpr uint32_t kEffectRelease = 0x04;
constexpr uint32_t kEffectInfo = 0x08;
constexpr uint32_t kEffectGetParam = 0x0C;
constexpr uint32_t kEffectSetParam = 0x10;
constexpr uint32_t kEffectProcess = 0x18;
constexpr uint32_t kInfoBytes = 8;
constexpr uint32_t kInfoTail = 2;
// GetInfo's flags, what Process does: one that takes its input and gives an output puts it in another buffer
constexpr uint8_t kWorksInPlace = 0x1;
constexpr uint8_t kTakesInput = 0x2;
constexpr uint8_t kGivesOutput = 0x4;
// the library's effect buffer: effects get the address 8 bytes in, samples are planar floats, 256 per channel
constexpr uint32_t kBufferContext = 0x08;
constexpr uint32_t kBufferRefs = 0x04;
constexpr uint32_t kBufferFormatChannels = 0x0D;
constexpr uint32_t kBufferFormatRate = 0x10;
constexpr uint32_t kBufferChannels = 0x15;
constexpr uint32_t kBufferRate = 0x18;
constexpr uint32_t kBufferSamples = 0x1C;
constexpr uint32_t kBufferHeader = 0x80;  // the samples follow, 128 byte aligned

// source voice init: type, then PCM channels and rate, or the XMA streams of 8 bytes {rate, u8 channels}
constexpr uint32_t kSourceType = 0x00;
constexpr uint32_t kPcmChannels = 0x04;
constexpr uint32_t kPcmRate = 0x08;
constexpr uint32_t kXmaStreams = 0x04;
constexpr uint32_t kXmaStream = 0x08;
constexpr uint32_t kXmaStreamBytes = 8;
constexpr uint32_t kXmaStreamChannels = 0x04;
constexpr uint32_t kSourceEffects = 0x44;
constexpr uint32_t kSourceOutput = 0x48;
// packet done callback fn({context, packet context, status}) and its context
XDK_VALUE kSourceDoneCallback = XDK_XAudio_SourceDoneCallback;
XDK_VALUE kSourceDoneContext = XDK_XAudio_SourceDoneContext;
constexpr uint32_t kDoneInfoBytes = 12;
constexpr uint32_t kAborted = 0x80004004;  // E_ABORT, a flushed packet's status
// 16 bit PCM is 1 in every build, the other numbers move between builds
constexpr uint32_t kTypePcm = 1;
XDK_VALUE kTypePcm8 = XDK_XAudio_SourcePcm8;
XDK_VALUE kTypeFloat = XDK_XAudio_SourceFloat;
XDK_VALUE kTypeXma = XDK_XAudio_SourceXma;
// submix voice init: its input format {u8 type, u8 channels, u32 rate the library does not use}, then the channels its
// effects put out
constexpr uint32_t kSubmixChannels = 0x01;
constexpr uint32_t kSubmixEffectChannels = 0x09;  // 6 when zero
constexpr uint32_t kSubmixEffects = 0x0C;
constexpr uint32_t kSubmixOutput = 0x10;
// packet: buffer, bytes, loop count, loop start and length in bytes (0 to the end)
constexpr uint32_t kPacketBuffer = 0x00;
constexpr uint32_t kPacketBytes = 0x04;
constexpr uint32_t kPacketLoops = 0x08;
constexpr uint32_t kPacketLoopStart = 0x0C;
constexpr uint32_t kPacketLoopLength = 0x10;
// XMA's loop is each stream's own, 12 bytes from kPacketLoopStart {start, end in bits, u8 last subframe, u8 first}
constexpr uint32_t kPacketXmaLoopEnd = 0x10;
constexpr uint32_t kPacketXmaLastSubframe = 0x14;
constexpr uint32_t kPacketXmaFirstSubframe = 0x15;
XDK_VALUE kPacketContext = XDK_XAudio_PacketContext;
// the source part's 8 word packet: loop start and end, then where play starts and ends, in frames
constexpr uint32_t kBufferLoopEnd = 0x10;
constexpr uint32_t kBufferPlayBegin = 0x14;  // XACT seeks a stream here, the frames into its first buffer
constexpr uint32_t kBufferPlayEnd = 0x18;    // 0 to the end
constexpr uint32_t kBufferPacketContext = 0x1C;
constexpr uint32_t kLoopForever = 0xFFFFFFFF;
constexpr uint32_t kMaxLoops = 0xFF;
constexpr uint32_t kSubmixStage = 0x0A;
// new levels of a voice that does not play glide in with its next sound, in the first build only
XDK_VALUE kLevelsGlideIn = XDK_XAudio_LevelsGlideIn;
// GetVoiceState
constexpr uint8_t kStateVoice = 0x20;     // always
constexpr uint8_t kStatePlaying = 0x01;
constexpr uint8_t kStateStarting = 0x02;  // until its first frame
constexpr uint8_t kStateStopping = 0x04;
constexpr uint8_t kStateLast = 0x08;      // no packets follow the queued ones
constexpr uint8_t kStateDry = 0x10;       // it played all it had
constexpr uint8_t kStateDeferred = 0x40;  // Start waits for XAudioStartDeferredVoices
constexpr uint32_t kStopNow = 0x1;     // Stop without its fade
constexpr uint32_t kStopFrames = 10;   // a fade halves the volume each frame, the last one ends at zero; then the
                                       // effects' tail plays if it is longer
constexpr uint32_t kStartDeferred = 0x1;  // Start waits for XAudioStartDeferredVoices
constexpr uint32_t kSubmitLast = 0x1;     // Submit: no packets follow this one
constexpr uint32_t kCallAfterMix = 1;     // RegisterRenderCallback: run once the frame is mixed

struct Voice;

// a level that moves to a new value in a straight line over a frame
struct Level {
    float now = 1;
    float to = 1;
    float At(uint32_t s) const { return now + (to - now) * (float(s) / kFrame); }
};

struct MapEntry {
    uint8_t in;
    uint8_t out;
    Level level;
};

struct Output {
    Voice* dest = nullptr;  // null: the master
    std::vector<MapEntry> map;
};

struct Packet {
    uint32_t buffer = 0;
    uint32_t bytes = 0;
    uint32_t loops = 0;
    uint32_t loop_start = 0;  // frames
    uint32_t loop_end = 0;
    uint32_t play_begin = 0;  // frames
    uint32_t play_end = 0;
    uint32_t context = 0;
    bool begun = false;
};

void FreeAllocator(uint32_t object);

// made by its Create and run by its Process on the mixer thread
struct Effect {
    uint8_t id = 0;
    uint32_t object = 0;  // zero when it could not be made and once released
    uint8_t flags = 0;
    std::atomic<bool> enabled = true;
};

// a voice's effects, each fed by the one before
struct Chain {
    std::deque<Effect> effects;
    uint32_t buffer = 0;  // the voice's frame, a library buffer
    uint32_t tail = 0;    // frames they run on after the voice's input ends
    uint32_t allocator = 0;
    ~Chain() {
        if (buffer) mem::FreeSystem(buffer);
        FreeAllocator(allocator);
    }
};

// a source's two neighbouring samples and the place between them, kept across packets, loops and frames
struct Line {
    std::vector<float> from;
    std::vector<float> to;
    uint32_t place = 0;  // of 2^32
    uint32_t due = 2;    // samples it takes before it plays on
};

struct Voice {
    uint32_t handle = 0;
    uint32_t refs = 1;
    bool source = false;
    uint8_t type = 0;
    uint32_t channels = 1;
    uint32_t rate = kRate;
    float volume = 1;  // as the title set it
    Level level;       // as it plays, moved by the volume and a stop's fade
    float pitch = 0;   // octaves
    std::vector<Output> outputs;
    uint32_t stage = 0;      // submixes mix in stage order
    std::vector<float> mix;  // a submix's input since it last ran
    uint32_t left = 0;       // frames a submix still runs without input
    std::shared_ptr<Chain> chain;  // null without effects
    // source
    std::deque<Packet> packets;
    uint32_t frame = 0;   // the next one in the current packet, or in the XMA samples decoded
    uint32_t played = 0;  // source frames since the voice was made or flushed
    Line line;
    bool fresh = true;  // its next packet does not follow another
    bool started = false;
    bool starting = false;  // no frame since its Start
    bool pending = false;   // a deferred Start
    bool ending = false;    // Discontinuity: stops once its packets are played
    bool dry = false;       // started without packets
    bool drained = false;   // ran out while it stops, so new packets wait for a Start
    uint32_t stopping = 0;  // the frame of the stop's fade it is in, from 1
    uint32_t done_callback = 0;
    uint32_t done_context = 0;
    std::unique_ptr<audio::XmaDecoder> xma;
    std::vector<int16_t> pcm;  // XMA decoded, interleaved
    uint32_t xma_packet = 0;   // next XMA packet in the current buffer
    uint32_t xma_budget = 0;   // XMA packets it may still decode this frame
    bool xma_ready = false;    // samples wait for the mixer, which finds none in the frame that asks for the first
};

struct Callback {
    bool after;
    uint32_t fn;
    uint32_t context;
};

struct Done {
    uint32_t voice;
    uint32_t fn;
    uint32_t context;
    uint32_t packet;
    uint32_t status;
};

std::recursive_mutex g_lock;
std::unordered_map<uint32_t, std::unique_ptr<Voice>> g_voices;  // by the handle the title holds
std::vector<Voice*> g_order;                                     // creation order, submixes mix in it
Voice* g_master = nullptr;                                       // made when a title first asks for it
std::map<uint32_t, Callback> g_callbacks;  // by handle, so they run in the order they came
std::vector<Done> g_done;  // packets the mixer finished, their callbacks run outside g_lock
uint32_t g_next_callback = 1;
uint32_t g_engine_refs = 0;
uint32_t g_next_effect = 0x80;
std::unordered_map<uint8_t, uint32_t> g_effect_create;  // registered id to its Create
std::mutex g_effect_lock;  // held while effect code runs, never together with g_lock
std::once_flag g_started;

// the voice itself, or its source methods' object
Voice* Find(uint32_t handle) {
    auto it = g_voices.find(handle);
    if (it == g_voices.end()) it = g_voices.find(handle - kSourcePartAt);
    return it != g_voices.end() ? it->second.get() : nullptr;
}

// Graph

std::vector<MapEntry> ReadMap(uint32_t map) {
    std::vector<MapEntry> v;
    if (!map) return v;
    uint32_t n = R8(map);
    uint32_t e = R32(map + 4);
    for (uint32_t i = 0; i < n && e; i++) {
        float level = GF(e + i * 8 + 4);
        v.push_back({R8(e + i * 8), R8(e + i * 8 + 1), {level, level}});
    }
    return v;
}

// {u8 count, entries of {voice, channel map}}
std::vector<Output> ReadOutputs(uint32_t output) {
    std::vector<Output> v;
    if (!output) return v;
    uint32_t n = R8(output);
    uint32_t e = R32(output + 4);
    for (uint32_t i = 0; i < n && e; i++) {
        uint32_t dest = R32(e + i * 8);
        Voice* to = dest ? Find(dest) : nullptr;
        if (dest && !to) continue;
        v.push_back({to == g_master ? nullptr : to, ReadMap(R32(e + i * 8 + 4))});
    }
    return v;
}

// the console's default: channel to channel, mono to both fronts, four to the fronts and backs
std::vector<Output> DefaultOutputs(uint32_t channels) {
    Output o;
    if (channels == 1) o.map = {{0, 0, {}}, {0, 1, {}}};
    for (uint32_t c = 0; channels > 1 && c < channels && c < kMasterChannels; c++) {
        uint32_t out = channels == 4 && c >= 2 ? c + 2 : c;
        o.map.push_back({uint8_t(c), uint8_t(out), {}});
    }
    return {o};
}

void PF(uint32_t va, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    W32(va, v);
}

// the allocator object Create takes: alloc(this, bytes) at 0x14, the other slots do nothing. Effects do not free what
// they take, it goes with the voice
std::mutex g_block_lock;
std::unordered_map<uint32_t, std::vector<uint32_t>> g_blocks;  // by their allocator

void AllocatorAlloc(PPCContext& ctx, uint8_t*) {
    uint32_t block = mem::AllocSystem(uint32_t(ctx.r[4]), 128);
    std::lock_guard lock(g_block_lock);
    if (block) g_blocks[uint32_t(ctx.r[3])].push_back(block);
    ctx.r[3] = block;
}
void AllocatorNothing(PPCContext& ctx, uint8_t*) { ctx.r[3] = 0; }

uint32_t NewAllocator() {
    static const uint32_t vtable = [] {
        constexpr uint32_t kSlots = 8;
        constexpr uint32_t kAllocSlot = 0x14 / 4;
        uint32_t vt = mem::AllocSystem(kSlots * 4);
        for (uint32_t i = 0; i < kSlots; i++)
            W32(vt + i * 4, dispatch::HostThunk(i == kAllocSlot ? AllocatorAlloc : AllocatorNothing));
        return vt;
    }();
    uint32_t object = mem::AllocSystem(4);
    W32(object, vtable);
    return object;
}

void FreeAllocator(uint32_t object) {
    if (!object) return;
    std::lock_guard lock(g_block_lock);
    for (uint32_t block : g_blocks[object]) mem::FreeSystem(block);
    g_blocks.erase(object);
    mem::FreeSystem(object);
}

uint32_t NewEffectBuffer(uint32_t channels) {
    uint32_t b = mem::AllocSystem(kBufferHeader + kMaxChannels * kFrame * 4, 128);
    std::memset(HostPtr(b), 0, kBufferHeader);
    W32(b + kBufferRefs, 1);
    W8(b + kBufferFormatChannels, uint8_t(channels));
    W32(b + kBufferFormatRate, kRate);
    W8(b + kBufferChannels, uint8_t(channels));
    W32(b + kBufferRate, kRate);
    W32(b + kBufferSamples, b + kBufferHeader);
    return b;
}

// a guest method of an effect's object
uint32_t CallEffect(PPCContext& ctx, uint32_t object, uint32_t slot, std::initializer_list<uint32_t> args) {
    std::vector<uint32_t> list = {object};
    list.insert(list.end(), args);
    return uint32_t(CallGuest(ctx, kernel::R32(kernel::R32(object) + slot), list.data(), list.size()));
}

void MakeEffect(PPCContext& ctx, Chain& c, Effect& e, uint32_t create, uint32_t init) {
    uint32_t out = mem::AllocSystem(kInfoBytes);
    W32(out, 0);
    uint32_t hr = uint32_t(CallGuest(ctx, create, {init, c.allocator, out}));
    uint32_t object = kernel::R32(out);
    if (!hr && object) hr = CallEffect(ctx, object, kEffectInfo, {out});
    e.flags = kernel::R8(out);
    if (!hr) c.tail = std::max<uint32_t>(c.tail, kernel::R16(out + kInfoTail));
    mem::FreeSystem(out);
    if (hr) LOGR("xaudio: effect %u failed to create (%08X), the voice plays without it", kernel::R8(init), hr);
    else e.object = object;
}

uint32_t CreateOf(uint8_t id) {
    std::lock_guard lock(g_lock);
    auto it = g_effect_create.find(id);
    return it != g_effect_create.end() ? it->second : 0;
}

// {u8 count, entries of pointers to {u8 effect id, init}}; called without g_lock
std::shared_ptr<Chain> MakeChain(PPCContext& ctx, uint32_t chain, uint32_t channels, uint32_t out_channels) {
    if (!chain || sound::g_remixing) return nullptr;
    uint32_t n = R8(chain);
    uint32_t list = R32(chain + 4);
    if (!n || !list) return nullptr;
    auto c = std::make_shared<Chain>();
    c->buffer = NewEffectBuffer(std::max(channels, out_channels));
    c->allocator = NewAllocator();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t init = R32(list + i * 4);
        uint8_t id = R8(init);
        uint32_t create = CreateOf(id);
        Effect& e = c->effects.emplace_back();
        e.id = id;
        if (create) {
            MakeEffect(ctx, *c, e, create, init);
        } else {
            static std::atomic<bool> logged = false;
            if (!logged.exchange(true)) LOGR("xaudio: effect %u is in no table, the voice plays without it", id);
        }
    }
    return c;
}

// a buffer's frame, planar in the guest and interleaved here
void WriteBuffer(uint32_t buffer, const std::vector<float>& samples) {
    uint32_t channels = uint32_t(samples.size() / kFrame);
    W8(buffer + kBufferChannels, uint8_t(channels));
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t s = 0; s < kFrame; s++)
            PF(buffer + kBufferHeader + (c * kFrame + s) * 4, samples[s * channels + c]);
}

void ReadBuffer(uint32_t buffer, std::vector<float>& samples) {
    uint32_t channels = std::min<uint32_t>(kernel::R8(buffer + kBufferChannels), kMaxChannels);
    samples.resize(size_t(kFrame) * channels);
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t s = 0; s < kFrame; s++)
            samples[s * channels + c] = ::GF(buffer + kBufferHeader + (c * kFrame + s) * 4);
}

// a frame through a voice's effects, which may change its channels; with g_effect_lock held
void RunChain(PPCContext& ctx, Chain& chain, std::vector<float>& samples) {
    // two buffers of the engine's own, for effects that do not work in place
    static const uint32_t spare[2] = {NewEffectBuffer(kMasterChannels), NewEffectBuffer(kMasterChannels)};
    uint32_t current = chain.buffer;
    WriteBuffer(current, samples);
    for (Effect& e : chain.effects) {
        if (!e.enabled || !e.object) continue;
        bool reads = (e.flags & (kWorksInPlace | kTakesInput)) != 0;
        bool gives = (e.flags & kGivesOutput) != 0;
        bool moves = gives && (e.flags & kTakesInput);
        if (!reads && !gives) continue;
        uint32_t from = current;
        if (moves) current = spare[current == spare[0]];
        CallEffect(ctx, e.object, kEffectProcess,
                   {reads ? from + kBufferContext : 0, moves || !reads ? current + kBufferContext : 0});
    }
    ReadBuffer(current, samples);
}

void ReleaseChain(PPCContext& ctx, Chain& chain) {
    std::lock_guard lock(g_effect_lock);
    for (Effect& e : chain.effects)
        if (uint32_t object = std::exchange(e.object, 0)) CallEffect(ctx, object, kEffectRelease, {});
}

// Sources

uint32_t BlockAlign(const Voice& v) {
    if (v.type == kTypePcm8) return v.channels;
    if (v.type == kTypeFloat) return v.channels * 4;
    return v.channels * 2;
}

void DropPackets(Voice& v, uint32_t status, std::vector<Done>& done) {
    if (v.done_callback)
        for (const Packet& p : v.packets) done.push_back({v.handle, v.done_callback, v.done_context, p.context, status});
    v.packets.clear();
}

// samples the line took past the place it plays
uint32_t Ahead(const Voice& v) { return v.packets.empty() || v.line.due > 2 ? 0 : 2 - v.line.due; }

uint32_t PacketPosition(const Voice& v) { return v.frame - std::min(v.frame, Ahead(v)); }
uint32_t StreamPosition(const Voice& v) { return v.played - Ahead(v); }

// the voice's current packet loops back, or the next one starts; false once the queue is empty
bool NextPacket(Voice& v) {
    Packet& p = v.packets.front();
    // a loop's XMA is decoded already, from the buffer's start
    if (p.loops) {
        if (p.loops != kLoopForever) p.loops--;
        v.frame = p.loop_start;
        return true;
    }
    if (v.done_callback) g_done.push_back({v.handle, v.done_callback, v.done_context, p.context, kOk});
    v.packets.pop_front();
    v.frame = v.packets.empty() ? 0 : v.packets.front().play_begin;
    v.xma_packet = 0;
    v.pcm.clear();
    return !v.packets.empty();
}

// a frame of the source at position f, channel c, from PCM in guest memory or decoded XMA
float SourceSample(Voice& v, uint32_t f, uint32_t c) {
    if (v.type == kTypeXma) return v.pcm[size_t(f) * v.channels + c] / 32768.0f;
    const Packet& p = v.packets.front();
    if (v.type == kTypePcm8) return (int(kernel::R8(p.buffer + f * BlockAlign(v) + c)) - 128) / 128.0f;
    if (v.type == kTypeFloat) return ::GF(p.buffer + f * BlockAlign(v) + c * 4);
    return int16_t(kernel::R16(p.buffer + f * BlockAlign(v) + c * 2)) / 32768.0f;
}

// decoded XMA up to frame f of the current buffer; false past its end
bool XmaReady(Voice& v, uint32_t f) {
    const Packet& p = v.packets.front();
    uint32_t packets = p.bytes / kXmaPacketBytes;
    if (p.play_end && f >= p.play_end) return false;
    while (v.pcm.size() / v.channels <= f) {
        if (v.xma_packet >= packets || !v.xma_budget) return false;
        v.xma_budget--;
        uint32_t packet = p.buffer + v.xma_packet++ * kXmaPacketBytes;
        sound::Keep(packet, kXmaPacketBytes);
        v.xma->Packet(static_cast<const uint8_t*>(HostPtr(packet)), v.pcm);
        // room for the whole buffer by its first packet, as growing copies a long sound inside a mix frame
        if (v.xma_packet == 1) v.pcm.reserve(v.pcm.size() * packets * 2);
    }
    return true;
}

// the frames the current packet plays to; XMA's own end is where its decoding runs out
uint32_t PacketEnd(Voice& v) {
    const Packet& p = v.packets.front();
    uint32_t end = v.type == kTypeXma ? ~0u : p.bytes / BlockAlign(v);
    if (p.play_end) end = std::min(end, p.play_end);
    return p.loops && p.loop_end ? std::min(p.loop_end, end) : end;
}

bool FrameReady(Voice& v, uint32_t f) { return f < PacketEnd(v) && (v.type != kTypeXma || XmaReady(v, f)); }

// decoding stops for the frame and picks up on the next, so the engine never waits on it
void ReportXmaStall(const Voice& v) {
    static bool logged = false;
    if (std::exchange(logged, true)) return;
    LOGR("xaudio: XMA voice at %u Hz, %u channels, pitch %.2f decodes %u packets a frame without enough samples", v.rate,
         v.channels, v.pitch, kXmaPacketsPerFrame);
}

// PCM the voice may read this frame, for a running capture
void KeepAhead(Voice& v, uint32_t samples) {
    if (v.type == kTypeXma || v.packets.empty()) return;
    uint32_t end = std::min(PacketEnd(v), v.frame + samples);
    if (v.frame < end) sound::Keep(v.packets.front().buffer + v.frame * BlockAlign(v), (end - v.frame) * BlockAlign(v));
}

void Save(Voice& v) {
    using Kind = sound::SoundFormat::Kind;
    Kind kind = Kind::Pcm;
    if (v.type == kTypeXma) kind = Kind::Xma;
    if (v.type == kTypeFloat) kind = Kind::Float;
    uint32_t bits = BlockAlign(v) / v.channels * 8;
    const Packet& p = v.packets.front();
    sound::SavePacket(v.handle, {kind, v.channels, v.rate, bits}, p.buffer, p.bytes, std::exchange(v.fresh, false));
}

// the source's next sample into its line; false when it has none now
bool TakeSample(Voice& v, uint32_t samples_a_frame) {
    constexpr uint32_t kMaxTurns = 64;  // packets or loops that play nothing
    for (uint32_t turns = 0; !v.packets.empty(); turns++) {
        if (FrameReady(v, v.frame)) {
            if (!std::exchange(v.packets.front().begun, true)) Save(v);
            std::swap(v.line.from, v.line.to);
            v.line.to.resize(v.channels);
            for (uint32_t c = 0; c < v.channels; c++) v.line.to[c] = SourceSample(v, v.frame, c);
            v.frame++;
            v.played++;
            return true;
        }
        if (v.type == kTypeXma && !v.xma_budget && v.frame < PacketEnd(v)) {
            ReportXmaStall(v);
            return false;
        }
        if (turns == kMaxTurns) {
            DropPackets(v, kOk, g_done);
            return false;
        }
        NextPacket(v);
        KeepAhead(v, samples_a_frame);
    }
    return false;
}

// input samples per output sample, of 2^32; the library plays at whole Hz
uint64_t StepOf(const Voice& v) {
    constexpr uint32_t kMaxRate = kRate * 1024;  // a wild pitch must not stall the mixer
    float rate = float(v.rate) * std::exp2(v.pitch);
    uint32_t whole = rate < kMaxRate ? uint32_t(rate) : kMaxRate;
    return uint64_t(double(float(whole) / float(kRate)) * 0x1p32);
}

// one output frame of the voice into out (channels interleaved); the last sample waits for one to go to
void RenderSource(Voice& v, float* out) {
    v.xma_budget = kXmaPacketsPerFrame;
    if (v.type == kTypeXma && !std::exchange(v.xma_ready, true)) return;
    uint64_t step = StepOf(v);
    Line& l = v.line;
    uint32_t samples = l.due + uint32_t((step * kFrame) >> 32) + 1;
    KeepAhead(v, samples);
    for (uint32_t s = 0; s < kFrame; s++) {
        for (; l.due; l.due--)
            if (!TakeSample(v, samples)) break;
        if (l.due) break;
        float t = float(l.place) * 0x1p-32f;
        for (uint32_t c = 0; c < v.channels; c++)
            out[s * v.channels + c] = (l.from[c] + (l.to[c] - l.from[c]) * t) * v.level.At(s);
        uint64_t next = l.place + step;
        l.place = uint32_t(next);
        l.due = uint32_t(next >> 32);
    }
    if (v.packets.empty()) v.xma_ready = false;
}

// Mixing

float* Destination(Voice* dest, std::vector<float>& master, uint32_t& channels) {
    if (!dest) {
        channels = kMasterChannels;
        return master.data();
    }
    channels = dest->channels;
    return dest->mix.data();
}

// the submixes a voice goes to run on while it is started, with samples or without
void KeepRunning(Voice& v) {
    for (Output& o : v.outputs)
        if (o.dest) o.dest->left = 1 + (o.dest->chain ? o.dest->chain->tail : 0);
}

// the voice's frame to where it goes; map entries past its or the destination's channels are dropped
void Route(Voice& v, const std::vector<float>& in, std::vector<float>& master) {
    uint32_t in_channels = uint32_t(in.size() / kFrame);
    KeepRunning(v);
    for (Output& o : v.outputs) {
        uint32_t channels = 0;
        float* dst = Destination(o.dest, master, channels);
        for (MapEntry& m : o.map) {
            if (m.in < in_channels && m.out < channels) {
                for (uint32_t s = 0; s < kFrame; s++)
                    dst[s * channels + m.out] += in[s * in_channels + m.in] * m.level.At(s);
            }
            m.level.now = m.level.to;
        }
    }
}

// a started voice that gives no frame has its new levels at once
void Settle(Voice& v) {
    for (Output& o : v.outputs)
        for (MapEntry& m : o.map) m.level.now = m.level.to;
}

// a voice's frame on its way through its effects, which run outside g_lock as their code may wait on title locks whose
// holders call the engine
struct Rendered {
    uint32_t handle;
    std::shared_ptr<Chain> chain;
    std::vector<float> samples;
};

void Halt(Voice& v) {
    v.started = v.starting = v.pending = v.dry = v.drained = false;
    v.stopping = 0;
}

// a source's state moves on by a frame
void NextFrame(Voice& v) {
    if (std::exchange(v.starting, false)) v.level.now = v.level.to;  // it plays at its volume from the first frame
    if (v.stopping > std::max(kStopFrames, v.chain ? v.chain->tail : 0)) Halt(v);
    else if (v.stopping) v.level.to = v.stopping++ < kStopFrames ? v.level.to / 2 : 0;
}

// a voice without packets waits for more, or stops when none follow
void RunDry(Voice& v) {
    v.fresh = true;
    v.dry = !v.stopping && !v.ending;
    v.drained = !v.dry;
    if (v.ending && !v.stopping) v.stopping = 1;
}

std::vector<Rendered> RenderSources() {
    std::vector<Rendered> list;
    std::lock_guard lock(g_lock);
    sound::BeginFrame();
    for (Voice* v : g_order) {
        if (!v->source) continue;
        if (v->started) {
            NextFrame(*v);
            KeepRunning(*v);
        }
        bool plays = v->started && !v->drained && !v->packets.empty();
        // effects run on without packets
        if (plays || (v->started && v->chain) || sound::HasEffects(v->handle))
            list.push_back({v->handle, v->chain, std::vector<float>(size_t(kFrame) * v->channels, 0.0f)});
        else if (v->started) Settle(*v);
        if (plays) {
            RenderSource(*v, list.back().samples.data());
            v->level.now = v->level.to;
        }
        if (v->started && v->packets.empty() && !v->drained) RunDry(*v);
    }
    return list;
}

void RunEffects(PPCContext& ctx, Rendered& r) {
    sound::LoadEffects(r.handle, r.samples);
    if (!r.chain) return;
    std::lock_guard lock(g_effect_lock);
    RunChain(ctx, *r.chain, r.samples);
    sound::SaveEffects(r.handle, r.samples);
}

// the submixes by stage, the ones of a stage together
std::map<uint32_t, std::vector<uint32_t>> Stages() {
    std::lock_guard lock(g_lock);
    std::map<uint32_t, std::vector<uint32_t>> stages;
    for (Voice* v : g_order)
        if (!v->source) stages[v->stage].push_back(v->handle);
    return stages;
}

// what reached the submixes of a stage since they last ran; what one sends to its own or an earlier stage waits a frame
std::vector<Rendered> TakeStage(const std::vector<uint32_t>& submixes) {
    std::lock_guard lock(g_lock);
    std::vector<Rendered> list;
    for (uint32_t handle : submixes) {
        Voice* v = Find(handle);
        if (!v) continue;
        if (!v->left && !sound::HasEffects(handle)) {
            Settle(*v);
            continue;
        }
        if (v->left) v->left--;
        list.push_back({handle, v->chain, v->mix});
        for (float& x : list.back().samples) x *= v->volume;
        sound::SaveSubmix(handle, v->channels, kRate, list.back().samples);
        std::fill(v->mix.begin(), v->mix.end(), 0.0f);
    }
    return list;
}

// voices.txt

bool Silent(const Voice& v) {
    if (v.level.to == 0) return true;
    for (const Output& o : v.outputs)
        for (const MapEntry& m : o.map)
            if (m.level.to != 0) return false;
    return true;
}

std::string_view StateOf(const Voice& v) {
    if (&v == g_master) return "master";
    if (!v.source) return "submix";
    if (v.pending) return "waits for XAudioStartDeferredVoices";
    if (!v.started) return sound::kStopped;
    if (v.stopping) return "fades out";
    if (v.packets.empty()) return "out of packets";
    return Silent(v) ? "plays, silent" : "plays";
}

const char* TypeName(const Voice& v) {
    if (v.type == kTypeXma) return "xma";
    if (v.type == kTypePcm8) return "8 bit";
    return v.type == kTypeFloat ? "float" : "16 bit";
}

void ListSource(const Voice& v) {
    double heard = double(StepOf(v)) * 0x1p-32 * kRate;
    sound::List(", %s channels %u rate %u pitch %g octaves heard at %.0f Hz", TypeName(v), v.channels, v.rate, v.pitch,
                heard);
    if (v.packets.empty()) return;
    const Packet& p = v.packets.front();
    sound::List("\n     packet %08X bytes %u, 1 of %u, at sample %u", p.buffer, p.bytes, uint32_t(v.packets.size()),
                PacketPosition(v));
    if (p.play_begin || p.play_end) sound::List(" plays %u to %u", p.play_begin, p.play_end);
    if (p.loops) sound::List(" loops %d from %u to %u", int32_t(p.loops), p.loop_start, p.loop_end);
}

// where it goes and how loud
void ListOutputs(const Voice& v) {
    for (const Output& o : v.outputs) {
        if (o.dest) sound::List("\n     to %08X", o.dest->handle);
        else sound::List("\n     to the master");
        for (const MapEntry& m : o.map) sound::List(" %u>%u %.1f", m.in, m.out, sound::Db(m.level.to));
    }
}

void ListVoice(const Voice& v) {
    if (v.source) ListSource(v);
    else if (&v != g_master) sound::List(", stage %u channels %u", v.stage, v.channels);
    sound::List("\n     volume %.1f", sound::Db(v.volume));
    if (v.chain)
        for (const Effect& e : v.chain->effects)
            sound::List(" effect %u %08X%s", e.id, e.object ? kernel::R32(e.object) : 0, e.enabled ? "" : " off");
    ListOutputs(v);
}

void ListVoices() {
    auto list = [](const Voice& v) {
        uint32_t packet = v.packets.empty() ? 0 : v.packets.front().buffer;
        if (sound::HasNews(v.handle, StateOf(v), packet)) ListVoice(v);
    };
    for (const Voice* v : g_order) list(*v);
    if (g_master) list(*g_master);
}

// a frame of the whole graph into the 5.1 master
void MixFrame(PPCContext& ctx, float* out) {
    std::vector<float> master(size_t(kFrame) * kMasterChannels, 0.0f);
    auto finish = [&](std::vector<Rendered> list) {
        for (Rendered& r : list) RunEffects(ctx, r);
        std::lock_guard lock(g_lock);
        for (const Rendered& r : list)
            if (Voice* v = Find(r.handle)) Route(*v, r.samples, master);
    };
    finish(RenderSources());
    for (const auto& [stage, submixes] : Stages()) finish(TakeStage(submixes));
    std::lock_guard lock(g_lock);
    if (g_master)
        for (float& x : master) x *= g_master->volume;
    std::copy(master.begin(), master.end(), out);
    if (sound::AddFrame(out)) ListVoices();
}

void RunDone(PPCContext& ctx, const std::vector<Done>& done) {
    if (done.empty()) return;
    uint32_t info = mem::AllocSystem(kDoneInfoBytes);
    for (const Done& d : done) {
        sound::Told("PacketDone", d.voice, {d.context, d.packet, d.status});
        W32(info, d.context);
        W32(info + 4, d.packet);
        W32(info + 8, d.status);
        CallGuest(ctx, d.fn, {info});
    }
    mem::FreeSystem(info);
}

void RunCallbacks(PPCContext& ctx, bool after) {
    std::vector<Callback> list;
    {
        std::lock_guard lock(g_lock);
        for (auto& [h, c] : g_callbacks)
            if (c.after == after) list.push_back(c);
    }
    for (const Callback& c : list) CallGuest(ctx, c.fn, {c.context});
}

// the host side: a frame at a time into the host's voice, keeping a few frames queued; the clock paces it without
// a device
void StartMixer() {
    StartHostThread("xaudio", [](PPCContext& ctx) {
        SetPriority(*Current(), kEnginePriority);
        bool host = audio::OpenOutput();
        static_assert(kMasterChannels == audio::kChannels);
        std::vector<float> frame(size_t(kFrame) * kMasterChannels);
        auto deadline = std::chrono::steady_clock::now();
        for (;;) {
            if (host) {
                audio::WaitForRoom();
            } else {
                deadline += std::chrono::microseconds(1000000ull * kFrame / kRate);
                std::this_thread::sleep_until(deadline);
            }
            RunCallbacks(ctx, false);
            MixFrame(ctx, frame.data());
            std::vector<Done> done;
            {
                std::lock_guard lock(g_lock);
                done.swap(g_done);
            }
            RunDone(ctx, done);
            RunCallbacks(ctx, true);
            audio::Submit(frame.data(), kFrame);
        }
    });
}

// every stream's channels; libavcodec splits the packets between streams of two channels, an odd one last
uint32_t XmaChannels(uint32_t init) {
    uint32_t streams = R8(init + kXmaStreams);
    uint32_t total = 0;
    for (uint32_t i = 0; i < streams; i++) {
        uint32_t channels = R8(init + kXmaStream + i * kXmaStreamBytes + kXmaStreamChannels);
        if (channels == 1 && i + 1 < streams) LOGR("xaudio: XMA voice with a mono stream before its last one");
        total += channels;
    }
    return total;
}

// a source's format, which its init starts with
uint32_t ReadFormat(Voice& v, uint32_t format) {
    uint8_t type = R8(format + kSourceType);
    bool xma = type == kTypeXma;
    if (!xma && type != kTypePcm && type != kTypePcm8 && type != kTypeFloat) {
        LOGE("xaudio: source voice type %u not understood", type);
        return kInvalidArg;
    }
    uint32_t channels = xma ? XmaChannels(format) : R8(format + kPcmChannels);
    uint32_t rate = R32(format + (xma ? kXmaStream : kPcmRate));
    if (!channels || channels > kMaxChannels || !rate) return kInvalidArg;
    v.type = type;
    v.channels = channels;
    v.rate = rate;
    v.xma = xma ? std::make_unique<audio::XmaDecoder>(rate, channels) : nullptr;
    return kOk;
}

template <typename F>
uint64_t WithVoice(uint32_t handle, F f) {
    std::lock_guard lock(g_lock);
    Voice* v = Find(handle);
    return v ? f(*v) : kInvalidArg;
}

// Engine

// the effects of a table, new ones numbered from 0x80 as the library hands them out
void AddTable(uint32_t table, bool number) {
    uint32_t n = R8(table);
    uint32_t e = R32(table + 4);
    for (uint32_t i = 0; i < n && e; i++, e += kTableEntryBytes) {
        if (number) W8(e, uint8_t(g_next_effect++));
        g_effect_create[number ? kernel::R8(e) : R8(e)] = R32(e + kTableCreate);
    }
}

#if HAS_XAudio_Engine
void EngineRegisterEffects(PPCContext& ctx, uint8_t*);
void EngineOther(PPCContext& ctx, uint8_t*) { ctx.r[3] = kFail; }

// for a title that inlines XAudioRegisterEffects: it calls the library's engine, whose pointer the config names. The
// word at 3C is 8 bytes into the object that registers them
void MakeEngine() {
    constexpr uint32_t kEngineBytes = 0x80;
    constexpr uint32_t kEffectsAt = 0x3C;
    constexpr uint32_t kIntoObject = 8;
    constexpr uint32_t kRegisterSlot = 0x1C;
    uint32_t engine = mem::AllocSystem(kEngineBytes + kIntoObject + kVtableBytes);
    uint32_t effects = engine + kEngineBytes;
    uint32_t vtable = effects + kIntoObject;
    for (uint32_t slot = 0; slot < kVtableBytes; slot += 4)
        W32(vtable + slot, dispatch::HostThunk(slot == kRegisterSlot ? EngineRegisterEffects : EngineOther));
    W32(engine, vtable);
    W32(effects, vtable);
    W32(engine + kEffectsAt, effects + kIntoObject);
    W32(SYM(XAudio_Engine), engine);
}
#endif

// (init, flags): init names the effect table the title links, with the library's own effects
uint64_t Initialize(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    if (!g_engine_refs++ && a[0]) {
        if (uint32_t table = R32(a[0] + kInitTable)) AddTable(table, false);
#if HAS_XAudio_Engine
        if (!sound::g_remixing) MakeEngine();
#endif
    }
    if (!sound::g_remixing) std::call_once(g_started, StartMixer);
    return kOk;
}

uint64_t ShutDown(PPCContext&, const Args&) {
    std::lock_guard lock(g_lock);
    if (g_engine_refs) g_engine_refs--;
    return kOk;
}

uint32_t NewHandle();

// (voice out): a guest object for its methods, what reaches it is the master mix
uint64_t GetMasteringVoice(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    if (!g_engine_refs) return kFail;
    if (!g_master) {
        auto v = std::make_unique<Voice>();
        v->channels = kMasterChannels;
        v->handle = NewHandle();
        if (!v->handle) return kFail;
        g_master = v.get();
        g_voices[v->handle] = std::move(v);
    }
    W32(a[0], g_master->handle);
    return kOk;
}

void Begin(Voice& v) {
    Halt(v);
    uint32_t frame = PacketPosition(v);
    v.played = StreamPosition(v);
    v.frame = frame;
    v.line = {};
    v.started = v.starting = true;
    v.level.to = v.volume;
}

uint64_t StartDeferredVoices(PPCContext&, const Args&) {
    std::lock_guard lock(g_lock);
    for (Voice* v : g_order)
        if (v->pending) Begin(*v);
    return kOk;
}

// (when, fn, context, handle out): fn(context) each frame, before it mixes or after
uint64_t RegisterRenderCallback(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    uint32_t h = g_next_callback++;
    g_callbacks[h] = {a[0] == kCallAfterMix, a[1], a[2]};
    if (a[3]) W32(a[3], h);
    return kOk;
}

uint64_t UnregisterRenderCallback(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    g_callbacks.erase(a[0]);
    return kOk;
}

// (effect table, the ids written to it)
uint64_t RegisterEffects(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    AddTable(a[0], true);
    return kOk;
}

#if HAS_XAudio_Engine
// (object, effect table)
void EngineRegisterEffects(PPCContext& ctx, uint8_t*) {
    std::lock_guard lock(g_lock);
    AddTable(uint32_t(ctx.r[4]), true);
    ctx.r[3] = kOk;
}
#endif

uint64_t UnregisterEffects(PPCContext&, const Args&) { return kOk; }

// Voices

uint32_t CreateSource(PPCContext& ctx, uint32_t init, uint32_t voice_out) {
    auto v = std::make_unique<Voice>();
    v->source = true;
    if (uint32_t hr = ReadFormat(*v, init)) return hr;
    v->chain = MakeChain(ctx, R32(init + kSourceEffects), v->channels, v->channels);
    if (kSourceDoneCallback != xdk::kUnknown && kSourceDoneContext != xdk::kUnknown) {
        v->done_callback = R32(init + kSourceDoneCallback);
        v->done_context = R32(init + kSourceDoneContext);
    }
    std::lock_guard lock(g_lock);
    uint32_t output = R32(init + kSourceOutput);
    v->outputs = output ? ReadOutputs(output) : DefaultOutputs(v->channels);
    uint32_t h = NewHandle();
    if (!h) return kFail;
    v->handle = h;
    g_order.push_back(v.get());
    g_voices[h] = std::move(v);
    W32(voice_out, h);
    return kOk;
}

// (init, voice out)
uint64_t CreateSourceVoice(PPCContext& ctx, const Args& a) { return CreateSource(ctx, a[0], a[1]); }
// (init, 0, voice out): the function CreateSourceVoice wraps in its lock, called by titles that inline the wrapper
uint64_t CreateSourceVoiceInner(PPCContext& ctx, const Args& a) { return CreateSource(ctx, a[0], a[2]); }

uint32_t CreateSubmix(PPCContext& ctx, uint32_t init, uint32_t voice_out) {
    auto v = std::make_unique<Voice>();
    v->channels = std::clamp<uint32_t>(R8(init + kSubmixChannels), 1, kMaxChannels);
    v->stage = R8(init + kSubmixStage);
    v->mix.assign(size_t(kFrame) * v->channels, 0.0f);
    uint32_t out_channels = R8(init + kSubmixEffectChannels);
    v->chain = MakeChain(ctx, R32(init + kSubmixEffects), v->channels, out_channels ? out_channels : kMasterChannels);
    std::lock_guard lock(g_lock);
    uint32_t output = R32(init + kSubmixOutput);
    v->outputs = output ? ReadOutputs(output) : DefaultOutputs(v->channels);
    uint32_t h = NewHandle();
    if (!h) return kFail;
    v->handle = h;
    g_order.push_back(v.get());
    g_voices[h] = std::move(v);
    W32(voice_out, h);
    return kOk;
}

// (init, voice out)
uint64_t CreateSubmixVoice(PPCContext& ctx, const Args& a) { return CreateSubmix(ctx, a[0], a[1]); }
// (init, 0, voice out): the function CreateSubmixVoice wraps in its lock, called by titles that inline the wrapper
uint64_t CreateSubmixVoiceInner(PPCContext& ctx, const Args& a) { return CreateSubmix(ctx, a[0], a[2]); }

uint64_t AddRef(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    Voice* v = Find(a[0]);
    return v ? ++v->refs : 0;
}

void Remove(uint32_t handle) {
    Voice* v = Find(handle);
    if (!v) return;
    if (v == g_master) g_master = nullptr;
    uint32_t h = v->handle;
    for (Voice* o : g_order)
        std::erase_if(o->outputs, [v](const Output& out) { return out.dest == v; });
    g_order.erase(std::remove(g_order.begin(), g_order.end(), v), g_order.end());
    g_voices.erase(h);
    if (!sound::g_remixing) mem::FreeSystem(h);
}

// the count left; the voice goes at 0
uint64_t Release(PPCContext& ctx, const Args& a) {
    std::shared_ptr<Chain> chain;
    {
        std::lock_guard lock(g_lock);
        Voice* v = Find(a[0]);
        if (!v) return 0;
        if (--v->refs) return v->refs;
        chain = v->chain;
        Remove(a[0]);
    }
    if (chain) ReleaseChain(ctx, *chain);
    return 0;
}

// the effects of the voice, null without any or when index is past them
std::shared_ptr<Chain> ChainOf(uint32_t handle, uint32_t index) {
    std::lock_guard lock(g_lock);
    Voice* v = Find(handle);
    return v && v->chain && index < v->chain->effects.size() ? v->chain : nullptr;
}

// (voice, u8 effect, u8 state out)
uint64_t GetEffectState(PPCContext&, const Args& a) {
    uint32_t index = uint8_t(a[1]);
    std::shared_ptr<Chain> chain = ChainOf(a[0], index);
    if (!chain) return kInvalidArg;
    W8(a[2], chain->effects[index].enabled);
    return kOk;
}

// (voice, u8 effect, u8 state): bit 0 clear bypasses it
uint64_t SetEffectState(PPCContext&, const Args& a) {
    uint32_t index = uint8_t(a[1]);
    std::shared_ptr<Chain> chain = ChainOf(a[0], index);
    if (!chain) return kInvalidArg;
    chain->effects[index].enabled = a[2] & 1;
    return kOk;
}

// (voice, u8 effect, param, type, value): the effect's own, forwarded to it
uint64_t EffectParam(PPCContext& ctx, const Args& a, uint32_t slot) {
    uint32_t index = uint8_t(a[1]);
    std::shared_ptr<Chain> chain = ChainOf(a[0], index);
    if (!chain) return kInvalidArg;
    std::lock_guard lock(g_effect_lock);
    Effect& e = chain->effects[index];
    return e.object ? CallEffect(ctx, e.object, slot, {a[2], a[3], a[4]}) : kOk;
}

uint64_t GetEffectParam(PPCContext& ctx, const Args& a) { return EffectParam(ctx, a, kEffectGetParam); }
uint64_t SetEffectParam(PPCContext& ctx, const Args& a) {
    constexpr uint32_t kData = 3;  // a type whose value points at {data, bytes}, the others' at a word
    uint32_t value = a[4];
    sound::ReadWords(value, a[3] == kData ? 8 : 4);
    if (sound::g_on && a[3] == kData) sound::ReadWords(kernel::R32(value), kernel::R32(value + 4));
    return EffectParam(ctx, a, kEffectSetParam);
}

// (voice, output)
uint64_t SetVoiceOutput(PPCContext&, const Args& a) {
    uint32_t output = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        v.outputs = output ? ReadOutputs(output) : DefaultOutputs(v.channels);
        return kOk;
    });
}

// (voice, {u8 count, entries of {u8 output, {u8 count, entries of {u8 map entry, f32 volume}}}})
uint64_t SetVoiceOutputVolume(PPCContext&, const Args& a) {
    uint32_t vol = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        uint32_t n = R8(vol);
        uint32_t e = R32(vol + 4);
        bool glides = v.started || kLevelsGlideIn == 1;
        for (uint32_t i = 0; i < n && e; i++) {
            uint32_t out = R8(e + i * 8);
            uint32_t channels = R32(e + i * 8 + 4);
            if (out >= v.outputs.size() || !channels) continue;
            std::vector<MapEntry>& map = v.outputs[out].map;
            uint32_t m = R8(channels);
            uint32_t ce = R32(channels + 4);
            for (uint32_t k = 0; k < m && ce; k++) {
                uint32_t idx = R8(ce + k * 8);
                if (idx >= map.size()) continue;
                Level& level = map[idx].level;
                level.to = GF(ce + k * 8 + 4);
                if (!glides) level.now = level.to;
            }
        }
        return kOk;
    });
}

// (voice, u8 state out)
uint64_t GetVoiceState(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        uint8_t state = kStateVoice;
        if (v.started) state |= kStatePlaying;
        if (v.starting) state |= kStateStarting;
        if (v.stopping) state |= kStateStopping;
        if (v.ending) state |= kStateLast;
        if (v.dry) state |= kStateDry;
        if (v.pending) state |= kStateDeferred;
        W8(out, state);
        return kOk;
    });
}

// (voice, 8 bytes out): {u8 type, u8 channels, u16 0, u32 rate}
uint64_t GetFormat(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        W8(out, v.type);
        W8(out + 1, uint8_t(v.channels));
        W16(out + 2, 0);
        W32(out + 4, v.rate);
        return kOk;
    });
}

uint64_t GetVolume(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        PF(out, v.volume);
        return kOk;
    });
}

// (voice, f1 volume): linear
uint64_t SetVolume(PPCContext&, const Args& a) {
    float volume = float(a.Float(0));
    return WithVoice(a[0], [&](Voice& v) {
        v.volume = v.level.to = volume;
        return kOk;
    });
}

// (voice, flags): a voice that is heard fades out first; the position stays for a later Start
uint64_t Stop(PPCContext&, const Args& a) {
    uint32_t flags = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        bool heard = v.started && !v.starting && !v.drained && !v.packets.empty();
        if (heard && !(flags & kStopNow)) v.stopping = 1;
        else Halt(v);
        return kOk;
    });
}

// Source voices

// (voice, flags): one already playing stays as it is, one that stops plays on, a last packet stays last; a title
// without the deferred start call starts at once
uint64_t Start(PPCContext&, const Args& a) {
    uint32_t flags = a[1];
#ifndef SUB_XAudioStartDeferredVoices
    flags &= ~kStartDeferred;
#endif
    return WithVoice(a[0], [&](Voice& v) {
        bool deferred = (flags & kStartDeferred) != 0;
        if (v.started && (deferred || !v.stopping)) return kOk;
        if (deferred) v.pending = true;
        else Begin(v);
        return kOk;
    });
}

// no more packets follow: the voice stops when the queued ones are played; an empty queue leaves it as it is
uint64_t Discontinuity(PPCContext&, const Args& a) {
    return WithVoice(a[0], [](Voice& v) {
        if (!v.packets.empty()) v.ending = true;
        return kOk;
    });
}

// the sample a subframe starts at, in the XMA frame at a bit of the packet's buffer
uint32_t XmaSample(const Packet& k, uint32_t bit, uint32_t subframe) {
    sound::Keep(k.buffer, k.bytes);
    uint32_t frame = audio::XmaDecoder::FrameAt(static_cast<const uint8_t*>(HostPtr(k.buffer)), k.bytes, bit);
    return frame * audio::XmaDecoder::kFrameSamples + subframe * audio::XmaDecoder::kSubframeSamples;
}

// the first stream's, as the others loop with it; without an end the whole buffer
void ReadXmaLoop(Packet& k, uint32_t p) {
    uint32_t end = R32(p + kPacketXmaLoopEnd);
    if (!end || !k.buffer) return;
    k.loop_start = XmaSample(k, R32(p + kPacketLoopStart), R8(p + kPacketXmaFirstSubframe));
    k.loop_end = XmaSample(k, end, R8(p + kPacketXmaLastSubframe) + 1);
}

// (voice, packet, flags)
uint64_t SubmitPacket(PPCContext&, const Args& a) {
    uint32_t p = a[1];
    uint32_t flags = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        Packet k;
        k.buffer = R32(p + kPacketBuffer);
        k.bytes = R32(p + kPacketBytes);
        k.loops = R32(p + kPacketLoops);
        if (k.loops > kMaxLoops) k.loops = kLoopForever;
        if (v.type == kTypeXma) {
            if (k.loops) ReadXmaLoop(k, p);
        } else {
            k.loop_start = R32(p + kPacketLoopStart) / BlockAlign(v);
            uint32_t length = R32(p + kPacketLoopLength) / BlockAlign(v);
            k.loop_end = length ? k.loop_start + length : 0;
        }
        if (kPacketContext != xdk::kUnknown) k.context = R32(p + kPacketContext);
        if (!k.buffer || !k.bytes) return kInvalidArg;
        v.dry = false;
        v.packets.push_back(k);
        v.ending = (flags & kSubmitLast) != 0;
        return kOk;
    });
}

// (source part, {buffer, bytes, loops, loop start, loop end, ...}, flags)
uint64_t SubmitBuffer(PPCContext&, const Args& a) {
    uint32_t p = a[1];
    uint32_t flags = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        Packet k;
        k.buffer = R32(p + kPacketBuffer);
        k.bytes = R32(p + kPacketBytes);
        k.loops = R32(p + kPacketLoops);
        if (k.loops > kMaxLoops) k.loops = kLoopForever;
        k.loop_start = R32(p + kPacketLoopStart);
        k.loop_end = R32(p + kBufferLoopEnd);
        k.play_begin = R32(p + kBufferPlayBegin);
        k.play_end = R32(p + kBufferPlayEnd);
        k.context = R32(p + kBufferPacketContext);
        if (!k.buffer || !k.bytes) return kInvalidArg;
        v.dry = false;
        if (v.packets.empty()) v.frame = k.play_begin;
        v.packets.push_back(k);
        v.ending = (flags & kSubmitLast) != 0;
        return kOk;
    });
}

// (voice, format, output, 0): the init's first fields again, for a voice made before its sound was known; its output
// is the default one when null
uint64_t SetFormat(PPCContext&, const Args& a) {
    uint32_t format = a[1];
    uint32_t output = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (uint32_t hr = ReadFormat(v, format)) return hr;
        v.frame = 0;
        v.xma_packet = 0;
        v.pcm.clear();
        v.xma_ready = false;
        v.outputs = output ? ReadOutputs(output) : DefaultOutputs(v.channels);
        return kOk;
    });
}

// it stops the voice, and each packet's callback runs in the caller, as the console's does
uint64_t FlushPackets(PPCContext& ctx, const Args& a) {
    std::vector<Done> done;
    uint64_t hr = WithVoice(a[0], [&](Voice& v) {
        DropPackets(v, kAborted, done);
        Halt(v);
        v.ending = false;
        v.fresh = true;
        v.frame = v.played = 0;
        v.line = {};
        v.xma_packet = 0;
        v.pcm.clear();
        v.xma_ready = false;
        if (v.xma) v.xma->Restart();
        return kOk;
    });
    RunDone(ctx, done);
    return hr;
}

// (voice, bytes out): into the current packet
uint64_t GetPacketPosition(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        W32(out, PacketPosition(v) * BlockAlign(v));
        return kOk;
    });
}

// (voice, place in): into the current packet, in bytes. XMA's is {the bit of a frame, u16 samples into it}
uint64_t SetPacketPosition(PPCContext&, const Args& a) {
    uint32_t place = R32(a[1]);
    return WithVoice(a[0], [&](Voice& v) {
        if (v.type == kTypeXma) {
            uint32_t subframe = R16(a[1] + 4) / audio::XmaDecoder::kSubframeSamples;
            if (place && !v.packets.empty()) v.frame = XmaSample(v.packets.front(), place, subframe);
            return kOk;
        }
        v.played = StreamPosition(v);
        v.frame = place / BlockAlign(v);
        v.line.due = 2;
        return kOk;
    });
}

// (voice, count): the current packet's, but XMA the decoder has begun keeps its own
uint64_t SetPacketLoopCount(PPCContext&, const Args& a) {
    uint32_t count = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        if (!v.packets.empty() && !v.xma_ready) v.packets.front().loops = count > kMaxLoops ? kLoopForever : count;
        return kOk;
    });
}

// (voice, samples out): since the voice was made or flushed
uint64_t GetStreamPosition(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        W32(out, StreamPosition(v));
        return kOk;
    });
}

// (voice, f1 pitch): octaves
uint64_t SetPitch(PPCContext&, const Args& a) {
    float pitch = float(a.Float(0));
    return WithVoice(a[0], [&](Voice& v) {
        v.pitch = pitch;
        return kOk;
    });
}

// Every call by the name a capture has it under
constexpr sound::Call kCalls[] = {
    {"Initialize", Initialize, 1},
    {"ShutDown", ShutDown, 0},
    {"GetMasteringVoice", GetMasteringVoice, 1},
    {"StartDeferredVoices", StartDeferredVoices, 0},
    {"RegisterRenderCallback", RegisterRenderCallback, 4},
    {"UnregisterRenderCallback", UnregisterRenderCallback, 1},
    {"RegisterEffects", RegisterEffects, 1},
    {"UnregisterEffects", UnregisterEffects, 1},
    {"CreateSourceVoice", CreateSourceVoice, 2},
    {"CreateSourceVoiceInner", CreateSourceVoiceInner, 3},
    {"CreateSubmixVoice", CreateSubmixVoice, 2},
    {"CreateSubmixVoiceInner", CreateSubmixVoiceInner, 3},
    {"AddRef", AddRef, 1},
    {"Release", Release, 1},
    {"SetEffectState", SetEffectState, 3},
    {"SetEffectParam", SetEffectParam, 5},
    {"SetVoiceOutput", SetVoiceOutput, 2},
    {"SetVoiceOutputVolume", SetVoiceOutputVolume, 2},
    {"SetVolume", SetVolume, 1, true},
    {"Stop", Stop, 2},
    {"Start", Start, 2},
    {"Discontinuity", Discontinuity, 1},
    {"SubmitPacket", SubmitPacket, 3},
    {"SubmitBuffer", SubmitBuffer, 3},
    {"SetFormat", SetFormat, 3},
    {"FlushPackets", FlushPackets, 1},
    {"SetPacketPosition", SetPacketPosition, 2},
    {"SetPacketLoopCount", SetPacketLoopCount, 2},
    {"SetPitch", SetPitch, 1, true},
    {"GetEffectState", GetEffectState, 3, false, true},
    {"GetEffectParam", GetEffectParam, 5, false, true},
    {"GetVoiceState", GetVoiceState, 2, false, true},
    {"GetFormat", GetFormat, 2, false, true},
    {"GetVolume", GetVolume, 2, false, true},
    {"GetPacketPosition", GetPacketPosition, 2, false, true},
    {"GetStreamPosition", GetStreamPosition, 2, false, true},
};

// a call of the title's, by its wrapper or through a voice's vtable
template <sound::Method F>
uint64_t Run(PPCContext& ctx) {
    static const auto call =
        std::find_if(std::begin(kCalls), std::end(kCalls), [](const sound::Call& c) { return c.run == F; });
    return call != std::end(kCalls) ? sound::Run(*call, ctx) : F(ctx, Args{ctx});
}

template <sound::Method F>
uint32_t Method() {
    return dispatch::HostThunk([](PPCContext& ctx, uint8_t*) { ctx.r[3] = Run<F>(ctx); });
}

// Voices are guest objects shaped like the library's: titles that inline a wrapper call the voice's methods through
// its vtables

struct Slot {
    uint32_t offset;  // past the vtable in a build that does not name it
    uint32_t fn;
};

uint32_t MakeVtable(std::initializer_list<Slot> slots) {
    uint32_t vt = mem::AllocSystem(kVtableBytes);
    std::memset(HostPtr(vt), 0, kVtableBytes);
    for (const Slot& s : slots)
        if (s.offset < kVtableBytes) W32(vt + s.offset, s.fn);
    return vt;
}

// the same in every build seen
constexpr uint32_t kGetEffectStateSlot = 0x14;
constexpr uint32_t kSetEffectStateSlot = 0x18;
constexpr uint32_t kGetEffectParamSlot = 0x1C;

uint32_t VoiceVtable() {
    return MakeVtable({
        {XDK_XAudioVoiceSlot_AddRef, Method<AddRef>()},
        {XDK_XAudioVoiceSlot_Release, Method<Release>()},
        {kGetEffectStateSlot, Method<GetEffectState>()},
        {kSetEffectStateSlot, Method<SetEffectState>()},
        {kGetEffectParamSlot, Method<GetEffectParam>()},
        {XDK_XAudioVoiceSlot_SetEffectParam, Method<SetEffectParam>()},
        {XDK_XAudioVoiceSlot_SetVoiceOutput, Method<SetVoiceOutput>()},
        {XDK_XAudioVoiceSlot_SetVoiceOutputVolume, Method<SetVoiceOutputVolume>()},
        {XDK_XAudioVoiceSlot_GetVoiceState, Method<GetVoiceState>()},
        {XDK_XAudioVoiceSlot_Stop, Method<Stop>()},
        {XDK_XAudioVoiceSlot_GetFormat, Method<GetFormat>()},
        {XDK_XAudioVoiceSlot_SetVolume, Method<SetVolume>()},
    });
}

uint32_t SourceVtable() {
    return MakeVtable({
        {XDK_XAudioSourceSlot_SubmitPacket, Method<SubmitPacket>()},
        {XDK_XAudioSourceSlot_SubmitBuffer, Method<SubmitBuffer>()},
        {XDK_XAudioSourceSlot_Discontinuity, Method<Discontinuity>()},
        {XDK_XAudioSourceSlot_GetPacketPosition, Method<GetPacketPosition>()},
        {XDK_XAudioSourceSlot_SetPacketPosition, Method<SetPacketPosition>()},
        {XDK_XAudioSourceSlot_SetPacketLoopCount, Method<SetPacketLoopCount>()},
        {XDK_XAudioSourceSlot_GetStreamPosition, Method<GetStreamPosition>()},
        {XDK_XAudioSourceSlot_SetPitch, Method<SetPitch>()},
    });
}

// a build without the source part's place keeps plain handles
void ShapeVoice(uint32_t h) {
    XDK_VALUE kSourcePart = XDK_XAudio_VoiceSourcePart;
    if (kSourcePart == xdk::kUnknown) return;
    static const uint32_t voice_vtable = VoiceVtable();
    static const uint32_t source_vtable = SourceVtable();
    W32(h, voice_vtable);
    W32(h + kSourcePart, h + kSourcePartAt);
    W32(h + kSourcePartAt, source_vtable);
}

uint32_t NewHandle() {
    if (sound::g_remixing) return sound::Made(0);
    uint32_t h = mem::AllocSystem(kHandleBytes);
    if (!h) return 0;
    std::memset(HostPtr(h), 0, kHandleBytes);
    ShapeVoice(h);
    return sound::Made(h);
}

// Capture

// the voice of a handle in a mix again, empty until the capture's own comes
Voice& Place(uint32_t handle) {
    std::unique_ptr<Voice>& v = g_voices[handle];
    if (!v) v = std::make_unique<Voice>();
    v->handle = handle;
    return *v;
}

void Fields(sound::State& s, Output& o) {
    uint32_t dest = o.dest ? o.dest->handle : 0;
    s(dest, o.map);
    if (s.Reading()) o.dest = dest ? &Place(dest) : nullptr;
}

void Fields(sound::State& s, Line& l) { s(l.from, l.to, l.place, l.due); }

void Fields(sound::State& s, Voice& v) {
    s(v.source, v.type, v.channels, v.rate, v.volume, v.level, v.pitch, v.outputs, v.stage, v.mix, v.packets,
      v.frame, v.played, v.line, v.started, v.starting, v.pending, v.ending, v.dry, v.drained, v.stopping,
      v.xma_ready);
}

// what every voice is set to and plays as a capture starts
void StartCapture() {
    std::lock_guard lock(g_lock);
    if (!sound::Start()) return;
    std::vector<Voice*> voices = g_order;
    if (g_master) voices.push_back(g_master);
    for (Voice* v : voices) {
        for (const Packet& p : v->packets) sound::Keep(p.buffer, p.bytes);
        bool master = v == g_master;
        sound::State state;
        state(master);
        Fields(state, *v);
        sound::SaveVoice(v->handle, state);
        if (!v->packets.empty() && v->packets.front().begun) Save(*v);
    }
}

void LoadVoice(uint32_t handle, sound::State& state) {
    Voice& v = Place(handle);
    bool master = false;
    state(master);
    Fields(state, v);
    g_engine_refs = 1;
    if (master) g_master = &v;
    else g_order.push_back(&v);
    if (!v.packets.empty() && v.packets.front().begun) Save(v);
    if (!v.source || v.type != kTypeXma) return;
    v.xma = std::make_unique<audio::XmaDecoder>(v.rate, v.channels);
    v.xma_budget = ~0u;
    if (!v.packets.empty()) XmaReady(v, v.frame);
}

constexpr sound::Engine kCapture = {kCalls, StartCapture, LoadVoice, MixFrame};
[[maybe_unused]] const bool g_captured = [] {
    sound::g_engine = &kCapture;
    return true;
}();

}  // namespace

// The title's wrappers

HLE_FUNC(XAudioInitialize) { return Run<Initialize>(ctx); }
#ifdef SUB_XAudioShutDown
HLE_FUNC(XAudioShutDown) { return Run<ShutDown>(ctx); }
#endif
#ifdef SUB_XAudioGetMasteringVoice
HLE_FUNC(XAudioGetMasteringVoice) { return Run<GetMasteringVoice>(ctx); }
#endif
#ifdef SUB_XAudioStartDeferredVoices
HLE_FUNC(XAudioStartDeferredVoices) { return Run<StartDeferredVoices>(ctx); }
#endif
#ifdef SUB_XAudioRegisterRenderCallback
HLE_FUNC(XAudioRegisterRenderCallback) { return Run<RegisterRenderCallback>(ctx); }
#endif
#ifdef SUB_XAudioUnregisterRenderCallback
HLE_FUNC(XAudioUnregisterRenderCallback) { return Run<UnregisterRenderCallback>(ctx); }
#endif
#ifdef SUB_XAudioRegisterEffects
HLE_FUNC(XAudioRegisterEffects) { return Run<RegisterEffects>(ctx); }
#endif
#ifdef SUB_XAudioUnregisterEffects
HLE_FUNC(XAudioUnregisterEffects) { return Run<UnregisterEffects>(ctx); }
#endif
#ifdef SUB_XAudioCreateSourceVoice
HLE_FUNC(XAudioCreateSourceVoice) { return Run<CreateSourceVoice>(ctx); }
#endif
#ifdef SUB_XAudioCreateSourceVoiceInner
HLE_FUNC(XAudioCreateSourceVoiceInner) { return Run<CreateSourceVoiceInner>(ctx); }
#endif
#ifdef SUB_XAudioCreateSubmixVoice
HLE_FUNC(XAudioCreateSubmixVoice) { return Run<CreateSubmixVoice>(ctx); }
#endif
#ifdef SUB_XAudioCreateSubmixVoiceInner
HLE_FUNC(XAudioCreateSubmixVoiceInner) { return Run<CreateSubmixVoiceInner>(ctx); }
#endif
#ifdef SUB_XAudioVoice_AddRef
HLE_FUNC(XAudioVoice_AddRef) { return Run<AddRef>(ctx); }
#endif
#ifdef SUB_XAudioVoice_Release
HLE_FUNC(XAudioVoice_Release) { return Run<Release>(ctx); }
#endif
#ifdef SUB_XAudioVoice_SetEffectState
HLE_FUNC(XAudioVoice_SetEffectState) { return Run<SetEffectState>(ctx); }
#endif
#ifdef SUB_XAudioVoice_SetEffectParam
HLE_FUNC(XAudioVoice_SetEffectParam) { return Run<SetEffectParam>(ctx); }
#endif
#ifdef SUB_XAudioVoice_SetVoiceOutput
HLE_FUNC(XAudioVoice_SetVoiceOutput) { return Run<SetVoiceOutput>(ctx); }
#endif
#ifdef SUB_XAudioVoice_SetVoiceOutputVolume
HLE_FUNC(XAudioVoice_SetVoiceOutputVolume) { return Run<SetVoiceOutputVolume>(ctx); }
#endif
#ifdef SUB_XAudioVoice_GetVoiceState
HLE_FUNC(XAudioVoice_GetVoiceState) { return Run<GetVoiceState>(ctx); }
#endif
#ifdef SUB_XAudioVoice_GetVolume
HLE_FUNC(XAudioVoice_GetVolume) { return Run<GetVolume>(ctx); }
#endif
#ifdef SUB_XAudioVoice_SetVolume
HLE_FUNC(XAudioVoice_SetVolume) { return Run<SetVolume>(ctx); }
#endif
#ifdef SUB_XAudioVoice_Stop
HLE_FUNC(XAudioVoice_Stop) { return Run<Stop>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_Start
HLE_FUNC(XAudioSourceVoice_Start) { return Run<Start>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_StartInner
HLE_FUNC(XAudioSourceVoice_StartInner) { return Run<Start>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_Discontinuity
HLE_FUNC(XAudioSourceVoice_Discontinuity) { return Run<Discontinuity>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_SubmitPacket
HLE_FUNC(XAudioSourceVoice_SubmitPacket) { return Run<SubmitPacket>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_SetFormat
HLE_FUNC(XAudioSourceVoice_SetFormat) { return Run<SetFormat>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_FlushPackets
HLE_FUNC(XAudioSourceVoice_FlushPackets) { return Run<FlushPackets>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_GetPacketPosition
HLE_FUNC(XAudioSourceVoice_GetPacketPosition) { return Run<GetPacketPosition>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_SetPacketPosition
HLE_FUNC(XAudioSourceVoice_SetPacketPosition) { return Run<SetPacketPosition>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_SetPacketLoopCount
HLE_FUNC(XAudioSourceVoice_SetPacketLoopCount) { return Run<SetPacketLoopCount>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_GetStreamPosition
HLE_FUNC(XAudioSourceVoice_GetStreamPosition) { return Run<GetStreamPosition>(ctx); }
#endif
#ifdef SUB_XAudioSourceVoice_SetPitch
HLE_FUNC(XAudioSourceVoice_SetPitch) { return Run<SetPitch>(ctx); }
#endif

}  // namespace xaudio

#endif
