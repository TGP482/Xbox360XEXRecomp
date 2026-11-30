// XAudio2 (the XDK's second audio engine) for titles that link it, at the API level on a host mixer that plays
// through the host's XAudio2. IXAudio2 and its voices are guest objects whose vtables hold host functions, so the
// library's engine and its render driver never run. A pass mixes 256 frames at 48 kHz, as the console's does.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "audio/xaudio2.h"
#include "audio/wma_decoder.h"
#include "audio/xma_decoder.h"
#include "core/log.h"
#include "cpu/dispatch.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

// a title with no XAudio2 named leaves the engine out
#ifdef SUB_XAudio2Create

using namespace kernel;

namespace xaudio2 {

namespace {

constexpr uint32_t kRate = audio::kOutputRate;
constexpr uint32_t kPassFrames = 256;
constexpr uint32_t kMasterChannels = audio::kChannels;  // front left, front right, centre, LFE, back left, back right
constexpr uint32_t kMasterChannelMask = 0x3F;
constexpr uint32_t kMaxChannels = 64;  // XAUDIO2_MAX_AUDIO_CHANNELS
constexpr uint32_t kQueueMin = 3;      // host buffers of a pass kept queued, grown on a starve
constexpr uint32_t kQueueMax = 10;
constexpr uint32_t kObjectBytes = 0x40;

constexpr uint32_t kOk = 0;
constexpr uint32_t kNoInterface = 0x80004002;  // E_NOINTERFACE
constexpr uint32_t kOutOfMemory = 0x8007000E;  // E_OUTOFMEMORY
constexpr uint32_t kInvalidCall = 0x88960001;  // XAUDIO2_E_INVALID_CALL

constexpr uint32_t kCommitNow = 0;
constexpr uint32_t kCommitAll = 0xFFFFFFFF;
constexpr uint32_t kDebugEngine = 0x1;  // XAudio2Create's only flag

// voice creation flags
constexpr uint32_t kNoPitch = 0x2;
constexpr uint32_t kUseFilter = 0x8;
constexpr uint32_t kMusic = 0x10;  // the voice the library registers as the title's music

constexpr uint8_t kIidXAudio2[16] = {0x8B, 0xCF, 0x1F, 0x58, 0x9F, 0xE7, 0x45, 0x83,
                                     0x8A, 0xC6, 0xE2, 0xAD, 0xC4, 0x65, 0xC8, 0xBB};
constexpr uint8_t kIidUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};

// IXAudio2EngineCallback
constexpr uint32_t kOnPassStart = 0x00;
constexpr uint32_t kOnPassEnd = 0x04;

// IXAudio2VoiceCallback, the order the library's forwarders 827562A0..82756AB8 call
constexpr uint32_t kOnVoicePassStart = 0x00;  // (bytes required)
constexpr uint32_t kOnVoicePassEnd = 0x04;
constexpr uint32_t kOnStreamEnd = 0x08;
constexpr uint32_t kOnBufferStart = 0x0C;  // (buffer context)
constexpr uint32_t kOnBufferEnd = 0x10;
constexpr uint32_t kOnLoopEnd = 0x14;

// XAUDIO2_DEVICE_DETAILS: id and display name of 256 wide characters, role, then the output format
constexpr uint32_t kDetailsBytes = 0x42C;
constexpr uint32_t kDetailsRole = 0x400;
constexpr uint32_t kDetailsFormat = 0x404;
constexpr uint32_t kGlobalDefaultDevice = 0xF;

// WAVEFORMATEXTENSIBLE
constexpr uint32_t kFormatTag = 0x00;
constexpr uint32_t kFormatChannels = 0x02;
constexpr uint32_t kFormatRate = 0x04;
constexpr uint32_t kFormatBytesPerSecond = 0x08;
constexpr uint32_t kFormatBlockAlign = 0x0C;
constexpr uint32_t kFormatBits = 0x0E;
constexpr uint32_t kFormatExtraBytes = 0x10;
constexpr uint32_t kFormatValidBits = 0x12;
constexpr uint32_t kFormatChannelMask = 0x14;
constexpr uint32_t kFormatSubFormat = 0x18;  // a GUID whose first word is the format tag it extends
constexpr uint16_t kTagPcm = 0x0001;
constexpr uint16_t kTagFloat = 0x0003;
constexpr uint16_t kTagXma2 = 0x0166;
constexpr uint16_t kTagWma = 0x0161;
constexpr uint16_t kTagWmaPro = 0x0162;
constexpr uint16_t kTagExtensible = 0xFFFE;
constexpr uint16_t kExtensibleBytes = 22;
constexpr uint8_t kSubFormatFloat[16] = {0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x10,
                                         0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

// XAUDIO2_VOICE_DETAILS: creation flags, active flags, channels, rate
constexpr uint32_t kDetailsFlags = 0x0;
constexpr uint32_t kDetailsActiveFlags = 0x4;
constexpr uint32_t kDetailsChannels = 0x8;
constexpr uint32_t kDetailsRate = 0xC;

// XAUDIO2_EFFECT_CHAIN {count, descriptors}, a descriptor {effect, initial state, output channels}
constexpr uint32_t kChainCount = 0x0;
constexpr uint32_t kChainDescriptors = 0x4;
constexpr uint32_t kDescriptorBytes = 12;
constexpr uint32_t kDescriptorInitialState = 0x4;

// XAUDIO2_VOICE_SENDS {count, descriptors}, a descriptor {flags, voice}
constexpr uint32_t kSendsCount = 0x0;
constexpr uint32_t kSendsList = 0x4;
constexpr uint32_t kSendBytes = 8;
constexpr uint32_t kSendFlags = 0x0;
constexpr uint32_t kSendVoice = 0x4;
constexpr uint32_t kSendUseFilter = 0x80;

// XAUDIO2_FILTER_PARAMETERS
constexpr uint32_t kFilterType = 0x0;
constexpr uint32_t kFilterFrequency = 0x4;
constexpr uint32_t kFilterOneOverQ = 0x8;
constexpr uint32_t kLowPass = 0;
constexpr uint32_t kBandPass = 1;
constexpr uint32_t kHighPass = 2;

// XAUDIO2_BUFFER, positions and lengths in samples, 0 lengths to the end
constexpr uint32_t kBufferFlags = 0x00;
constexpr uint32_t kBufferBytes = 0x04;
constexpr uint32_t kBufferAudio = 0x08;
constexpr uint32_t kBufferPlayBegin = 0x0C;
constexpr uint32_t kBufferPlayLength = 0x10;
constexpr uint32_t kBufferLoopBegin = 0x14;
constexpr uint32_t kBufferLoopLength = 0x18;
constexpr uint32_t kBufferLoopCount = 0x1C;
constexpr uint32_t kBufferContext = 0x20;
constexpr uint32_t kEndOfStream = 0x40;
constexpr uint32_t kLoopInfinite = 255;
constexpr uint32_t kMaxQueued = 64;  // XAUDIO2_MAX_QUEUED_BUFFERS
constexpr uint32_t kToTheEnd = 0xFFFFFFFF;  // an XMA buffer's play region with no length, until its packets run out

// XMA2: whole packets, decoded to 16 bit; the library refuses a rate times maximum ratio past these
constexpr uint32_t kXmaPacketBytes = audio::XmaDecoder::kPacketBytes;
constexpr float kXmaMonoRateLimit = 600000.0f;
constexpr float kXmaRateLimit = 300000.0f;

// XAUDIO2_BUFFER_WMA: the bytes decoded through each packet, and the packet count
constexpr uint32_t kWmaDecodedBytes = 0x0;
constexpr uint32_t kWmaPackets = 0x4;

// XAUDIO2_VOICE_STATE: current buffer's context, buffers queued, u64 samples played
constexpr uint32_t kStateContext = 0x0;
constexpr uint32_t kStateQueued = 0x4;
constexpr uint32_t kStateSamples = 0x8;
constexpr uint32_t kNoSamplesPlayed = 0x100;

constexpr float kMinFrequencyRatio = 1.0f / 1024.0f;
// the library keeps a mastering or submix rate on 375 Hz steps, rounding down, or up when that falls under 32 kHz
constexpr uint32_t kRateStep = 375;
constexpr uint32_t kRateFloor = 32000;
constexpr uint32_t kPerformanceBytes = 0x40;  // XAUDIO2_PERFORMANCE_DATA as the library fills it

struct Engine;

enum class Kind { Source, Submix, Master };

// how a PCM source's samples are stored, big endian
enum class Sample { Unsigned8, Signed16, Signed24, Signed32, Float32 };

// a low pass at the top frequency passes everything, XAudio2's default
struct Filter {
    uint32_t type = kLowPass;
    float frequency = 1.0f;
    float one_over_q = 1.0f;
};

// a state variable filter's memory, a low and a band value per channel
struct FilterState {
    std::vector<float> low;
    std::vector<float> band;
};

// a voice's output to another; voice 0 is its engine's mastering voice, an empty matrix the default one
struct Send {
    uint32_t voice = 0;
    bool use_filter = false;
    Filter filter;
    FilterState state;
    std::vector<float> matrix;  // destination channel major: matrix[dst * source channels + src]
};

// a submitted XAUDIO2_BUFFER, in frames from the start of its audio
struct Buffer {
    uint32_t flags = 0;
    uint32_t audio = 0;
    uint32_t play_begin = 0;
    uint32_t play_end = 0;
    uint32_t loop_begin = 0;
    uint32_t loop_end = 0;
    uint32_t loops = 0;
    uint32_t context = 0;
    uint32_t packets = 0;        // XMA and WMA
    uint32_t decoded_bytes = 0;  // WMA: the guest table of bytes decoded through each packet
    bool started = false;
};

// a voice callback to run once the pass is mixed
struct Event {
    uint32_t callback;
    uint32_t slot;
    uint32_t arg;
};

struct Voice {
    uint32_t object = 0;
    Engine* engine = nullptr;
    Kind kind = Kind::Master;
    uint32_t flags = 0;
    uint32_t channels = 0;
    uint32_t rate = kRate;
    uint32_t stage = 0;  // submixes mix in stage order
    float volume = 1.0f;
    std::vector<float> channel_volumes;
    std::vector<bool> effects;  // enabled, one per effect in its chain
    Filter filter;
    FilterState filter_state;
    std::vector<Send> sends;
    std::vector<float> mix;  // what reached its input this pass
    // source
    Sample sample = Sample::Signed16;
    uint32_t sample_bytes = 2;
    uint32_t block_align = 2;
    uint32_t callback = 0;
    float ratio = 1.0f;
    float max_ratio = 1.0f;
    bool started = false;
    std::deque<Buffer> buffers;
    double position = 0;  // in the current buffer, frames
    double played = 0;    // since the last end of stream
    // XMA and WMA: the current buffer decoded from its start, kept for its loops
    std::unique_ptr<audio::XmaDecoder> xma;
    std::unique_ptr<audio::WmaDecoder> wma;
    audio::WmaDecoder::Format wma_format{};
    uint32_t packet_bytes = 0;
    std::vector<int16_t> pcm;
    uint32_t packet = 0;  // the next to decode
};

// a change made with an operation set other than 0, waiting for CommitChanges
struct Deferred {
    uint32_t opset;
    uint32_t voice;
    std::function<void(Voice&)> apply;
};

struct Engine {
    uint32_t object = 0;
    uint32_t refs = 1;
    bool started = true;  // the library's Initialize starts it
    Voice* master = nullptr;
    std::vector<Voice*> order;  // creation order
    std::vector<uint32_t> callbacks;
    std::vector<Deferred> deferred;
};

std::mutex g_lock;
std::unordered_map<uint32_t, std::unique_ptr<Engine>> g_engines;  // by the guest object
std::unordered_map<uint32_t, std::unique_ptr<Voice>> g_voices;
std::vector<Event> g_flushed;  // buffer ends of flushed buffers, run at the next pass
std::once_flag g_started;

Engine* FindEngine(uint32_t object) {
    auto it = g_engines.find(object);
    return it != g_engines.end() ? it->second.get() : nullptr;
}

Voice* FindVoice(uint32_t object) {
    auto it = g_voices.find(object);
    return it != g_voices.end() ? it->second.get() : nullptr;
}

template <typename F>
uint64_t WithEngine(uint32_t object, F f) {
    std::lock_guard lock(g_lock);
    Engine* e = FindEngine(object);
    return e ? f(*e) : kInvalidCall;
}

template <typename F>
uint64_t WithVoice(uint32_t object, F f) {
    std::lock_guard lock(g_lock);
    Voice* v = FindVoice(object);
    return v ? f(*v) : kInvalidCall;
}

// a source voice's method; any other voice is an invalid call
template <typename F>
uint64_t WithSource(uint32_t object, F f) {
    return WithVoice(object, [&](Voice& v) { return v.kind == Kind::Source ? f(v) : kInvalidCall; });
}

void PF(uint32_t va, float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    W32(va, bits);
}

bool Coded(const Voice& v) { return v.xma || v.wma; }

bool IsIid(uint32_t va, const uint8_t (&iid)[16]) { return va && std::memcmp(HostPtr(va), iid, sizeof iid) == 0; }

// Guest objects

using Method = uint64_t (*)(PPCContext& ctx, const Args& a);

// a vtable slot: the method's result to r3
template <Method F>
void Slot(PPCContext& ctx, uint8_t*) {
    ctx.r[3] = F(ctx, Args{ctx});
}

template <size_t N>
uint32_t MakeVtable(PPCFunc* const (&slots)[N]) {
    uint32_t vt = mem::AllocSystem(N * 4);
    for (size_t i = 0; i < N; i++) W32(vt + uint32_t(i) * 4, dispatch::HostThunk(slots[i]));
    return vt;
}

uint32_t NewObject(uint32_t vtable) {
    uint32_t o = mem::AllocSystem(kObjectBytes);
    if (!o) return 0;
    std::memset(HostPtr(o), 0, kObjectBytes);
    W32(o, vtable);
    return o;
}

// an operation set other than 0 waits for CommitChanges with its number or kCommitAll
void Apply(Voice& v, uint32_t opset, std::function<void(Voice&)> f) {
    if (opset == kCommitNow) f(v);
    else v.engine->deferred.push_back({opset, v.object, std::move(f)});
}

// {count, descriptors}: the chain's effects are not run yet, their states are kept for the title
void ReadEffectChain(Voice& v, uint32_t chain) {
    v.effects.clear();
    if (!chain) return;
    uint32_t n = R32(chain + kChainCount);
    uint32_t d = R32(chain + kChainDescriptors);
    for (uint32_t i = 0; i < n && d; i++) v.effects.push_back(R32(d + i * kDescriptorBytes + kDescriptorInitialState));
    if (n) LOGR("xaudio2: a voice with %u effects plays dry", n);
}

void WriteDeviceFormat(uint32_t f) {
    constexpr uint32_t kBits = 32;
    constexpr uint32_t kBlockAlign = kMasterChannels * kBits / 8;
    W16(f + kFormatTag, kTagExtensible);
    W16(f + kFormatChannels, kMasterChannels);
    W32(f + kFormatRate, kRate);
    W32(f + kFormatBytesPerSecond, kRate * kBlockAlign);
    W16(f + kFormatBlockAlign, kBlockAlign);
    W16(f + kFormatBits, kBits);
    W16(f + kFormatExtraBytes, kExtensibleBytes);
    W16(f + kFormatValidBits, kBits);
    W32(f + kFormatChannelMask, kMasterChannelMask);
    std::memcpy(HostPtr(f + kFormatSubFormat), kSubFormatFloat, sizeof kSubFormatFloat);
}

uint32_t SnapRate(uint32_t rate) {
    if (!rate) return kRate;
    uint32_t snapped = rate - rate % kRateStep;
    if (snapped != rate && snapped < kRateFloor) snapped += kRateStep;
    return snapped;
}

void FreeVoice(Voice& v) {
    Engine& e = *v.engine;
    std::erase_if(e.deferred, [&](const Deferred& d) { return d.voice == v.object; });
    std::erase(e.order, &v);
    for (Voice* o : e.order) std::erase_if(o->sends, [&](const Send& s) { return s.voice == v.object; });
    if (e.master == &v) e.master = nullptr;
    uint32_t object = v.object;
    g_voices.erase(object);
    mem::FreeSystem(object);
}

// the engine's voices go with it
void FreeEngine(Engine& e) {
    while (!e.order.empty()) FreeVoice(*e.order.back());
    uint32_t object = e.object;
    g_engines.erase(object);
    mem::FreeSystem(object);
}

// Sends

Voice* Destination(const Voice& v, const Send& s) { return s.voice ? FindVoice(s.voice) : v.engine->master; }

// {count, descriptors}, null for the mastering voice alone; false when a destination is not a voice that takes input
bool ReadSends(Voice& v, uint32_t sends, std::vector<Send>& out) {
    out.clear();
    if (!sends) {
        out.push_back({});
        return true;
    }
    uint32_t n = R32(sends + kSendsCount);
    uint32_t list = R32(sends + kSendsList);
    for (uint32_t i = 0; i < n && list; i++) {
        uint32_t d = list + i * kSendBytes;
        Voice* to = FindVoice(R32(d + kSendVoice));
        if (!to || to == &v || to->kind == Kind::Source || to->engine != v.engine) return false;
        Send s;
        s.voice = to == v.engine->master ? 0 : to->object;
        s.use_filter = (R32(d + kSendFlags) & kSendUseFilter) != 0;
        out.push_back(std::move(s));
    }
    return true;
}

// a null destination names the voice's only send
Send* FindSend(Voice& v, uint32_t dest) {
    if (!dest) return v.sends.size() == 1 ? &v.sends[0] : nullptr;
    for (Send& s : v.sends) {
        Voice* to = Destination(v, s);
        if (to && to->object == dest) return &s;
    }
    return nullptr;
}

// channel to channel, a mono source to both front speakers; the library holds no other default levels
std::vector<float> DefaultMatrix(uint32_t src, uint32_t dst) {
    std::vector<float> m(size_t(src) * dst, 0.0f);
    for (uint32_t c = 0; c < src && c < dst; c++) m[c * src + c] = 1.0f;
    if (src == 1 && dst > 1) m[1] = 1.0f;
    return m;
}

// Voices (IXAudio2Voice, the slots every voice has)

uint64_t GetVoiceDetails(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        W32(out + kDetailsFlags, v.flags);
        W32(out + kDetailsActiveFlags, 0);
        W32(out + kDetailsChannels, v.channels);
        W32(out + kDetailsRate, v.rate);
        return kOk;
    });
}

