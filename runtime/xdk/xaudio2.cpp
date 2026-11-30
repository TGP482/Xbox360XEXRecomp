// XAudio2 (the XDK's second audio engine) for titles that link it, at the API level on a host mixer that plays
// through the host's XAudio2. IXAudio2 and its voices are guest objects whose vtables hold host functions, so the
// library's engine and its render driver never run. A pass mixes 256 frames at 48 kHz, as the console's does.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "audio/xaudio2.h"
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
constexpr uint32_t kUseFilter = 0x8;    // XAUDIO2_VOICE_USEFILTER

constexpr uint8_t kIidXAudio2[16] = {0x8B, 0xCF, 0x1F, 0x58, 0x9F, 0xE7, 0x45, 0x83,
                                     0x8A, 0xC6, 0xE2, 0xAD, 0xC4, 0x65, 0xC8, 0xBB};
constexpr uint8_t kIidUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};

// IXAudio2EngineCallback
constexpr uint32_t kOnPassStart = 0x00;
constexpr uint32_t kOnPassEnd = 0x04;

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
constexpr uint32_t kFormatSubFormat = 0x18;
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

// XAUDIO2_FILTER_PARAMETERS
constexpr uint32_t kFilterType = 0x0;
constexpr uint32_t kFilterFrequency = 0x4;
constexpr uint32_t kFilterOneOverQ = 0x8;

// the library keeps a mastering rate on 375 Hz steps, rounding down, or up when that falls under 32 kHz
constexpr uint32_t kRateStep = 375;
constexpr uint32_t kRateFloor = 32000;
constexpr uint32_t kPerformanceBytes = 0x40;  // XAUDIO2_PERFORMANCE_DATA as the library fills it

struct Engine;

enum class Kind { Source, Submix, Master };

// a low pass at the top frequency passes everything, XAudio2's default
struct Filter {
    uint32_t type = 0;
    float frequency = 1.0f;
    float one_over_q = 1.0f;
};

struct Voice {
    uint32_t object = 0;
    Engine* engine = nullptr;
    Kind kind = Kind::Master;
    uint32_t flags = 0;
    uint32_t channels = 0;
    uint32_t rate = kRate;
    float volume = 1.0f;
    std::vector<float> channel_volumes;
    std::vector<bool> effects;  // enabled, one per effect in its chain
    Filter filter;
    std::vector<float> mix;  // what reached its input this pass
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
    std::vector<uint32_t> callbacks;
    std::vector<Deferred> deferred;
};

std::mutex g_lock;
std::unordered_map<uint32_t, std::unique_ptr<Engine>> g_engines;  // by the guest object
std::unordered_map<uint32_t, std::unique_ptr<Voice>> g_voices;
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

void PF(uint32_t va, float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    W32(va, bits);
}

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

uint32_t MasteringRate(uint32_t rate) {
    if (!rate) return kRate;
    uint32_t snapped = rate - rate % kRateStep;
    if (snapped != rate && snapped < kRateFloor) snapped += kRateStep;
    return snapped;
}

void FreeVoice(Voice& v) {
    std::erase_if(v.engine->deferred, [&](const Deferred& d) { return d.voice == v.object; });
    if (v.engine->master == &v) v.engine->master = nullptr;
    uint32_t object = v.object;
    g_voices.erase(object);
    mem::FreeSystem(object);
}

// the engine's voices go with it
void FreeEngine(Engine& e) {
    std::vector<Voice*> owned;
    for (auto& [object, v] : g_voices)
        if (v->engine == &e) owned.push_back(v.get());
    for (Voice* v : owned) FreeVoice(*v);
    uint32_t object = e.object;
    g_engines.erase(object);
    mem::FreeSystem(object);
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

// a mastering voice sends nowhere
uint64_t SetOutputVoices(PPCContext&, const Args&) { return kInvalidCall; }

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

// (voice, parameters, opset): only voices made with XAUDIO2_VOICE_USEFILTER have one
uint64_t SetFilterParameters(PPCContext&, const Args& a) {
    uint32_t p = a[1];
    uint32_t opset = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (v.kind == Kind::Master || !(v.flags & kUseFilter) || !p) return kInvalidCall;
        Filter f{R32(p + kFilterType), GF(p + kFilterFrequency), GF(p + kFilterOneOverQ)};
        Apply(v, opset, [=](Voice& w) { w.filter = f; });
        return kOk;
    });
}

uint64_t GetFilterParameters(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        W32(out + kFilterType, v.filter.type);
        PF(out + kFilterFrequency, v.filter.frequency);
        PF(out + kFilterOneOverQ, v.filter.one_over_q);
        return kOk;
    });
}

uint64_t SetOutputFilterParameters(PPCContext&, const Args&) { return kInvalidCall; }
uint64_t GetOutputFilterParameters(PPCContext&, const Args&) { return kOk; }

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

uint64_t SetOutputMatrix(PPCContext&, const Args&) { return kInvalidCall; }
uint64_t GetOutputMatrix(PPCContext&, const Args&) { return kOk; }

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

Voice* NewVoice(Engine& e, Kind kind, uint32_t channels, uint32_t rate, uint32_t flags) {
    static const uint32_t vtable = MakeVtable(kVoiceSlots);
    uint32_t object = NewObject(vtable);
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
    g_voices[object] = std::move(v);
    return made;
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

uint64_t CreateSourceVoice(PPCContext&, const Args&) {
    LOGE("xaudio2: source voices are not made yet");
    return kInvalidCall;
}

uint64_t CreateSubmixVoice(PPCContext&, const Args&) {
    LOGE("xaudio2: submix voices are not made yet");
    return kInvalidCall;
}

// (engine, voice out, channels, rate, flags, device, effect chain): 0 channels or rate take the device's
uint64_t CreateMasteringVoice(PPCContext&, const Args& a) {
    uint32_t out = a[1];
    uint32_t channels = a[2] ? a[2] : kMasterChannels;
    uint32_t rate = MasteringRate(a[3]);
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

std::vector<uint32_t> PassCallbacks() {
    std::lock_guard lock(g_lock);
    std::vector<uint32_t> list;
    for (auto& [object, e] : g_engines)
        if (e->started) list.insert(list.end(), e->callbacks.begin(), e->callbacks.end());
    return list;
}

void Notify(PPCContext& ctx, const std::vector<uint32_t>& callbacks, uint32_t slot) {
    for (uint32_t cb : callbacks) CallGuest(ctx, R32(R32(cb) + slot), {cb});
}

// a pass of every started engine; callbacks run without g_lock, as titles call the engine in them
void MixPass(PPCContext& ctx, float* out) {
    std::vector<uint32_t> callbacks = PassCallbacks();
    Notify(ctx, callbacks, kOnPassStart);
    {
        std::lock_guard lock(g_lock);
        std::fill(out, out + kPassFrames * kMasterChannels, 0.0f);
        for (auto& [object, e] : g_engines)
            if (e->started && e->master) AddMaster(*e->master, out);
    }
    Notify(ctx, callbacks, kOnPassEnd);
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