// (voice, sends): a mastering voice sends nowhere
uint64_t SetOutputVoices(PPCContext&, const Args& a) {
    uint32_t sends = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        std::vector<Send> list;
        if (v.kind == Kind::Master || !ReadSends(v, sends, list)) return kInvalidCall;
        v.sends = std::move(list);
        return kOk;
    });
}

uint64_t SetEffectChain(PPCContext&, const Args& a) {
    uint32_t chain = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        ReadEffectChain(v, chain);
        return kOk;
    });
}

uint64_t SetEffectEnabled(const Args& a, bool enabled) {
    uint32_t index = a[1];
    uint32_t opset = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (index >= v.effects.size()) return kInvalidCall;
        Apply(v, opset, [=](Voice& w) {
            if (index < w.effects.size()) w.effects[index] = enabled;
        });
        return kOk;
    });
}

uint64_t EnableEffect(PPCContext&, const Args& a) { return SetEffectEnabled(a, true); }
uint64_t DisableEffect(PPCContext&, const Args& a) { return SetEffectEnabled(a, false); }

// (voice, index, BOOL out)
uint64_t GetEffectState(PPCContext&, const Args& a) {
    uint32_t index = a[1];
    uint32_t out = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (index < v.effects.size()) W32(out, v.effects[index]);
        return kOk;
    });
}

// (voice, index, parameters, bytes, opset)
uint64_t SetEffectParameters(PPCContext&, const Args& a) {
    uint32_t index = a[1];
    return WithVoice(a[0], [&](Voice& v) { return index < v.effects.size() ? kOk : kInvalidCall; });
}

// (voice, index, parameters out, bytes)
uint64_t GetEffectParameters(PPCContext&, const Args& a) {
    uint32_t index = a[1];
    return WithVoice(a[0], [&](Voice& v) { return index < v.effects.size() ? kOk : kInvalidCall; });
}

Filter ReadFilter(uint32_t p) { return {R32(p + kFilterType), GF(p + kFilterFrequency), GF(p + kFilterOneOverQ)}; }

void WriteFilter(uint32_t out, const Filter& f) {
    W32(out + kFilterType, f.type);
    PF(out + kFilterFrequency, f.frequency);
    PF(out + kFilterOneOverQ, f.one_over_q);
}

// (voice, parameters, opset): only voices made with XAUDIO2_VOICE_USEFILTER have one
uint64_t SetFilterParameters(PPCContext&, const Args& a) {
    uint32_t p = a[1];
    uint32_t opset = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (v.kind == Kind::Master || !(v.flags & kUseFilter) || !p) return kInvalidCall;
        Filter f = ReadFilter(p);
        Apply(v, opset, [=](Voice& w) { w.filter = f; });
        return kOk;
    });
}

uint64_t GetFilterParameters(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        WriteFilter(out, v.filter);
        return kOk;
    });
}

// (voice, destination, parameters, opset): only sends made with XAUDIO2_SEND_USEFILTER have one
uint64_t SetOutputFilterParameters(PPCContext&, const Args& a) {
    uint32_t dest = a[1];
    uint32_t p = a[2];
    uint32_t opset = a[3];
    return WithVoice(a[0], [&](Voice& v) {
        Send* s = FindSend(v, dest);
        if (!s || !s->use_filter || !p) return kInvalidCall;
        Filter f = ReadFilter(p);
        Apply(v, opset, [=](Voice& w) {
            if (Send* t = FindSend(w, dest)) t->filter = f;
        });
        return kOk;
    });
}

uint64_t GetOutputFilterParameters(PPCContext&, const Args& a) {
    uint32_t dest = a[1];
    uint32_t out = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (Send* s = FindSend(v, dest)) WriteFilter(out, s->filter);
        return kOk;
    });
}

// (voice, f1 volume, opset)
uint64_t SetVolume(PPCContext&, const Args& a) {
    float volume = float(a.Float(0));
    uint32_t opset = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        Apply(v, opset, [=](Voice& w) { w.volume = volume; });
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

// (voice, channels, volumes, opset)
uint64_t SetChannelVolumes(PPCContext&, const Args& a) {
    uint32_t channels = a[1];
    uint32_t volumes = a[2];
    uint32_t opset = a[3];
    return WithVoice(a[0], [&](Voice& v) {
        if (channels != v.channels || !volumes) return kInvalidCall;
        std::vector<float> list(channels);
        for (uint32_t c = 0; c < channels; c++) list[c] = GF(volumes + c * 4);
        Apply(v, opset, [list = std::move(list)](Voice& w) { w.channel_volumes = list; });
        return kOk;
    });
}

uint64_t GetChannelVolumes(PPCContext&, const Args& a) {
    uint32_t channels = a[1];
    uint32_t out = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        for (uint32_t c = 0; c < channels && c < v.channels; c++) PF(out + c * 4, v.channel_volumes[c]);
        return kOk;
    });
}

// (voice, destination, source channels, destination channels, levels, opset)
uint64_t SetOutputMatrix(PPCContext&, const Args& a) {
    uint32_t dest = a[1];
    uint32_t src = a[2];
    uint32_t dst = a[3];
    uint32_t levels = a[4];
    uint32_t opset = a[5];
    return WithVoice(a[0], [&](Voice& v) {
        Send* s = FindSend(v, dest);
        Voice* to = s ? Destination(v, *s) : nullptr;
        if (!to || src != v.channels || dst != to->channels || !levels) return kInvalidCall;
        std::vector<float> m(size_t(src) * dst);
        for (uint32_t i = 0; i < m.size(); i++) m[i] = GF(levels + i * 4);
        Apply(v, opset, [dest, m = std::move(m)](Voice& w) {
            if (Send* t = FindSend(w, dest)) t->matrix = m;
        });
        return kOk;
    });
}

// (voice, destination, source channels, destination channels, levels out)
uint64_t GetOutputMatrix(PPCContext&, const Args& a) {
    uint32_t dest = a[1];
    uint32_t src = a[2];
    uint32_t dst = a[3];
    uint32_t out = a[4];
    return WithVoice(a[0], [&](Voice& v) {
        Send* s = FindSend(v, dest);
        Voice* to = s ? Destination(v, *s) : nullptr;
        if (!to || src != v.channels || dst != to->channels) return kOk;
        std::vector<float> m = s->matrix.empty() ? DefaultMatrix(src, dst) : s->matrix;
        for (uint32_t i = 0; i < m.size(); i++) PF(out + i * 4, m[i]);
        return kOk;
    });
}

uint64_t DestroyVoice(PPCContext&, const Args& a) {
    return WithVoice(a[0], [](Voice& v) {
        FreeVoice(v);
        return kOk;
    });
}

PPCFunc* const kVoiceSlots[] = {
    Slot<GetVoiceDetails>,     Slot<SetOutputVoices>,           Slot<SetEffectChain>,
    Slot<EnableEffect>,        Slot<DisableEffect>,             Slot<GetEffectState>,
    Slot<SetEffectParameters>, Slot<GetEffectParameters>,       Slot<SetFilterParameters>,
    Slot<GetFilterParameters>, Slot<SetOutputFilterParameters>, Slot<GetOutputFilterParameters>,
    Slot<SetVolume>,           Slot<GetVolume>,                 Slot<SetChannelVolumes>,
    Slot<GetChannelVolumes>,   Slot<SetOutputMatrix>,           Slot<GetOutputMatrix>,
    Slot<DestroyVoice>,
};

// Source voices (IXAudio2SourceVoice)

// (voice, flags, opset)
uint64_t Start(PPCContext&, const Args& a) {
    uint32_t flags = a[1];
    uint32_t opset = a[2];
    return WithSource(a[0], [&](Voice& v) {
        if (flags) return kInvalidCall;
        Apply(v, opset, [](Voice& w) { w.started = true; });
        return kOk;
    });
}

// (voice, flags, opset): XAUDIO2_PLAY_TAILS lets effects ring out, the host runs none
uint64_t Stop(PPCContext&, const Args& a) {
    uint32_t opset = a[2];
    return WithSource(a[0], [&](Voice& v) {
        Apply(v, opset, [](Voice& w) { w.started = false; });
        return kOk;
    });
}

// a WMA buffer's last packet holds its decoded length
uint32_t WmaFrames(const Voice& v, const Buffer& b) {
    return b.packets ? R32(b.decoded_bytes + (b.packets - 1) * 4) / v.block_align : 0;
}

// a buffer's play region, and its loop region, which a 0 length runs to the end of the play region; a WMA buffer
// loops its whole play region
Buffer ReadBuffer(const Voice& v, uint32_t p, uint32_t wma) {
    Buffer b;
    b.flags = R32(p + kBufferFlags);
    b.audio = R32(p + kBufferAudio);
    b.context = R32(p + kBufferContext);
    uint32_t bytes = R32(p + kBufferBytes);
    uint32_t frames = bytes / v.block_align;
    if (v.xma) {
        b.packets = bytes / kXmaPacketBytes;
        frames = kToTheEnd;
    } else if (v.wma) {
        b.packets = R32(wma + kWmaPackets);
        b.decoded_bytes = R32(wma + kWmaDecodedBytes);
        frames = WmaFrames(v, b);
    }
    uint32_t length = R32(p + kBufferPlayLength);
    b.play_begin = R32(p + kBufferPlayBegin);
    b.play_end = length ? b.play_begin + length : frames;
    b.loops = R32(p + kBufferLoopCount);
    uint32_t loop_length = v.wma ? 0 : R32(p + kBufferLoopLength);
    b.loop_begin = v.wma ? b.play_begin : R32(p + kBufferLoopBegin);
    b.loop_end = loop_length ? b.loop_begin + loop_length : b.play_end;
    return b;
}

// a coded buffer is whole packets: XMA's of 2048 bytes, WMA's of the format's block align with a decoded table
bool WholePackets(const Voice& v, const Buffer& b, uint32_t bytes) {
    if (v.xma) return b.packets && bytes % kXmaPacketBytes == 0;
    if (v.wma) return b.packets && b.decoded_bytes && bytes >= b.packets * v.packet_bytes;
    return true;
}

// (voice, buffer, WMA buffer)
uint64_t SubmitSourceBuffer(PPCContext&, const Args& a) {
    uint32_t p = a[1];
    uint32_t wma = a[2];
    return WithSource(a[0], [&](Voice& v) {
        if (!p || v.buffers.size() >= kMaxQueued || (v.wma && !wma)) return kInvalidCall;
        Buffer b = ReadBuffer(v, p, wma);
        if (!b.audio || !WholePackets(v, b, R32(p + kBufferBytes))) return kInvalidCall;
        if (b.play_end <= b.play_begin) return kInvalidCall;
        if (v.buffers.empty()) v.position = b.play_begin;
        v.buffers.push_back(b);
        return kOk;
    });
}

// the next coded buffer decodes from its own start
void ResetDecoder(Voice& v) {
    v.pcm.clear();
    v.packet = 0;
    if (v.xma) v.xma->Jump();
    if (v.wma) v.wma->Jump();
}

// a running voice keeps the buffer it plays; the others end at the next pass
uint64_t FlushSourceBuffers(PPCContext&, const Args& a) {
    return WithSource(a[0], [](Voice& v) {
        size_t keep = v.started && !v.buffers.empty() && v.buffers.front().started ? 1 : 0;
        for (size_t i = keep; i < v.buffers.size() && v.callback; i++)
            g_flushed.push_back({v.callback, kOnBufferEnd, v.buffers[i].context});
        v.buffers.resize(keep);
        if (!keep) ResetDecoder(v);
        return kOk;
    });
}

// the last buffer queued ends the stream
uint64_t Discontinuity(PPCContext&, const Args& a) {
    return WithSource(a[0], [](Voice& v) {
        if (!v.buffers.empty()) v.buffers.back().flags |= kEndOfStream;
        return kOk;
    });
}

// (voice, opset): the current buffer plays on past its loop
uint64_t ExitLoop(PPCContext&, const Args& a) {
    uint32_t opset = a[1];
    return WithSource(a[0], [&](Voice& v) {
        Apply(v, opset, [](Voice& w) {
            if (!w.buffers.empty()) w.buffers.front().loops = 0;
        });
        return kOk;
    });
}

// (voice, state out, flags)
uint64_t GetState(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    uint32_t flags = a[2];
    return WithSource(a[0], [&](Voice& v) {
        W32(out + kStateContext, v.buffers.empty() ? 0 : v.buffers.front().context);
        W32(out + kStateQueued, uint32_t(v.buffers.size()));
        if (flags & kNoSamplesPlayed) return kOk;
        uint64_t samples = uint64_t(v.played);
        W32(out + kStateSamples, uint32_t(samples >> 32));
        W32(out + kStateSamples + 4, uint32_t(samples));
        return kOk;
    });
}

// (voice, f1 ratio, opset): kept between 1/1024 and the voice's maximum
uint64_t SetFrequencyRatio(PPCContext&, const Args& a) {
    float ratio = float(a.Float(0));
    uint32_t opset = a[2];
    return WithSource(a[0], [&](Voice& v) {
        if (v.flags & kNoPitch) return kInvalidCall;
        float kept = std::clamp(ratio, kMinFrequencyRatio, v.max_ratio);
        Apply(v, opset, [=](Voice& w) { w.ratio = kept; });
        return kOk;
    });
}

uint64_t GetFrequencyRatio(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithSource(a[0], [&](Voice& v) {
        PF(out, v.ratio);
        return kOk;
    });
}

// (voice, rate): only with nothing queued
uint64_t SetSourceSampleRate(PPCContext&, const Args& a) {
    uint32_t rate = a[1];
    return WithSource(a[0], [&](Voice& v) {
        if (!v.buffers.empty() || !rate) return kInvalidCall;
        v.rate = rate;
        if (v.xma) v.xma = std::make_unique<audio::XmaDecoder>(rate, v.channels);
        v.wma_format.rate = rate;
        if (v.wma) v.wma = std::make_unique<audio::WmaDecoder>(v.wma_format);
        return kOk;
    });
}

// (voice, on): the console's only extra slot, setting or clearing the music flag
uint64_t SetMusic(PPCContext&, const Args& a) {
    bool on = a[1] != 0;
    return WithSource(a[0], [&](Voice& v) {
        v.flags = on ? v.flags | kMusic : v.flags & ~kMusic;
        return kOk;
    });
}

// the library's own initialise and release slots, which titles never call
uint64_t LibraryOnly(PPCContext&, const Args&) { return kInvalidCall; }

PPCFunc* const kSourceSlots[] = {
    Slot<GetVoiceDetails>,     Slot<SetOutputVoices>,           Slot<SetEffectChain>,
    Slot<EnableEffect>,        Slot<DisableEffect>,             Slot<GetEffectState>,
    Slot<SetEffectParameters>, Slot<GetEffectParameters>,       Slot<SetFilterParameters>,
    Slot<GetFilterParameters>, Slot<SetOutputFilterParameters>, Slot<GetOutputFilterParameters>,
    Slot<SetVolume>,           Slot<GetVolume>,                 Slot<SetChannelVolumes>,
    Slot<GetChannelVolumes>,   Slot<SetOutputMatrix>,           Slot<GetOutputMatrix>,
    Slot<DestroyVoice>,        Slot<Start>,                     Slot<Stop>,
    Slot<SubmitSourceBuffer>,  Slot<FlushSourceBuffers>,        Slot<Discontinuity>,
    Slot<ExitLoop>,            Slot<GetState>,                  Slot<SetFrequencyRatio>,
    Slot<GetFrequencyRatio>,   Slot<SetSourceSampleRate>,       Slot<SetMusic>,
    Slot<LibraryOnly>,         Slot<LibraryOnly>,
};

Voice* NewVoice(Engine& e, Kind kind, uint32_t channels, uint32_t rate, uint32_t flags) {
    static const uint32_t voice_vtable = MakeVtable(kVoiceSlots);
    static const uint32_t source_vtable = MakeVtable(kSourceSlots);
    uint32_t object = NewObject(kind == Kind::Source ? source_vtable : voice_vtable);
    if (!object) return nullptr;
    auto v = std::make_unique<Voice>();
    v->object = object;
    v->engine = &e;
    v->kind = kind;
    v->flags = flags;
    v->channels = channels;
    v->rate = rate;
    v->channel_volumes.assign(channels, 1.0f);
    v->mix.assign(size_t(kPassFrames) * channels, 0.0f);
    Voice* made = v.get();
    e.order.push_back(made);
    g_voices[object] = std::move(v);
    return made;
}

// the PCM layouts the library's PCM voice takes: integer PCM, float, and either as WAVEFORMATEXTENSIBLE
bool ReadPcmFormat(uint32_t f, uint16_t tag, Voice& v) {
    uint32_t bits = R16(f + kFormatBits);
    if (tag == kTagExtensible) tag = uint16_t(R32(f + kFormatSubFormat));
    if (tag == kTagFloat && bits == 32) v.sample = Sample::Float32;
    else if (tag == kTagPcm && bits == 8) v.sample = Sample::Unsigned8;
    else if (tag == kTagPcm && bits == 16) v.sample = Sample::Signed16;
    else if (tag == kTagPcm && bits == 24) v.sample = Sample::Signed24;
    else if (tag == kTagPcm && bits == 32) v.sample = Sample::Signed32;
    else return false;
    v.sample_bytes = bits / 8;
    v.block_align = v.channels * v.sample_bytes;
    return true;
}

// Engine (IXAudio2)

// (engine, iid, interface out)
uint64_t QueryInterface(PPCContext&, const Args& a) {
    uint32_t iid = a[1];
    uint32_t out = a[2];
    if (!out) return kInvalidCall;
    return WithEngine(a[0], [&](Engine& e) {
        if (!IsIid(iid, kIidXAudio2) && !IsIid(iid, kIidUnknown)) {
            W32(out, 0);
            return kNoInterface;
        }
        e.refs++;
        W32(out, e.object);
        return kOk;
    });
}

uint64_t AddRef(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    Engine* e = FindEngine(a[0]);
    return e ? ++e->refs : 0;
}

// the count left; the engine and its voices go at 0
uint64_t Release(PPCContext&, const Args& a) {
    std::lock_guard lock(g_lock);
    Engine* e = FindEngine(a[0]);
    if (!e) return 0;
    if (--e->refs) return e->refs;
    FreeEngine(*e);
    return 0;
}

// one output: the host's
uint64_t GetDeviceCount(PPCContext&, const Args& a) {
    W32(a[1], 1);
    return kOk;
}

// (engine, index, details out): the console's 5.1 at 48 kHz
uint64_t GetDeviceDetails(PPCContext&, const Args& a) {
    uint32_t out = a[2];
    if (a[1] != 0 || !out) return kInvalidCall;
    std::memset(HostPtr(out), 0, kDetailsBytes);
    W32(out + kDetailsRole, kGlobalDefaultDevice);
    WriteDeviceFormat(out + kDetailsFormat);
    return kOk;
}

// XAudio2Create already initialised it
uint64_t Initialize(PPCContext&, const Args&) { return kOk; }

uint64_t RegisterForCallbacks(PPCContext&, const Args& a) {
    uint32_t callback = a[1];
    return WithEngine(a[0], [&](Engine& e) {
        e.callbacks.push_back(callback);
        return kOk;
    });
}

uint64_t UnregisterForCallbacks(PPCContext&, const Args& a) {
    uint32_t callback = a[1];
    return WithEngine(a[0], [&](Engine& e) {
        auto it = std::find(e.callbacks.begin(), e.callbacks.end(), callback);
        if (it != e.callbacks.end()) e.callbacks.erase(it);
        return kOk;
    });
}

// the arguments of CreateSourceVoice
struct SourceArgs {
    uint32_t out;
    uint32_t format;
    uint32_t flags;
    float max_ratio;
    uint32_t callback;
    uint32_t sends;
    uint32_t chain;
};

// XMA2WAVEFORMATEX: the decoder takes the channels and rate, the buffers carry the rest
bool MakeXma(Voice& v, float max_ratio) {
    float limit = v.channels == 1 ? kXmaMonoRateLimit : kXmaRateLimit;
    if (v.rate * max_ratio > limit) return false;
    v.xma = std::make_unique<audio::XmaDecoder>(v.rate, v.channels);
    v.sample = Sample::Signed16;
    v.sample_bytes = 2;
    v.block_align = v.channels * v.sample_bytes;
    return true;
}

// xWMA: WAVEFORMATEX with no codec data, packets of its block align
bool MakeWma(Voice& v, uint32_t format, uint16_t tag) {
    uint32_t packet_bytes = R16(format + kFormatBlockAlign);
    if (!packet_bytes) return false;
    v.wma_format = {tag == kTagWmaPro, v.channels, v.rate, R32(format + kFormatBytesPerSecond), packet_bytes};
    v.wma = std::make_unique<audio::WmaDecoder>(v.wma_format);
    v.packet_bytes = packet_bytes;
    v.sample = Sample::Signed16;
    v.sample_bytes = 2;
    v.block_align = v.channels * v.sample_bytes;
    return true;
}

// a PCM, XMA2 or WMA source voice; nothing is made when the format or sends are not ones it takes
uint64_t MakeSource(Engine& e, const SourceArgs& s) {
    uint32_t channels = R16(s.format + kFormatChannels);
    uint32_t rate = R32(s.format + kFormatRate);
    uint16_t tag = R16(s.format + kFormatTag);
    if (!channels || channels > kMaxChannels || !rate) return kInvalidCall;
    Voice* v = NewVoice(e, Kind::Source, channels, rate, s.flags);
    if (!v) return kOutOfMemory;
    bool taken = false;
    if (tag == kTagXma2) taken = MakeXma(*v, s.max_ratio);
    else if (tag == kTagWma || tag == kTagWmaPro) taken = MakeWma(*v, s.format, tag);
    else taken = ReadPcmFormat(s.format, tag, *v);
    if (!taken) {
        LOGE("xaudio2: source format %04X, %u bits at %u Hz not taken", tag, R16(s.format + kFormatBits), rate);
        FreeVoice(*v);
        return kInvalidCall;
    }
    if (!ReadSends(*v, s.sends, v->sends)) {
        FreeVoice(*v);
        return kInvalidCall;
    }
    v->callback = s.callback;
    v->max_ratio = std::max(s.max_ratio, kMinFrequencyRatio);
    ReadEffectChain(*v, s.chain);
    W32(s.out, v->object);
    return kOk;
}

// (engine, voice out, format, flags, f1 maximum frequency ratio, callback, sends, effect chain); the float takes
// the fifth register's place, so the callback comes in r8
uint64_t CreateSourceVoice(PPCContext&, const Args& a) {
    SourceArgs s{a[1], a[2], a[3], float(a.Float(0)), a[5], a[6], a[7]};
    if (!s.out || !s.format) return kInvalidCall;
    return WithEngine(a[0], [&](Engine& e) { return MakeSource(e, s); });
}

// (engine, voice out, channels, rate, flags, processing stage, sends, effect chain)
uint64_t CreateSubmixVoice(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    uint32_t channels = a[2];
    uint32_t rate = SnapRate(a[3]);
    uint32_t flags = a[4];
    uint32_t stage = a[5];
    uint32_t sends = a[6];
    uint32_t chain = a[7];
    if (!out || !channels || channels > kMaxChannels) return kInvalidCall;
    if (rate != kRate) LOGR("xaudio2: submix voice at %u Hz mixes at %u", rate, kRate);
    return WithEngine(a[0], [&](Engine& e) {
        Voice* v = NewVoice(e, Kind::Submix, channels, rate, flags);
        if (!v) return kOutOfMemory;
        if (!ReadSends(*v, sends, v->sends)) {
            FreeVoice(*v);
            return kInvalidCall;
        }
        v->stage = stage;
        ReadEffectChain(*v, chain);
        W32(out, v->object);
        return kOk;
    });
}

// (engine, voice out, channels, rate, flags, device, effect chain): 0 channels or rate take the device's
uint64_t CreateMasteringVoice(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    uint32_t channels = a[2] ? a[2] : kMasterChannels;
    uint32_t rate = SnapRate(a[3]);
    uint32_t flags = a[4];
    uint32_t device = a[5];
    uint32_t chain = a[6];
    if (!out || device != 0 || channels > kMaxChannels) return kInvalidCall;
    if (rate != kRate) LOGR("xaudio2: mastering voice at %u Hz mixes at %u", rate, kRate);
    return WithEngine(a[0], [&](Engine& e) {
        Voice* v = NewVoice(e, Kind::Master, channels, rate, flags);
        if (!v) return kOutOfMemory;
        ReadEffectChain(*v, chain);
        e.master = v;
        W32(out, v->object);
        return kOk;
    });
}

uint64_t StartEngine(PPCContext&, const Args& a) {
    return WithEngine(a[0], [](Engine& e) {
        e.started = true;
        return kOk;
    });
}

uint64_t StopEngine(PPCContext&, const Args& a) {
    return WithEngine(a[0], [](Engine& e) {
        e.started = false;
        return kOk;
    });
}

// (engine, opset): the changes made with it, in the order they were made
uint64_t CommitChanges(PPCContext&, const Args& a) {
    uint32_t opset = a[1];
    return WithEngine(a[0], [&](Engine& e) {
        std::vector<Deferred> due;
        std::erase_if(e.deferred, [&](Deferred& d) {
            if (opset != kCommitAll && d.opset != opset) return false;
            due.push_back(std::move(d));
            return true;
        });
        for (Deferred& d : due)
            if (Voice* v = FindVoice(d.voice)) d.apply(*v);
        return kOk;
    });
}

uint64_t GetPerformanceData(PPCContext&, const Args& a) {
    std::memset(HostPtr(a[1]), 0, kPerformanceBytes);
    return kOk;
}

uint64_t SetDebugConfiguration(PPCContext&, const Args&) { return kOk; }

PPCFunc* const kEngineSlots[] = {
    Slot<QueryInterface>,       Slot<AddRef>,                 Slot<Release>,
    Slot<GetDeviceCount>,       Slot<GetDeviceDetails>,       Slot<Initialize>,
    Slot<RegisterForCallbacks>, Slot<UnregisterForCallbacks>, Slot<CreateSourceVoice>,
    Slot<CreateSubmixVoice>,    Slot<CreateMasteringVoice>,   Slot<StartEngine>,
    Slot<StopEngine>,           Slot<CommitChanges>,          Slot<GetPerformanceData>,
    Slot<SetDebugConfiguration>,
};

// Mixing

// XAudio2's state variable filter, in place over interleaved frames
void RunFilter(const Filter& f, FilterState& st, float* buf, uint32_t channels) {
    st.low.resize(channels, 0.0f);
    st.band.resize(channels, 0.0f);
    for (uint32_t s = 0; s < kPassFrames; s++) {
        for (uint32_t c = 0; c < channels; c++) {
            float& x = buf[s * channels + c];
            float low = st.low[c] + f.frequency * st.band[c];
            float high = x - low - f.one_over_q * st.band[c];
            float band = f.frequency * high + st.band[c];
            st.low[c] = low;
            st.band[c] = band;
            if (f.type == kLowPass) x = low;
            else if (f.type == kBandPass) x = band;
            else if (f.type == kHighPass) x = high;
            else x = low + high;
        }
    }
}

// the voice's filter, volume and channel volumes, as XAudio2 applies them before the sends
void ApplyGains(Voice& v, std::vector<float>& buf) {
    if (v.flags & kUseFilter) RunFilter(v.filter, v.filter_state, buf.data(), v.channels);
    for (uint32_t s = 0; s < kPassFrames; s++)
        for (uint32_t c = 0; c < v.channels; c++) buf[s * v.channels + c] *= v.volume * v.channel_volumes[c];
}

// buf through each send's filter and matrix into its destination's input
void Route(Voice& v, const std::vector<float>& buf) {
    std::vector<float> filtered;
    for (Send& s : v.sends) {
        Voice* to = Destination(v, s);
        if (!to) continue;
        const float* in = buf.data();
        if (s.use_filter) {
            filtered = buf;
            RunFilter(s.filter, s.state, filtered.data(), v.channels);
            in = filtered.data();
        }
        std::vector<float> m = s.matrix.empty() ? DefaultMatrix(v.channels, to->channels) : s.matrix;
        for (uint32_t f = 0; f < kPassFrames; f++) {
            for (uint32_t d = 0; d < to->channels; d++) {
                float sum = 0.0f;
                for (uint32_t c = 0; c < v.channels; c++) sum += in[f * v.channels + c] * m[d * v.channels + c];
                to->mix[f * to->channels + d] += sum;
            }
        }
    }
}

float SampleAt(const Voice& v, const Buffer& b, uint32_t frame, uint32_t channel) {
    if (Coded(v)) return v.pcm[size_t(frame) * v.channels + channel] / 32768.0f;
    uint32_t at = b.audio + frame * v.block_align + channel * v.sample_bytes;
    switch (v.sample) {
    case Sample::Unsigned8:
        return (int(R8(at)) - 128) / 128.0f;
    case Sample::Signed16:
        return int16_t(R16(at)) / 32768.0f;
    case Sample::Signed24:
        return int32_t((uint32_t(R16(at)) << 16 | uint32_t(R8(at + 2)) << 8)) / 2147483648.0f;
    case Sample::Signed32:
        return int32_t(R32(at)) / 2147483648.0f;
    case Sample::Float32:
        return GF(at);
    }
    return 0.0f;
}

bool Looping(const Buffer& b) { return b.loops != 0 && b.loop_end > b.loop_begin; }

uint32_t EndOf(const Buffer& b) { return Looping(b) ? b.loop_end : b.play_end; }

uint32_t DecodedFrames(const Voice& v) { return uint32_t(v.pcm.size() / v.channels); }

// the next packet of a coded buffer; a WMA packet the decoder gives less of is filled to its table's length
void DecodePacket(Voice& v, const Buffer& b) {
    uint32_t i = v.packet++;
    if (v.xma) {
        v.xma->Packet(static_cast<const uint8_t*>(HostPtr(b.audio + i * kXmaPacketBytes)), v.pcm);
        return;
    }
    v.wma->Packet(static_cast<const uint8_t*>(HostPtr(b.audio + i * v.packet_bytes)), v.pcm);
    size_t samples = R32(b.decoded_bytes + i * 4) / v.sample_bytes;
    if (v.pcm.size() < samples) v.pcm.resize(samples);
}

// the current coded buffer decoded up to frame f; false past its last packet
bool Decode(Voice& v, const Buffer& b, uint32_t f) {
    while (DecodedFrames(v) <= f) {
        if (v.packet >= b.packets) return false;
        DecodePacket(v, b);
    }
    return true;
}

bool FrameReady(Voice& v, const Buffer& b, uint32_t f) { return f < EndOf(b) && (!Coded(v) || Decode(v, b, f)); }

// where the current buffer stops giving frames: its region's end, or a coded buffer's last decoded frame
uint32_t StopAt(const Voice& v, const Buffer& b) {
    return Coded(v) ? std::min(EndOf(b), DecodedFrames(v)) : EndOf(b);
}

// past the current buffer's end: back to its loop start, or on to the next buffer; false once none is left
bool NextBuffer(Voice& v, std::vector<Event>& events) {
    Buffer& b = v.buffers.front();
    double over = std::max(0.0, v.position - StopAt(v, b));
    if (Looping(b)) {
        if (b.loops != kLoopInfinite) b.loops--;
        if (v.callback) events.push_back({v.callback, kOnLoopEnd, b.context});
        v.position = b.loop_begin + over;
        return true;
    }
    if (v.callback) events.push_back({v.callback, kOnBufferEnd, b.context});
    if (b.flags & kEndOfStream) {
        if (v.callback) events.push_back({v.callback, kOnStreamEnd, 0});
        v.played = 0;
    }
    v.buffers.pop_front();
    ResetDecoder(v);
    if (v.buffers.empty()) return false;
    v.position = v.buffers.front().play_begin + over;
    return true;
}

// a pass of the source, resampled by its rate and frequency ratio
void RenderSource(Voice& v, std::vector<float>& out, std::vector<Event>& events) {
    constexpr uint32_t kMaxTurns = 64;  // loops or buffers that play nothing in one pass
    double step = double(v.rate) / kRate * v.ratio;
    uint32_t turns = 0;
    uint32_t s = 0;
    while (s < kPassFrames && !v.buffers.empty()) {
        Buffer& b = v.buffers.front();
        if (!b.started && v.callback) events.push_back({v.callback, kOnBufferStart, b.context});
        b.started = true;
        uint32_t f = uint32_t(v.position);
        if (!FrameReady(v, b, f)) {
            if (++turns > kMaxTurns || !NextBuffer(v, events)) break;
            continue;
        }
        uint32_t g = FrameReady(v, b, f + 1) ? f + 1 : f;
        float t = float(v.position - f);
        for (uint32_t c = 0; c < v.channels; c++) {
            float x = SampleAt(v, b, f, c);
            out[s * v.channels + c] = x + (SampleAt(v, b, g, c) - x) * t;
        }
        v.position += step;
        v.played += step;
        s++;
    }
}

// the bytes the voice needs queued beyond what it has to play this pass, for OnVoiceProcessingPassStart
uint32_t BytesRequired(const Voice& v) {
    double need = kPassFrames * double(v.rate) / kRate * v.ratio + 1;
    double have = 0;
    for (const Buffer& b : v.buffers) {
        if (b.loops == kLoopInfinite && Looping(b)) return 0;
        double from = &b == &v.buffers.front() ? v.position : b.play_begin;
        have += EndOf(b) - from;
    }
    return have >= need ? 0 : uint32_t(std::ceil(need - have)) * v.block_align;
}

// sources in creation order, then submixes by processing stage, each into the inputs its sends reach
void ProcessEngine(Engine& e, std::vector<Event>& events) {
    std::vector<float> buf;
    for (Voice* v : e.order) {
        if (v->kind != Kind::Source || !v->started || v->buffers.empty()) continue;
        buf.assign(size_t(kPassFrames) * v->channels, 0.0f);
        RenderSource(*v, buf, events);
        ApplyGains(*v, buf);
        Route(*v, buf);
    }
    std::vector<Voice*> submixes;
    for (Voice* v : e.order)
        if (v->kind == Kind::Submix) submixes.push_back(v);
    std::stable_sort(submixes.begin(), submixes.end(), [](Voice* a, Voice* b) { return a->stage < b->stage; });
    for (Voice* v : submixes) {
        buf = v->mix;
        std::fill(v->mix.begin(), v->mix.end(), 0.0f);
        ApplyGains(*v, buf);
        Route(*v, buf);
    }
}

// each engine's mastering voice lands on the host's 5.1 by channel, channels past it dropped
void AddMaster(Voice& m, float* out) {
    uint32_t channels = std::min(m.channels, kMasterChannels);
    for (uint32_t s = 0; s < kPassFrames; s++) {
        for (uint32_t c = 0; c < channels; c++) {
            float gain = m.volume * m.channel_volumes[c];
            out[s * kMasterChannels + c] += m.mix[s * m.channels + c] * gain;
        }
    }
    std::fill(m.mix.begin(), m.mix.end(), 0.0f);
}

// the guest callbacks a pass makes before and after it mixes
struct PassCalls {
    std::vector<uint32_t> engines;
    std::vector<Event> voice_start;
    std::vector<uint32_t> voice_end;
};

PassCalls Calls() {
    std::lock_guard lock(g_lock);
    PassCalls p;
    for (auto& [object, e] : g_engines) {
        if (!e->started) continue;
        p.engines.insert(p.engines.end(), e->callbacks.begin(), e->callbacks.end());
        for (Voice* v : e->order) {
            if (v->kind != Kind::Source || !v->started || !v->callback) continue;
            p.voice_start.push_back({v->callback, kOnVoicePassStart, BytesRequired(*v)});
            p.voice_end.push_back(v->callback);
        }
    }
    return p;
}

void Notify(PPCContext& ctx, const std::vector<uint32_t>& callbacks, uint32_t slot) {
    for (uint32_t cb : callbacks) CallGuest(ctx, R32(R32(cb) + slot), {cb});
}

void Run(PPCContext& ctx, const std::vector<Event>& events) {
    for (const Event& e : events) CallGuest(ctx, R32(R32(e.callback) + e.slot), {e.callback, e.arg});
}

// a pass of every started engine; callbacks run without g_lock, as titles call the engine in them
void MixPass(PPCContext& ctx, float* out) {
    PassCalls calls = Calls();
    Notify(ctx, calls.engines, kOnPassStart);
    Run(ctx, calls.voice_start);
    std::vector<Event> events;
    {
        std::lock_guard lock(g_lock);
        events.swap(g_flushed);
        std::fill(out, out + kPassFrames * kMasterChannels, 0.0f);
        for (auto& [object, e] : g_engines) {
            if (!e->started) continue;
            ProcessEngine(*e, events);
            if (e->master) AddMaster(*e->master, out);
        }
    }
    Run(ctx, events);
    Notify(ctx, calls.voice_end, kOnVoicePassEnd);
    Notify(ctx, calls.engines, kOnPassEnd);
}

// a pass at a time into the host's voice, keeping a few queued; the clock paces it without a device
void StartMixer() {
    StartHostThread("xaudio2", [](PPCContext& ctx) {
        bool host = audio::OpenOutput();
        std::vector<float> pass(size_t(kPassFrames) * kMasterChannels);
        uint32_t target = kQueueMin;
        auto deadline = std::chrono::steady_clock::now();
        for (;;) {
            if (host) {
                uint32_t queued = audio::QueuedBuffers();
                if (queued == 0 && target < kQueueMax) target++;
                if (queued >= target) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
            } else {
                deadline += std::chrono::microseconds(1000000ull * kPassFrames / kRate);
                std::this_thread::sleep_until(deadline);
            }
            MixPass(ctx, pass.data());
            audio::Submit(pass.data(), kPassFrames);
        }
    });
}

}  // namespace

// (engine out, flags, processor): made initialised and started, as the library's Initialize leaves it
HLE_FUNC(XAudio2Create) {
    uint32_t out = a[0];
    uint32_t flags = a[1];
    if (!out || (flags & ~kDebugEngine)) return kInvalidCall;
    static const uint32_t vtable = MakeVtable(kEngineSlots);
    std::lock_guard lock(g_lock);
    uint32_t object = NewObject(vtable);
    if (!object) return kOutOfMemory;
    auto e = std::make_unique<Engine>();
    e->object = object;
    g_engines[object] = std::move(e);
    std::call_once(g_started, StartMixer);
    W32(out, object);
    return kOk;
}

}  // namespace xaudio2

#endif
