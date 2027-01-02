// Direct3D 9 entry points the title calls, implemented on the host renderer, for the XDK builds with a layout.toml.
// State setters, resource creation and locking stay recompiled: they fill the device's own copy of the GPU registers
// and constants, which the draws read. Draws, clears, resolves and swaps never run the library's bodies.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/app.h"
#include "core/draw_lock.h"
#include "gpu/backend.h"
#include "gpu/capture.h"
#include "gpu/compiler.h"
#include "gpu/recipes.h"
#include "gpu/xenos_format.h"
#include "kernel/memory.h"
#include "xdk/d3d9.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

using namespace kernel;

namespace d3d {

namespace {

constexpr uint32_t kTitleWidth = 1280;
constexpr uint32_t kTitleHeight = 720;

// device fields
XDK_VALUE kDevFetch = XDK_Device_FetchConstants;
XDK_VALUE kDevConsts = XDK_Device_VsConstants;  // vertex 256 float4, then pixel 256
XDK_VALUE kDevBools = XDK_Device_BoolConstants;
XDK_VALUE kDevLoops = XDK_Device_LoopConstants;
XDK_VALUE kDevWriteback = XDK_Device_Writeback;  // CPU pointer: [0] the last fence passed
XDK_VALUE kDevFence = XDK_Device_Fence;          // the next fence, two apart
XDK_VALUE kDevGpuFlags = XDK_Device_GpuFlags;
XDK_VALUE kDevDecl = XDK_Device_VertexDeclaration;
XDK_VALUE kDevIndices = XDK_Device_IndexBuffer;
XDK_VALUE kDevTargets = XDK_Device_RenderTargets;  // 4 surfaces
XDK_VALUE kDevDepth = XDK_Device_DepthStencil;
XDK_VALUE kDevStrides = XDK_Device_StreamStrides;  // a byte per stream, in dwords
// builds whose SetStreamSource leaves the fetch constants to the flush host draws skip: its table, 8 bytes per
// stream {offset, vertex buffer}, and the buffer's CPU address and size (fetch type and endian in the low bits)
XDK_VALUE kDevStreams = XDK_Device_Streams;
XDK_VALUE kVbAddress = XDK_VertexBuffer_Address;
XDK_VALUE kVbSize = XDK_VertexBuffer_Size;
XDK_VALUE kDevPixelShader = XDK_Device_PixelShader;
XDK_VALUE kDevClipPlanes = XDK_Device_ClipPlanes;  // SetClipPlane's copies, 16 bytes each
XDK_VALUE kDevVertexShader = XDK_Device_VertexShader;
// shader objects: the block listing their float literals, and the CPU address the list's data offsets count from
XDK_VALUE kPsLiterals = XDK_PixelShader_Literals;
XDK_VALUE kPsLiteralBase = XDK_PixelShader_LiteralBase;
XDK_VALUE kVsLiterals = XDK_VertexShader_Literals;
XDK_VALUE kVsLiteralBase = XDK_VertexShader_LiteralBase;
bool HasLiterals() {
    return kPsLiterals != xdk::kUnknown && kPsLiteralBase != xdk::kUnknown &&
           kVsLiterals != xdk::kUnknown && kVsLiteralBase != xdk::kUnknown;
}
// shader objects: their copy of the container and their microcode, where known read from the object a draw binds
XDK_VALUE kPsContainer = XDK_PixelShader_Container;
XDK_VALUE kPsCode = XDK_PixelShader_Code;
XDK_VALUE kVsContainer = XDK_VertexShader_Container;
XDK_VALUE kVsCode = XDK_VertexShader_Code;
bool HasShaderObjects() {
    return kPsContainer != xdk::kUnknown && kPsCode != xdk::kUnknown &&
           kVsContainer != xdk::kUnknown && kVsCode != xdk::kUnknown;
}
constexpr uint32_t kLastBankRegs = 8;
// the command ring: write pointer, segment end, limit, base, end, segment size, segment start
XDK_VALUE kDevRingWrite = XDK_Device_RingWrite;
XDK_VALUE kDevRingSegmentEnd = XDK_Device_RingSegmentEnd;
XDK_VALUE kDevRingLimit = XDK_Device_RingLimit;
XDK_VALUE kDevRingBase = XDK_Device_RingBase;
XDK_VALUE kDevRingEnd = XDK_Device_RingEnd;
XDK_VALUE kDevRingSegment = XDK_Device_RingSegment;
XDK_VALUE kDevRingSegmentStart = XDK_Device_RingSegmentStart;
constexpr uint32_t kRingReserve = 0xA0;  // bytes the library keeps free at a segment's end
XDK_VALUE kGpuFlagCpuFences = XDK_Device_GpuFlagCpuFences;  // the library writes its own fences
// predicated tiling, as the library's other code reads it
XDK_VALUE kDevTilingFlags = XDK_Device_TilingFlags;
XDK_VALUE kTilingOn = XDK_Device_TilingOn;
XDK_VALUE kDevTileCount = XDK_Device_TileCount;
XDK_VALUE kDevTileRects = XDK_Device_TileRects;
XDK_VALUE kDevTileRectsAligned = XDK_Device_TileRectsAligned;
XDK_VALUE kTileAlignedStride = XDK_Device_TileRectsAlignedStride;  // 16 the whole rect, 8 its top left
XDK_VALUE kDevTilingTargets = XDK_Device_TilingTargets;
XDK_VALUE kDevTilingExtent = XDK_Device_TilingExtent;

// D3DDevice_ClearF flags, and Resolve's
constexpr uint32_t kClearDepth = 0x10;
constexpr uint32_t kClearStencil = 0x20;
constexpr uint32_t kResolveSourceDepth = 4;
constexpr uint32_t kResolveClearTarget = 0x100;
constexpr uint32_t kResolveClearDepth = 0x200;

constexpr uint32_t kQueryOcclusion = 9;
constexpr uint32_t kHrPending = 1;  // S_FALSE

DrawLock g_lock;
std::unique_ptr<gpu::Backend> g_backend;

// fences pass as the render thread runs past them where the library's waits on one are known
#ifdef SUB_D3D_WaitForGpu
constexpr bool kFencesFollowDraws = true;
#else
constexpr bool kFencesFollowDraws = false;
#endif

// Predicated tiling drawn by the host: every tile is one target, a draw predicated to some tiles is scissored to them
struct Tiling {
    bool on = false;
    std::vector<gpu::Rect> tiles;
    gpu::Rect extent{};  // from 0, 0 to the furthest tile corner
    uint32_t select = 0;  // SetPredication's bits, tile i is 3 << 2i, 0 for every tile
    // addresses resolved one tile at a time, bit i for tile i: each tile's pass reads its own copy
    std::unordered_map<uint32_t, uint32_t> copies;
};
Tiling g_tiling;

void RequireLayout() {
    // names left at 0 are trap stubs, which need no layout
    XDK_REQUIRE("d3d9", XDK_KEY(Device_FetchConstants), XDK_KEY(Device_VsConstants), XDK_KEY(Device_BoolConstants),
                XDK_KEY(Device_LoopConstants), XDK_KEY(Device_Reg2000), XDK_KEY(Device_Reg2080),
                XDK_KEY(Device_Reg2100), XDK_KEY(Device_Reg2180), XDK_KEY(Device_Reg2200), XDK_KEY(Device_Reg2280),
                XDK_KEY(Device_Reg2300), XDK_KEY(Device_Reg2380), XDK_KEY(Device_Writeback), XDK_KEY(Device_Fence),
                XDK_KEY(Device_GpuFlags), XDK_KEY(Device_GpuFlagCpuFences), XDK_KEY(Device_VertexDeclaration),
                XDK_KEY(Device_IndexBuffer), XDK_KEY(Device_RenderTargets), XDK_KEY(Device_DepthStencil),
                XDK_KEY(Device_StreamStrides), XDK_KEY(Device_PixelShader), XDK_KEY(Device_VertexShader),
                XDK_KEY(Device_RingWrite), XDK_KEY(Device_RingSegmentStart), XDK_KEY(Texture_FetchConstant),
                XDK_KEY(VertexDeclaration_Count), XDK_KEY(VertexDeclaration_Elements), XDK_KEY(IndexBuffer_Format),
                XDK_KEY(IndexBuffer_Address), XDK_KEY(Query_Type), XDK_KEY(Shader_Magic), XDK_KEY(Shader_Info),
                XDK_KEY(ShaderInfo_ProgramControl), XDK_KEY(ShaderInfo_ContextMisc), XDK_KEY(ShaderInfo_Interpolators),
                XDK_KEY(PixelInfo_Inputs), XDK_KEY(VertexInfo_Skip), XDK_KEY(VertexInfo_ElementCount),
                XDK_KEY(VertexInfo_Elements));
    // the microcode: placed by the info block, or the whole physical block
    if (XDK_ShaderInfo_Code != xdk::kUnknown) {
        XDK_REQUIRE("d3d9", XDK_KEY(ShaderInfo_CodeSize));
    } else {
        XDK_REQUIRE("d3d9", XDK_KEY(Shader_CodeSize));
    }
    // one ring with a base, or segments allocated as needed
    if (kDevRingBase != xdk::kUnknown) {
        XDK_REQUIRE("d3d9", XDK_KEY(Device_RingSegment), XDK_KEY(Device_RingSegmentEnd), XDK_KEY(Device_RingLimit));
    }
#if HAS_D3DDevice_BeginTiling
    XDK_REQUIRE("d3d9", XDK_KEY(Device_TilingFlags), XDK_KEY(Device_TilingOn), XDK_KEY(Device_TileCount),
                XDK_KEY(Device_TileRects), XDK_KEY(Device_TileRectsAligned),
                XDK_KEY(Device_TileRectsAlignedStride), XDK_KEY(Device_TilingTargets), XDK_KEY(Device_TilingExtent));
#endif
#if HAS_D3D_InterruptHandler
    // a block the vertical blank updates, or a queue of flips
    if (XDK_Device_FlipQueue != xdk::kUnknown) {
        XDK_REQUIRE("d3d9", XDK_KEY(Device_VblankCallback), XDK_KEY(Device_VblankCount), XDK_KEY(Device_Swaps),
                    XDK_KEY(Device_VblankLock));
    } else {
        XDK_REQUIRE("d3d9", XDK_KEY(Device_Vblank));
    }
#endif
#if HAS_D3D_CreateHardwareThreads
    XDK_REQUIRE("d3d9", XDK_KEY(Device_CreateFlags), XDK_KEY(Device_NoHardwareThreads));
#endif
#if HAS_D3DDevice_BeginVertices || HAS_D3DDevice_BeginIndexedVertices
    XDK_REQUIRE("d3d9", XDK_KEY(Device_VerticesEnd));
#endif
#if HAS_D3DDevice_GpuLoadShaderConstantF4 || HAS_D3DDevice_GpuBeginShaderConstantF4
    XDK_REQUIRE("d3d9", XDK_KEY(Device_ConstantsDirty));
#endif
#if HAS_D3DDevice_InsertAsyncCommandBufferCall
    XDK_REQUIRE("d3d9", XDK_KEY(AsyncCall_State));
#endif
#if HAS_D3DDevice_AsyncResourceLock && HAS_D3DDevice_AsyncResourceUnlock
    XDK_REQUIRE("d3d9", XDK_KEY(Device_ResourceLocks));
#endif
#if HAS_D3DDevice_QueryBufferSpace
    XDK_REQUIRE("d3d9", XDK_KEY(Device_TilingFlags), XDK_KEY(Device_TilingOn), XDK_KEY(Device_RingBase),
                XDK_KEY(Device_RingEnd));
#endif
}

// red, green and blue, 256 entries each
constexpr uint32_t kRampEntries = 3 * 256;

// a ramp value as the console sends it to an HD set: the library's conversion (3215 825DCCD8) reads it as sRGB and
// encodes it as BT.709, VdGetCurrentDisplayGamma's type 2
uint16_t DisplayCurve(uint16_t v) {
    float x = float(v >> 6) / 1023.0f;
    float linear = x > 0.04045f ? std::pow((x + 0.055f) / 1.055f, 2.4f) : x / 12.92f;
    float tv = linear >= 0.018f ? 1.099f * std::pow(linear, 0.45f) - 0.099f : 4.5f * linear;
    int q = std::clamp(int(tv * 1023.0f + 0.5f), 0, 1023);
    // the display's lookup is 10 bit, 1023 is white
    return uint16_t(q * 0xFFFF / 0x3FF);
}

std::array<uint16_t, kRampEntries> g_ramp;  // as the title set it

void SendRamp(gpu::Backend* backend, std::array<uint16_t, kRampEntries> ramp) {
    g_ramp = ramp;
    for (uint16_t& v : ramp) v = DisplayCurve(v);
    backend->SetGamma(ramp.data());
}

gpu::Backend* Backend() {
    if (g_backend) return g_backend.get();
    RequireLayout();
    g_backend = gpu::Threaded(app::Get().renderer);
    if (!g_backend->Init(kTitleWidth, kTitleHeight)) gpu::NoRenderer();
    // device creation (3215 825E2370) loads an identity ramp until the title sets its own
    std::array<uint16_t, kRampEntries> identity;
    for (uint32_t i = 0; i < kRampEntries; i++) identity[i] = uint16_t((i % 256 * 0x3FF / 0xFF) << 6);
    SendRamp(g_backend.get(), identity);
    return g_backend.get();
}

// Shaders

// a container's semantic: usage index bits 0 to 3, usage 4 to 7, register 8 to 11
uint32_t Semantic(uint32_t v) { return v & 0xFF; }
uint32_t SemanticReg(uint32_t v) { return v >> 8 & 0xF; }

// a container's first word: the library wrote a declaration into the vertex shader's fetches (D3DVertexShader_Bind)
constexpr uint32_t kShaderBound = 0x40;

struct ShaderEntry {
    gpu::Shader* shader = nullptr;
    std::vector<uint32_t> elements;  // vertex: per fetch, address 0 to 11, usage 12 to 15, usage index 16 to 19
    std::vector<uint32_t> outputs;   // vertex exports or pixel inputs, as Semantic and SemanticReg read them
    int8_t vpos = -1;                // pixel: the register given VPOS
    uint32_t serial = 0;             // tells apart entries made at the same object
    uint32_t code = 0;               // the object's microcode it was read from
    bool bound = false;              // vertex: its fetches read as written, whatever declaration is set
    // vertex: the pixel shader last linked with it, by serial, and the link
    uint32_t linked_serial = UINT32_MAX;
    gpu::ShaderOptions link;
    // vertex: the declaration last matched to its fetches, its count and element bytes, per fetch its element or -1
    uint32_t decl = 0;
    std::vector<uint8_t> decl_bytes;
    std::vector<int32_t> decl_elements;
};
// g_shaders and their entries; taken after g_lock, never before it
std::mutex g_shader_lock;
std::unordered_map<uint32_t, ShaderEntry> g_shaders;  // by the library's shader object
std::atomic<uint32_t> g_shader_serial = 0;            // the last entry's

std::vector<uint32_t> ReadWords(uint32_t at, uint32_t n) {
    std::vector<uint32_t> v(n);
    for (uint32_t i = 0; i < n; i++) v[i] = R32(at + i * 4);
    return v;
}

// a shader container's microcode: a virtual block (header, constant table, info) then the physical block holding it,
// or that block at object_code where a shader object keeps it; the info's code offset counts from the block either way
bool ReadCode(uint32_t c, uint32_t object_code, std::vector<uint32_t>& code) {
    constexpr uint32_t kMaxBytes = 0x100000;
    uint32_t virtual_size = R32(c + 4);
    if (R32(c) >> 8 != XDK_Shader_Magic || virtual_size > kMaxBytes) return false;
    uint32_t info = c + R32(c + XDK_Shader_Info);
    uint32_t code_at = object_code ? object_code : c + virtual_size;
    uint32_t code_bytes = 0;
    if (XDK_ShaderInfo_Code != xdk::kUnknown) {
        code_at += R32(info + XDK_ShaderInfo_Code);
        code_bytes = R32(info + XDK_ShaderInfo_CodeSize);
    } else {
        code_bytes = R32(c + XDK_Shader_CodeSize);
    }
    if (code_bytes > kMaxBytes) return false;
    code = ReadWords(code_at, code_bytes / 4);
    return true;
}

bool ReadContainer(uint32_t c, uint32_t object_code, bool vertex, ShaderEntry& e) {
    std::vector<uint32_t> code;
    if (!ReadCode(c, object_code, code)) return false;
    uint32_t info = c + R32(c + XDK_Shader_Info);
    if (vertex) {
        uint32_t elements = info + XDK_VertexInfo_Elements + R32(info + XDK_VertexInfo_Skip) * 4;
        uint32_t count = std::min<uint32_t>(R32(info + XDK_VertexInfo_ElementCount), 64);
        // the exports follow the elements, counted in their own field or the interpolator word
        uint32_t outputs = 0;
        if (XDK_VertexInfo_OutputCount != xdk::kUnknown) {
            outputs = R32(info + XDK_VertexInfo_OutputCount);
        } else {
            outputs = R32(info + XDK_ShaderInfo_Interpolators) >> 5 & 31;
        }
        e.elements = ReadWords(elements, count);
        e.outputs = ReadWords(elements + count * 4, std::min<uint32_t>(outputs, 16));
    } else {
        uint32_t count = R32(info + XDK_ShaderInfo_Interpolators) >> 5 & 31;
        e.outputs = ReadWords(info + XDK_PixelInfo_Inputs, std::min<uint32_t>(count, 16));
        // SQ_PROGRAM_CNTL param_gen, the register from SQ_CONTEXT_MISC
        if (R32(info + XDK_ShaderInfo_ProgramControl) >> 18 & 1) {
            e.vpos = int8_t(R32(info + XDK_ShaderInfo_ContextMisc) >> 8 & 0xFF);
        }
    }
    e.shader = Backend()->CreateShader(vertex ? gpu::ShaderStage::Vertex : gpu::ShaderStage::Pixel, code.data(),
                                       code.size());
    return true;
}

void CreateShader(uint32_t container, uint32_t object, bool vertex) {
    std::vector<uint32_t> code;
    if (*gpu::kPipelines && ReadCode(container, 0, code)) gpu::BuildListed(std::move(code));
    // read from the object at its first draw instead
    if (HasShaderObjects()) return;
    if (!object) return;
    std::lock_guard lock(g_lock);
    std::lock_guard shader_lock(g_shader_lock);
    ShaderEntry e;
    e.serial = ++g_shader_serial;
    if (!ReadContainer(container, 0, vertex, e)) {
        LOGR("d3d: %s shader container %08X not understood", vertex ? "vertex" : "pixel", container);
        return;
    }
    g_shaders[object] = std::move(e);
}

bool BoundShader(uint32_t object, bool vertex) { return vertex && R32(object + kVsContainer) & kShaderBound; }

// the object still holds what the entry was read from
bool SameObject(const ShaderEntry& e, uint32_t object, bool vertex) {
    return e.code == R32(object + (vertex ? kVsCode : kPsCode)) && e.bound == BoundShader(object, vertex);
}

// a bound shader's fetches as compiled, which its object keeps for the next binding
void FindFileCode(uint32_t object, ShaderEntry& e) {
    constexpr uint32_t kKeepsFetches = 0x368;  // the container's place in the objects that keep them
    constexpr uint32_t kFetches = 0x44;
    constexpr size_t kMostFetches = 32;
    if (kVsContainer != kKeepsFetches || e.elements.size() > kMostFetches) return;
    gpu::FindFileCode(*e.shader, e.elements, ReadWords(object + kFetches, uint32_t(e.elements.size() * 3)));
}

// a shader object however the title made it
void ReadObject(uint32_t object, bool vertex) {
    ShaderEntry e;
    e.serial = ++g_shader_serial;
    e.code = R32(object + (vertex ? kVsCode : kPsCode));
    e.bound = BoundShader(object, vertex);
    uint32_t container = object + (vertex ? kVsContainer : kPsContainer);
    if (!ReadContainer(container, e.code, vertex, e)) {
        LOGR("d3d: %s shader object %08X not understood", vertex ? "vertex" : "pixel", object);
    } else if (e.bound) {
        FindFileCode(object, e);
    }
    g_shaders[object] = std::move(e);
}

// a drawing thread's own copy, so threads recording side by side neither wait on a lock nor undo each other's links
struct KeptShader {
    ShaderEntry entry;
    uint32_t serial = UINT32_MAX;  // g_shader_serial when last looked up
};

// under g_shader_lock; false for an object not read yet
bool CopyShader(uint32_t object, bool vertex, KeptShader& k) {
    auto it = g_shaders.find(object);
    bool found = it != g_shaders.end();
    if (HasShaderObjects() && !(found && SameObject(it->second, object, vertex))) return false;
    k.serial = g_shader_serial;
    if (!found) {
        k.entry = {};
    } else if (it->second.serial != k.entry.serial) {
        k.entry = it->second;
    }
    return true;
}

// the calling thread's copy, looked up again once a shader was made or the object holds other microcode
ShaderEntry* FindShader(uint32_t object, bool vertex) {
    thread_local std::unordered_map<uint32_t, KeptShader> kept;
    if (!object) return nullptr;
    KeptShader& k = kept[object];
    bool same = k.serial == g_shader_serial.load(std::memory_order_acquire) &&
                (!HasShaderObjects() || SameObject(k.entry, object, vertex));
    if (!same) {
        std::unique_lock shader_lock(g_shader_lock);
        if (!CopyShader(object, vertex, k)) {
            // a shader read the first time is made on the renderer, which is g_lock's
            shader_lock.unlock();
            std::lock_guard lock(g_lock);
            shader_lock.lock();
            if (!CopyShader(object, vertex, k)) {
                ReadObject(object, vertex);
                CopyShader(object, vertex, k);
            }
        }
    }
    return k.entry.shader ? &k.entry : nullptr;
}

// D3D links the pair as the library's linker does (827448F8): both lists sorted by semantic, each pixel input takes
// the first vertex export at or past its semantic, whether equal or not; the rest go to registers nothing reads
void Link(const ShaderEntry& vs, const ShaderEntry* ps, gpu::ShaderOptions& link) {
    bool taken[16] = {};
    bool linked[16] = {};
    link = {};
    if (!ps) return;
    size_t next = 0;
    for (uint32_t in : ps->outputs) {
        while (next < vs.outputs.size() && Semantic(vs.outputs[next]) < Semantic(in)) next++;
        if (next == vs.outputs.size()) break;
        uint32_t out = vs.outputs[next++];
        link.export_map[SemanticReg(out)] = uint8_t(SemanticReg(in));
        linked[SemanticReg(out)] = true;
        taken[SemanticReg(in)] = true;
    }
    uint32_t spare = 15;
    for (uint32_t i = 0; i < 16; i++) {
        if (linked[i] || !taken[i]) continue;
        while (spare > 0 && taken[spare]) spare--;
        link.export_map[i] = uint8_t(spare);
        taken[spare] = true;
    }
    link.vpos_reg = ps->vpos;
}

// the link is made again only when the vertex shader meets another pixel shader
void LinkPair(ShaderEntry& vs, const ShaderEntry* ps, gpu::ShaderOptions& link) {
    uint32_t serial = ps ? ps->serial : 0;
    if (vs.linked_serial != serial) {
        Link(vs, ps, vs.link);
        vs.linked_serial = serial;
    }
    link = vs.link;
}

// Draw state

gpu::Rect ReadRect(uint32_t va) {
    return {int32_t(R32(va)), int32_t(R32(va + 4)), int32_t(R32(va + 8)), int32_t(R32(va + 12))};
}

gpu::Rect Union(const gpu::Rect& a, const gpu::Rect& b) {
    return {std::min(a.x1, b.x1), std::min(a.y1, b.y1), std::max(a.x2, b.x2), std::max(a.y2, b.y2)};
}

// the area of the tiles a predicated draw is for, empty when it is for all of them
gpu::Rect SelectedTiles() {
    gpu::Rect area{};
    bool any = false;
    for (size_t i = 0; i < g_tiling.tiles.size(); i++) {
        if (!(g_tiling.select >> (2 * i) & 3)) continue;
        area = any ? Union(area, g_tiling.tiles[i]) : g_tiling.tiles[i];
        any = true;
    }
    if (!g_tiling.select || !any) return {};
    bool whole = area.x1 <= 0 && area.y1 <= 0 && area.x2 >= g_tiling.extent.x2 && area.y2 >= g_tiling.extent.y2;
    return whole ? gpu::Rect{} : area;
}

// Tile copies: a resolve of exactly one tile runs in that tile's pass on the console, so the draws after it in each
// pass read that tile's copy. The host draws every tile at once, so it keeps a copy per tile and draws each tile apart.
constexpr uint32_t kTileCopyShift = 29;  // above the 512 MB of physical memory, where no guest texture is
constexpr size_t kMaxTileCopies = 7;

uint32_t TileCopyBase(uint32_t base, uint32_t tile) { return base | (tile + 1) << kTileCopyShift; }

bool SameRect(const gpu::Rect& a, const gpu::Rect& b) {
    return a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 && a.y2 == b.y2;
}

// the tile a resolve's rect is, -1 when it is none or tiling is off
int TileOf(const gpu::Rect& rect) {
    size_t count = g_tiling.on ? g_tiling.tiles.size() : 0;
    if (count < 2 || count > kMaxTileCopies) return -1;
    for (size_t i = 0; i < count; i++)
        if (SameRect(rect, g_tiling.tiles[i])) return int(i);
    return -1;
}

// a format the renderers keep resolves of, so a tile copy's address is never read from guest memory
bool HeldOnHost(uint32_t format) {
    const xenos::FormatInfo& fi = xenos::Info(xenos::TexFormat(format));
    return fi.block == 1 && fi.convert != xenos::Convert::Unsupported;
}

// raw is s's registers as the guest held them when last read here, guest order; blocks still the same are not read
// again. Null reads every one. Tiling is g_lock's; a recorded draw takes it when it runs
void ReadRegisters(uint32_t dev, gpu::State& s, uint32_t* raw = nullptr, bool tiling = true) {
    constexpr uint32_t kBankRegs = 0x80;
    // the register shadow, a bank per 0x80 registers from 0x2000
    const uint32_t kDevBanks[] = {XDK_Device_Reg2000, XDK_Device_Reg2080, XDK_Device_Reg2100, XDK_Device_Reg2180,
                                  XDK_Device_Reg2200, XDK_Device_Reg2280, XDK_Device_Reg2300, XDK_Device_Reg2380};
    const uint32_t kBanks = uint32_t(std::size(kDevBanks));
    constexpr uint32_t kBlockRegs = 8;  // a bit of State::kept_regs
    for (uint32_t w = 0; w < 2; w++) s.kept_regs[w] = s.changed_regs[w] = 0;
    for (uint32_t b = 0; b < kBanks; b++) {
        uint32_t count = b + 1 < kBanks ? (kDevBanks[b + 1] - kDevBanks[b]) / 4 : kLastBankRegs;
        count = std::min(count, kBankRegs);
        for (uint32_t i = 0; i < count; i += kBlockRegs) {
            uint32_t at = b * kBankRegs + i;
            uint64_t bit = 1ull << (at / kBlockRegs % 64);
            uint32_t word = at / kBlockRegs / 64;
            s.kept_regs[word] |= bit;
            const void* guest = HostPtr(dev + kDevBanks[b] + i * 4);
            // whole blocks compared, past a bank's end too, so the compare stays inline
            if (raw) {
                if (std::memcmp(raw + at, guest, kBlockRegs * 4) == 0) continue;
                std::memcpy(raw + at, guest, kBlockRegs * 4);
            }
            s.changed_regs[word] |= bit;
            uint32_t regs = std::min(kBlockRegs, count - i);
            for (uint32_t k = 0; k < regs; k++) s.regs[at + k] = R32(dev + kDevBanks[b] + (i + k) * 4);
        }
    }
    if (!tiling) return;
    s.tiled_width = g_tiling.on ? uint32_t(g_tiling.extent.x2) : 0;
    s.tiled_height = g_tiling.on ? uint32_t(g_tiling.extent.y2) : 0;
    s.predicated = g_tiling.on ? SelectedTiles() : gpu::Rect{};
    if (kDevClipPlanes != xdk::kUnknown) {
        for (uint32_t i = 0; i < 6; i++) {
            for (uint32_t k = 0; k < 4; k++) s.clip_planes[i][k] = GF(dev + kDevClipPlanes + (i * 4 + k) * 4);
        }
    }
}

// the declaration element a fetch reads: usage and usage index as the shader container names them
struct DeclElement {
    uint32_t stream;
    uint32_t offset;
    uint32_t type;  // format 0 to 5, x/y z/w swap 6 (7 clear), signed 8, integer 9, component selects from 10
};

constexpr uint32_t kElementBytes = 12;

uint32_t ElementCount(uint32_t decl) { return std::min<uint32_t>(R32(decl + XDK_VertexDeclaration_Count), 64); }

DeclElement ReadElement(uint32_t decl, uint32_t i) {
    uint32_t el = decl + XDK_VertexDeclaration_Elements + i * kElementBytes;
    return {R16(el), R16(el + 2), R32(el + 4)};
}

// the element with this usage and usage index, -1 for none
int32_t FindElement(uint32_t decl, uint32_t usage, uint32_t index) {
    uint32_t count = ElementCount(decl);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t el = decl + XDK_VertexDeclaration_Elements + i * kElementBytes;
        if (R8(el + 9) == usage && R8(el + 10) == index) return int32_t(i);
    }
    return -1;
}

// the declaration's bytes are the ones last matched to the vertex shader
bool SameDecl(const ShaderEntry& vs, uint32_t decl) {
    if (vs.decl != decl || vs.decl_bytes.size() < 4) return false;
    const void* count = HostPtr(decl + XDK_VertexDeclaration_Count);
    const void* elements = HostPtr(decl + XDK_VertexDeclaration_Elements);
    return std::memcmp(vs.decl_bytes.data(), count, 4) == 0 &&
           std::memcmp(vs.decl_bytes.data() + 4, elements, vs.decl_bytes.size() - 4) == 0;
}

// each fetch of the vertex shader to the declaration's element for its semantic
void MatchDecl(ShaderEntry& vs, const gpu::ShaderInfo& info, uint32_t decl) {
    uint32_t count = ElementCount(decl);
    vs.decl = decl;
    vs.decl_bytes.resize(4 + count * kElementBytes);
    std::memcpy(vs.decl_bytes.data(), HostPtr(decl + XDK_VertexDeclaration_Count), 4);
    std::memcpy(vs.decl_bytes.data() + 4, HostPtr(decl + XDK_VertexDeclaration_Elements), count * kElementBytes);
    vs.decl_elements.assign(info.fetches.size(), -1);
    for (size_t k = 0; k < info.fetches.size(); k++) {
        auto el = std::find_if(vs.elements.begin(), vs.elements.end(),
                               [&](uint32_t e) { return (e & 0xFFF) == info.fetches[k].address; });
        if (el != vs.elements.end()) vs.decl_elements[k] = FindElement(decl, *el >> 12 & 0xF, *el >> 16 & 0xF);
    }
}

gpu::VertexFetchConstant FetchFromElement(const DeclElement& el, uint32_t stride) {
    gpu::VertexFetchConstant f{};
    f.address = el.offset;
    f.stride = stride;
    f.format = el.type & 0x3F;
    if (el.type >> 8 & 1) f.format |= gpu::kFetchSigned;
    if (el.type >> 9 & 1) f.format |= gpu::kFetchInteger;
    bool swap = (el.type & 0xC0) == 0x40;
    for (uint32_t k = 0; k < 4; k++) {
        uint32_t c = el.type >> (10 + 3 * k) & 7;
        if (swap && c < 4) c ^= 1;
        f.swizzle |= c << (3 * k);
    }
    return f;
}

// fetch constant addresses are physical
const uint8_t* GpuBytes(uint32_t pa) { return static_cast<const uint8_t*>(HostPtr(mem::VirtualFromPhysical(pa))); }

// a stream's bytes from its vertex fetch constant, stream n in slot 95 - n; false without one
bool FetchStream(uint32_t dev, uint32_t stream, gpu::StreamFetch& sf) {
    constexpr uint32_t kSlots = 96;
    uint32_t slot = kSlots - 1 - std::min<uint32_t>(stream, kSlots - 1);
    uint32_t d0 = R32(dev + kDevFetch + slot * 8);
    uint32_t d1 = R32(dev + kDevFetch + slot * 8 + 4);
    sf.data = GpuBytes(d0 & ~3u);
    sf.endian = d1 & 3;
    sf.size = (d1 >> 2 & 0xFFFFFF) * 4;
    return true;
}

// a stream's bytes from SetStreamSource's table; false when no buffer is set
bool TableStream(uint32_t dev, uint32_t stream, gpu::StreamFetch& sf) {
    uint32_t source = dev + kDevStreams + stream * 8;
    uint32_t vb = R32(source + 4);
    if (!vb) return false;
    uint32_t offset = R32(source);
    uint32_t size = R32(vb + kVbSize) - offset;
    sf.data = static_cast<const uint8_t*>(HostPtr((R32(vb + kVbAddress) & ~3u) + offset));
    sf.endian = size & 3;
    sf.size = (size >> 2 & 0xFFFFFF) * 4;
    return true;
}

// a fetch no declaration element names, or a bound shader's, reads as its instruction says, from the fetch constant
// it names, as the GPU does; up_data stands in for that constant
void InstructionStream(uint32_t dev, const gpu::VertexFetch& vf, uint32_t up_data, uint32_t up_bytes, bool up,
                       gpu::StreamFetch& sf) {
    constexpr uint32_t kIdentitySwizzle = 0x688;  // x y z w
    sf.fetch = {vf.offset, vf.stride, vf.format, kIdentitySwizzle};
    if (up) {
        sf.data = static_cast<const uint8_t*>(HostPtr(up_data));
        sf.size = up_bytes;
        sf.endian = 2;  // 8 in 32, as the library's fetch constant for user pointer data
        return;
    }
    uint32_t d0 = R32(dev + kDevFetch + vf.fetch * 8);
    uint32_t d1 = R32(dev + kDevFetch + vf.fetch * 8 + 4);
    sf.data = GpuBytes(d0 & ~3u);
    sf.endian = d1 & 3;
    sf.size = (d1 >> 2 & 0xFFFFFF) * 4;
}

// where each fetch of the vertex shader reads: the declaration's element for its semantic, from that element's
// stream; up_data and up_stride stand in for stream 0 in DrawVerticesUP and DrawIndexedVerticesUP
void Streams(uint32_t dev, ShaderEntry& vs, uint32_t up_data, uint32_t up_bytes, uint32_t up_stride,
             std::vector<gpu::StreamFetch>& out) {
    auto bytes = [](uint32_t address) { return static_cast<const uint8_t*>(HostPtr(address)); };
    const gpu::ShaderInfo& info = g_backend->Info(vs.shader);
    uint32_t decl = vs.bound ? 0 : R32(dev + kDevDecl);
    if (decl && !SameDecl(vs, decl)) MatchDecl(vs, info, decl);
    out.assign(info.fetches.size(), {});
    for (size_t k = 0; k < info.fetches.size(); k++) {
        gpu::StreamFetch& sf = out[k];
        sf.fetch.swizzle = 0x688;  // x y z w: no element reads 0, 0, 0, 1
        int32_t element = decl ? vs.decl_elements[k] : -1;
        if (element < 0) {
            InstructionStream(dev, info.fetches[k], up_data, up_bytes, up_stride != 0, sf);
            continue;
        }
        DeclElement de = ReadElement(decl, uint32_t(element));
        if (up_stride) {
            sf.data = bytes(up_data);
            sf.size = up_bytes;
            sf.endian = 2;  // 8 in 32, as the library's fetch constant for user pointer data
            sf.fetch = FetchFromElement(de, up_stride);
            continue;
        }
        bool found = kDevStreams != xdk::kUnknown ? TableStream(dev, de.stream, sf) : FetchStream(dev, de.stream, sf);
        if (!found) continue;
        sf.fetch = FetchFromElement(de, R8(dev + kDevStrides + de.stream) * 4);
    }
}

// the float components of a vertex format, 0 for the others
uint32_t FloatsOf(uint32_t format) {
    switch (xenos::TexFormat(format & 0x3F)) {
        case xenos::TexFormat::k_32_FLOAT: return 1;
        case xenos::TexFormat::k_32_32_FLOAT: return 2;
        case xenos::TexFormat::k_32_32_32_FLOAT: return 3;
        case xenos::TexFormat::k_32_32_32_32_FLOAT: return 4;
        default: return 0;
    }
}

// the corner of a rectangle across from a, whose neighbours are b and c
void FourthCorner(const gpu::StreamFetch& sf, const uint8_t* a, const uint8_t* b, const uint8_t* c, uint8_t* out) {
    std::memcpy(out, c, sf.fetch.stride);
    bool swap = sf.endian == 2;
    auto read = [&](const uint8_t* from) {
        uint32_t v;
        std::memcpy(&v, from + sf.fetch.address, 4);
        return std::bit_cast<float>(swap ? __builtin_bswap32(v) : v);
    };
    for (uint32_t i = 0; i < FloatsOf(sf.fetch.format); i++) {
        uint32_t at = i * 4;
        uint32_t v = std::bit_cast<uint32_t>(read(b + at) + read(c + at) - read(a + at));
        v = swap ? __builtin_bswap32(v) : v;
        std::memcpy(out + sf.fetch.address + at, &v, 4);
    }
}

// a rect list gives three corners of each rectangle and the GPU finds the fourth: made quads in vertices
void RectsToQuads(gpu::DrawArgs& a, std::vector<gpu::StreamFetch>& streams, std::vector<uint8_t>& vertices) {
    if (a.prim != gpu::kPrimRectList || a.indices) return;
    uint32_t rects = a.count / 3;
    size_t total = 0;
    for (const gpu::StreamFetch& sf : streams) total += size_t(rects) * 4 * sf.fetch.stride;
    std::vector<uint8_t> quads(total);
    uint8_t* to = quads.data();
    for (gpu::StreamFetch& sf : streams) {
        uint32_t stride = sf.fetch.stride;
        if (!sf.data || !stride) continue;
        uint8_t* first = to;
        for (uint32_t i = 0; i < rects; i++, to += 4 * stride) {
            uint64_t at = uint64_t(a.start + i * 3) * stride;
            if (at < sf.first || at + 3 * stride > sf.size) continue;
            const uint8_t* from = sf.data + (at - sf.first);
            std::memcpy(to, from, 2 * stride);
            FourthCorner(sf, from, from + stride, from + 2 * stride, to + 2 * stride);
            std::memcpy(to + 3 * stride, from + 2 * stride, stride);
        }
        sf.data = first;
        sf.first = 0;
        sf.size = uint32_t(to - first);
    }
    vertices = std::move(quads);
    a.prim = gpu::kPrimQuadList;
    a.start = 0;
    a.count = rects * 4;
    a.fenced = false;
    a.both_faces = true;
}

// Tessellated draws: the GPU cuts each triangle into smaller ones and hands the vertex shader the triangle's three
// indices with the weights of the place in it. Here the host's indices name the triangle and the place, and the shader
// finds the title's indices through its last fetch.
using Indices = std::vector<uint32_t>;

struct KeptCorners {
    std::shared_ptr<const Indices> corners;  // three indices a triangle
    uint64_t used = 0;                       // the last frame that drew them
};
std::mutex g_corners_lock;
std::unordered_map<uint64_t, KeptCorners> g_corners;  // by what the title drew, under g_corners_lock
uint64_t g_corners_frame = 0;                         // under g_corners_lock

constexpr uint32_t kMaxSegments = 16;
constexpr uint32_t kMaxPatches = 1u << (32 - gpu::kPatchShift);

// a draw's indices in host order, its base vertex added; a strip cut as UINT32_MAX
[[maybe_unused]] Indices ReadIndices(const gpu::DrawArgs& d) {
    Indices out(d.count);
    for (uint32_t i = 0; i < d.count; i++) {
        uint32_t v = d.start + i;
        uint32_t cut = UINT32_MAX;
        if (d.indices && d.index32) {
            std::memcpy(&v, d.indices + i * 4, 4);
            v = d.index_endian ? __builtin_bswap32(v) : v;
        } else if (d.indices) {
            uint16_t half;
            std::memcpy(&half, d.indices + i * 2, 2);
            v = d.index_endian ? __builtin_bswap16(half) : half;
            cut = UINT16_MAX;
        }
        out[i] = d.indices && v == cut ? UINT32_MAX : v + uint32_t(d.base_vertex);
    }
    return out;
}

// the corners of each triangle of a list, strip or fan
[[maybe_unused]] Indices CornersOf(uint32_t prim, const Indices& index) {
    Indices out;
    bool list = prim == gpu::kPrimTriangleList;
    bool fan = prim == gpu::kPrimTriangleFan;
    size_t first = 0;  // of the strip running
    for (size_t i = 0; i + 2 < index.size(); i += list ? 3 : 1) {
        uint32_t a = index[fan ? 0 : i];
        uint32_t b = index[i + 1];
        uint32_t c = index[i + 2];
        if (c == UINT32_MAX) first = i + 3;
        if (a == UINT32_MAX || b == UINT32_MAX || c == UINT32_MAX) continue;
        // every other triangle of a strip winds the other way
        if (!list && !fan && ((i - first) & 1)) std::swap(a, b);
        out.insert(out.end(), {a, b, c});
    }
    return out;
}

// the draw's corners, kept while the title draws the same indices
[[maybe_unused]] std::shared_ptr<const Indices> KeepCorners(const gpu::DrawArgs& d) {
    const uint32_t draw[] = {d.prim, d.count, d.start, uint32_t(d.base_vertex), d.index32};
    uint64_t key = gpu::Hash64(draw, sizeof(draw));
    if (d.indices) key = gpu::Hash64(d.indices, size_t(d.count) * (d.index32 ? 4 : 2), key);
    std::lock_guard lock(g_corners_lock);
    KeptCorners& kept = g_corners[key];
    if (!kept.corners) kept.corners = std::make_shared<const Indices>(CornersOf(d.prim, ReadIndices(d)));
    kept.used = g_corners_frame;
    return kept.corners;
}

// each frame: corners no draw used for a while go, those a command buffer holds with it
void DropCorners() {
    constexpr uint64_t kKeptFrames = 300;  // far past the frames the render thread may be behind
    std::lock_guard lock(g_corners_lock);
    g_corners_frame++;
    if (g_corners_frame % kKeptFrames) return;
    std::erase_if(g_corners, [](const auto& e) { return g_corners_frame - e.second.used > kKeptFrames; });
}

// the indices of count triangles cut into segments a side, the same for every draw, so never freed
[[maybe_unused]] const Indices& PatchIndices(uint32_t segments, uint32_t count) {
    static std::mutex lock;
    static std::deque<Indices> kept[kMaxSegments + 1];
    std::lock_guard guard(lock);
    std::deque<Indices>& lists = kept[segments];
    size_t per_patch = size_t(segments) * segments * 3;
    if (!lists.empty() && lists.back().size() >= count * per_patch) return lists.back();
    uint32_t patches = lists.empty() ? count : std::max(count, uint32_t(lists.back().size() / per_patch) * 2);
    patches = std::min(patches, kMaxPatches);
    Indices& out = lists.emplace_back();
    out.reserve(patches * per_patch);
    for (uint32_t p = 0; p < patches; p++) {
        auto place = [p](uint32_t second, uint32_t third) {
            return p << gpu::kPatchShift | third << gpu::kPatchStepBits | second;
        };
        for (uint32_t t = 0; t < segments; t++) {
            for (uint32_t s = 0; s + t < segments; s++) {
                out.insert(out.end(), {place(s, t), place(s + 1, t), place(s, t + 1)});
                if (s + t + 1 == segments) continue;
                out.insert(out.end(), {place(s + 1, t), place(s + 1, t + 1), place(s, t + 1)});
            }
        }
    }
    return out;
}

// the sides' cuts from the tessellation registers, 0 for a mode the host does not draw. The level is how many cuts a
// side has; between two whole ones the console slides new vertices in, here the nearest is drawn
[[maybe_unused]] uint32_t SegmentsOf(uint32_t dev) {
    constexpr uint32_t kHosCntl = 0x2285 - 0x2280;  // bits 0 to 1: discrete, continuous, adaptive
    constexpr uint32_t kMaxLevel = 0x2286 - 0x2280;
    constexpr uint32_t kAdaptive = 2;
    uint32_t registers = dev + XDK_Device_Reg2280;
    if ((R32(registers + kHosCntl * 4) & 3) >= kAdaptive) return 0;
    float level = std::clamp(GF(registers + kMaxLevel * 4), 0.0f, float(kMaxSegments - 1));
    return uint32_t(level + 0.5f) + 1;
}

// the float constants a shader's compiler fixed, which the library has the GPU load from the shader's data as the
// draw binds it: written over the device's constants, as the GPU's are
void LoadLiterals(uint32_t dev, uint32_t shader, uint32_t block_at, uint32_t base_at) {
    constexpr uint32_t kListAt = 0x14;  // block: offset of the list
    constexpr uint32_t kEntryBytes = 8;
    constexpr uint32_t kConstDwords = 512 * 4;
    if (!shader) return;
    uint32_t block = shader + block_at;
    uint32_t offset = R32(block + kListAt);
    if (!offset) return;
    uint32_t list = block + offset;
    uint32_t entries = list + XDK_LiteralList_Entries;
    uint32_t end = entries + R32(list + XDK_LiteralList_Bytes);
    uint32_t base = R32(shader + base_at);
    // first constant, dwords, data offset; no dwords ends the list
    for (uint32_t e = entries; e + kEntryBytes <= end; e += kEntryBytes) {
        uint32_t first = R16(e);
        uint32_t dwords = R16(e + 2);
        if (!dwords || first * 4 + dwords > kConstDwords) break;
        std::memcpy(HostPtr(dev + kDevConsts + first * 16), HostPtr(base + R32(e + 4)), dwords * 4);
    }
}

// Constants the GPU loads from the title's memory as it runs the draws after the load. The title marks their
// registers clean in the device's dirty bits; one it sets afterwards is dirty again and the device's copy wins.
XDK_VALUE kDevConstDirty = XDK_Device_ConstantsDirty;  // vertex then pixel, a bit per 4 registers, top first
constexpr uint32_t kStageRegs = 256;
constexpr uint32_t kRegBytes = 16;

struct GpuLoad {
    uint32_t first = 0;  // register, vertex 0 to 255 then pixel
    uint32_t count = 0;
    uint32_t address = 0;
    uint32_t predicate = 0;  // the runs it is for, 0 for all
    std::shared_ptr<const uint32_t> room;  // the host's memory at address, freed with the last copy of the load
};
// by device; the map under g_loads_lock, a device's list only its own thread touches, so loads never wait on g_lock
std::unordered_map<uint32_t, std::vector<GpuLoad>> g_loads;
std::shared_mutex g_loads_lock;

// the device's loads, null for none; only the device's thread changes them
const std::vector<GpuLoad>* DeviceLoads(uint32_t dev) {
    // lists are never erased, so one found stays where it is
    thread_local uint32_t found_dev = 0;
    thread_local const std::vector<GpuLoad>* found = nullptr;
    if (found && dev == found_dev) return found;
    std::lock_guard lock(g_loads_lock);
    auto it = g_loads.find(dev);
    if (it == g_loads.end()) return nullptr;
    found_dev = dev;
    found = &it->second;
    return found;
}

// each register run of l the device has clean, joined to the run before when it carries on from it
void AddCleanRuns(const GpuLoad& l, const uint64_t dirty[2], std::vector<GpuLoad>& out) {
    constexpr uint32_t kGroup = 4;
    uint32_t end = l.first + l.count;
    for (uint32_t r = l.first; r < end;) {
        uint32_t stage = r / kStageRegs;
        uint32_t stage_end = std::min(end, (stage + 1) * kStageRegs);
        uint32_t stage_first = stage * kStageRegs;
        // the dirty bits run from group 0 at the top bit; reversed, bit g is group g
        uint64_t clean = ~__builtin_bitreverse64(dirty[stage]);
        uint32_t last = (stage_end - 1 - stage_first) / kGroup;
        for (uint32_t g = (r - stage_first) / kGroup; g <= last;) {
            uint64_t rest = clean >> g;
            if (!(rest & 1)) {
                g += rest ? uint32_t(std::countr_zero(rest)) : 64;
                continue;
            }
            uint32_t run = uint32_t(std::countr_one(rest));
            uint32_t from = std::max(r, stage_first + g * kGroup);
            uint32_t to = std::min(stage_end, stage_first + (g + run) * kGroup);
            uint32_t address = l.address + (from - l.first) * kRegBytes;
            bool joins = !out.empty() && out.back().predicate == l.predicate &&
                         out.back().first + out.back().count == from &&
                         out.back().address + out.back().count * kRegBytes == address;
            if (joins) {
                out.back().count += to - from;
            } else {
                out.push_back({from, to - from, address, l.predicate, l.room});
            }
            g += run;
        }
        r = stage_end;
    }
}

// the loads cut to the registers the device still has clean, in load order
void CleanLoads(uint32_t dev, const std::vector<GpuLoad>* loads, std::vector<GpuLoad>& out) {
    out.clear();
    if (!loads) return;
    const uint64_t dirty[2] = {R64(dev + kDevConstDirty), R64(dev + kDevConstDirty + 8)};
    for (const GpuLoad& l : *loads) AddCleanRuns(l, dirty, out);
}

void LoadsFor(uint32_t dev, std::vector<GpuLoad>& out) { CleanLoads(dev, DeviceLoads(dev), out); }

// whether a command recorded under predicate is part of a run that selects these bits
bool Selected(uint32_t predicate, uint32_t select) { return !predicate || (predicate & select); }

void ApplyLoads(const std::vector<GpuLoad>& loads, uint32_t select, uint8_t* consts) {
    for (const GpuLoad& l : loads) {
        if (!Selected(l.predicate, select)) continue;
        std::memcpy(consts + l.first * kRegBytes, HostPtr(l.address), l.count * kRegBytes);
    }
}

// SetCommandBufferPredication's bits by device, for what it records from then on
std::unordered_map<uint32_t, uint32_t> g_predicates;  // under g_loads_lock
std::atomic<bool> g_predicates_used = false;

uint32_t PredicateOf(uint32_t dev) {
    if (!g_predicates_used.load(std::memory_order_acquire)) return 0;
    std::shared_lock lock(g_loads_lock);
    auto it = g_predicates.find(dev);
    return it == g_predicates.end() ? 0 : it->second;
}

// a load on the device's list; an older one it covers in every run it is for is gone
[[maybe_unused]] void AddLoad(uint32_t dev, GpuLoad load) {
    load.predicate = PredicateOf(dev);
    std::vector<GpuLoad>* loads = nullptr;
    {
        std::lock_guard lock(g_loads_lock);
        loads = &g_loads[dev];
    }
    std::erase_if(*loads, [&](const GpuLoad& l) {
        bool covered = l.first >= load.first && l.first + l.count <= load.first + load.count;
        return covered && (!load.predicate || (l.predicate && !(l.predicate & ~load.predicate)));
    });
    loads->push_back(std::move(load));
}

// What a title sent the GPU itself (xdk/d3d9.h). The GPU keeps it until a setter marks the part changed, which sends
// the device's copy again.
struct SentState {
    std::vector<StatePart> parts;
    std::vector<uint8_t> bytes;  // at the device's offsets
    std::vector<bool> sent;      // a part starts at this dword
};
std::unordered_map<uint32_t, SentState> g_sent;  // by device, locked as g_loads
std::atomic<bool> g_sent_used = false;

SentState* SentTo(uint32_t dev) {
    if (!g_sent_used.load(std::memory_order_acquire)) return nullptr;
    std::shared_lock lock(g_loads_lock);
    auto it = g_sent.find(dev);
    return it == g_sent.end() ? nullptr : &it->second;
}

// puts what the title sent in the device's copy while a draw reads it, then the copy back
class SentInPlace {
public:
    explicit SentInPlace(uint32_t dev) : dev_(dev), state_(SentTo(dev)) {
        if (!state_) return;
        std::erase_if(state_->parts, [&](const StatePart& p) {
            bool changed = R64(dev_ + p.dirty_at) & p.dirty;
            if (changed) state_->sent[p.at / 4] = false;
            return changed;
        });
        Swap();
    }
    ~SentInPlace() {
        if (state_) Swap();
    }
    SentInPlace(const SentInPlace&) = delete;
    SentInPlace& operator=(const SentInPlace&) = delete;

private:
    void Swap() {
        for (const StatePart& p : state_->parts) {
            uint8_t* device = static_cast<uint8_t*>(HostPtr(dev_ + p.at));
            std::swap_ranges(device, device + p.bytes, state_->bytes.data() + p.at);
        }
    }

    uint32_t dev_;
    SentState* state_;
};

// a draw's shaders and their link; false when the vertex shader is not known
bool ReadShaders(uint32_t dev, gpu::State& s, ShaderEntry*& vs) {
    vs = FindShader(R32(dev + kDevVertexShader), true);
    if (!vs) return false;
    const ShaderEntry* ps = FindShader(R32(dev + kDevPixelShader), false);
    s.vs = vs->shader;
    s.ps = ps ? ps->shader : nullptr;
    LinkPair(*vs, ps, s.link);
    return true;
}

// the rest of a draw's state, read from the device alone
void ReadDevice(uint32_t dev, gpu::State& s, uint32_t* raw, bool tiling) {
    ReadRegisters(dev, s, raw, tiling);
    if (HasLiterals()) {
        LoadLiterals(dev, R32(dev + kDevVertexShader), kVsLiterals, kVsLiteralBase);
        LoadLiterals(dev, R32(dev + kDevPixelShader), kPsLiterals, kPsLiteralBase);
    }
    s.consts = static_cast<const uint8_t*>(HostPtr(dev + kDevConsts));
    s.bools = static_cast<const uint8_t*>(HostPtr(dev + kDevBools));
    s.loops = static_cast<const uint8_t*>(HostPtr(dev + kDevLoops));
    s.fetch = static_cast<const uint8_t*>(HostPtr(dev + kDevFetch));
}

// a recording thread's registers as last read with their guest bytes, so a draw reads only the blocks that changed
struct KeptRegisters {
    gpu::State state;
    uint32_t raw[gpu::kRegCount] = {};
};
thread_local KeptRegisters t_kept;

// ReadDevice for a recorded draw, whose state starts from another draw's: every kept block counts as read anew
void ReadRecordedDevice(uint32_t dev, gpu::State& s) {
    KeptRegisters& kept = t_kept;
    constexpr uint32_t kBlockRegs = 8;  // a bit of State::kept_regs
    ReadDevice(dev, kept.state, kept.raw, false);
    // registers outside the kept blocks are never written, so they stay 0 in every state
    for (uint32_t w = 0; w < 2; w++) {
        for (uint64_t m = kept.state.kept_regs[w]; m; m &= m - 1) {
            uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlockRegs;
            std::memcpy(s.regs + at, kept.state.regs + at, kBlockRegs * 4);
        }
    }
    std::copy(std::begin(kept.state.kept_regs), std::end(kept.state.kept_regs), s.kept_regs);
    std::copy(std::begin(kept.state.kept_regs), std::end(kept.state.kept_regs), s.changed_regs);
    s.consts = kept.state.consts;
    s.bools = kept.state.bools;
    s.loops = kept.state.loops;
    s.fetch = kept.state.fetch;
}

// Command buffers: the title records them on other threads, each with its own device, and runs them on its own later.
// A recording device's draws, clears and resolves wait in the buffer's list until it runs, as the GPU runs them then.
XDK_VALUE kDevCommandBuffer = XDK_Device_CommandBuffer;  // the buffer being recorded, 0 for none
constexpr size_t kConstBytes = 512 * 16;
constexpr size_t kBoolBytes = 8 * 4;
constexpr size_t kLoopBytes = 32 * 4;
constexpr size_t kFetchBytes = 32 * 6 * 4;

enum class RecordedOp { Draw, Clear, Resolve, Hook };

struct Recorded {
    Recorded() {}  // bank_bytes left unset, only CopyBanks fills what is read
    RecordedOp op = RecordedOp::Draw;
    gpu::State state;
    bool banks = false;  // the draw's constants copied below, clears and resolves read none
    std::array<uint8_t, kConstBytes + kBoolBytes + kLoopBytes + kFetchBytes> bank_bytes;
    gpu::DrawArgs draw;
    std::vector<gpu::StreamFetch> streams;
    uint32_t flags = 0;
    float color[4] = {};
    float z = 1;
    uint32_t stencil = 0;
    gpu::Rect rect{};
    bool has_rect = false;
    gpu::ResolveArgs resolve;
    uint32_t id = 0;            // Post's
    std::vector<float> values;  // and its values
    std::vector<uint8_t> vertices;  // a BeginVertices draw's copy of what the title wrote
    std::vector<uint8_t> indices;   // and a BeginIndexedVertices draw's indices
    std::vector<GpuLoad> loads;     // read again each time it runs, as the GPU does
    uint32_t predicate = 0;         // the runs it is for, 0 for all
    std::shared_ptr<const Indices> corners;  // a tessellated draw's

    // as constructed, keeping what the vectors hold allocated
    void Reset() {
        op = RecordedOp::Draw;
        // every path sets the registers the title keeps; recorded draws leave the clip planes alone
        std::fill(&state.clip_planes[0][0], &state.clip_planes[0][0] + 6 * 4, 0.0f);
        banks = false;
        draw = {};
        flags = 0;
        std::fill(std::begin(color), std::end(color), 0.0f);
        z = 1;
        stencil = 0;
        rect = {};
        has_rect = false;
        resolve = {};
        streams.clear();
        values.clear();
        vertices.clear();
        indices.clear();
        loads.clear();
        predicate = 0;
        corners.reset();
    }
};

// a list's commands; slots stay made when a recording starts over, so recording allocates nothing once warm
struct Commands {
    std::deque<Recorded> slots;  // a Recorded is 14 KB, growing moves none
    size_t used = 0;

    Recorded& Add() {
        if (used == slots.size()) slots.emplace_back();
        Recorded& r = slots[used++];
        r.Reset();
        return r;
    }
    void DropLast() { used--; }
    void Clear() { used = 0; }
    // a slot later Adds hand out, null when not made yet
    Recorded* Ahead(size_t n) { return used + n < slots.size() ? &slots[used + n] : nullptr; }
    size_t size() const { return used; }
    Recorded& operator[](size_t i) { return slots[i]; }
};

// a command buffer's commands; a run hands the render thread its list, so the next recording takes another
struct RecordedList {
    std::vector<std::shared_ptr<Commands>> lists{std::make_shared<Commands>()};
    size_t at = 0;  // the list recording

    Commands& Now() { return *lists[at]; }
    // a recording starts in a list the render thread is done with, a new one when it holds them all
    void Clear() {
        at = lists.size();
        for (size_t i = 0; i < lists.size() && at == lists.size(); i++) {
            if (lists[i].use_count() == 1) at = i;
        }
        if (at == lists.size()) lists.push_back(std::make_shared<Commands>());
        std::atomic_thread_fence(std::memory_order_acquire);
        Now().Clear();
    }
};

std::unordered_map<uint32_t, RecordedList> g_buffers;  // by command buffer, under g_lock
std::atomic<size_t> g_pending_count = 0;                // g_pending's size, read without g_lock

// a command buffer's list as the recording thread keeps it: entries are never erased and the map keeps its nodes
RecordedList& ListOf(uint32_t buffer) {
    thread_local std::unordered_map<uint32_t, RecordedList*> kept;
    auto it = kept.find(buffer);
    if (it != kept.end()) return *it->second;
    std::lock_guard lock(g_lock);
    RecordedList* list = &g_buffers[buffer];
    kept[buffer] = list;
    return *list;
}

uint32_t RecordingTo(uint32_t dev) {
    if (kDevCommandBuffer == xdk::kUnknown) return 0;
    return R32(dev + kDevCommandBuffer);
}

// the float constants the draw's shaders read, a bit per two, then every bool, loop and fetch constant
void CopyBanks(const gpu::State& s, const uint64_t (&read)[4], Recorded& r) {
    constexpr uint32_t kBlockBytes = 32;
    uint8_t* to = r.bank_bytes.data();
    for (uint32_t w = 0; w < 4; w++) {
        for (uint64_t m = read[w]; m;) {
            uint32_t first = uint32_t(std::countr_zero(m));
            uint32_t run = uint32_t(std::countr_one(m >> first));
            uint32_t at = (w * 64 + first) * kBlockBytes;
            std::memcpy(to + at, s.consts + at, run * kBlockBytes);
            m = run + first < 64 ? m & (~0ull << (first + run)) : 0;
        }
    }
    std::memcpy(to + kConstBytes, s.bools, kBoolBytes);
    std::memcpy(to + kConstBytes + kBoolBytes, s.loops, kLoopBytes);
    std::memcpy(to + kConstBytes + kBoolBytes + kLoopBytes, s.fetch, kFetchBytes);
    r.banks = true;
}

// Slots are cold, last written a frame ago, so the lines a draw touches are fetched a few draws ahead
constexpr size_t kLine = 64;
constexpr uint64_t kNoBlocks[4] = {};
thread_local uint64_t t_read[4] = {};  // the recording thread's last draw's constant blocks, the next ones' guess

void PrefetchRange(const void* from, const void* to) {
    for (const char* p = static_cast<const char*>(from); p < to; p += kLine) __builtin_prefetch(p, 1);
}

// a slot's fields around its banks, its kept register blocks and the constant blocks read
void PrefetchSlot(const Recorded& r, const uint64_t (&kept)[2], const uint64_t (&read)[4]) {
    constexpr uint32_t kBlockRegs = 8;
    constexpr uint32_t kBlockBytes = 32;
    const uint8_t* consts = r.bank_bytes.data();
    __builtin_prefetch(&r, 1);
    PrefetchRange(std::end(r.state.regs), consts);
    PrefetchRange(consts + kConstBytes, &r + 1);
    for (uint32_t w = 0; w < 2; w++) {
        for (uint64_t m = kept[w]; m; m &= m - 1) {
            __builtin_prefetch(r.state.regs + (w * 64 + std::countr_zero(m)) * kBlockRegs, 1);
        }
    }
    for (uint32_t w = 0; w < 4; w++) {
        for (uint64_t m = read[w]; m; m &= m - 1) {
            __builtin_prefetch(consts + (w * 64 + std::countr_zero(m)) * kBlockBytes, 1);
        }
    }
}

// the next slot's vectors, whose headers came with the slot, and the slot after
void PrefetchAhead(Commands& list) {
    if (Recorded* next = list.Ahead(0)) {
        __builtin_prefetch(next->streams.data(), 1);
        __builtin_prefetch(next->loads.data(), 1);
    }
    if (Recorded* later = list.Ahead(1)) PrefetchSlot(*later, t_kept.state.kept_regs, t_read);
}

void PointBanks(Recorded& r) {
    const uint8_t* from = r.bank_bytes.data();
    r.state.consts = from;
    r.state.bools = from + kConstBytes;
    r.state.loops = from + kConstBytes + kBoolBytes;
    r.state.fetch = from + kConstBytes + kBoolBytes + kLoopBytes;
}

// a draw's state read whole as the device has it now; false when its shaders are not known. Nothing in it is shared,
// so the title's recording threads draw side by side as on the console
bool Snapshot(uint32_t dev, const gpu::DrawArgs& a, uint32_t up_data, uint32_t up_bytes, uint32_t up_stride,
              Recorded& r) {
    uint64_t read[4] = {};  // vertex then pixel, as ShaderInfo::constants
    ShaderEntry* vs = nullptr;
    if (!ReadShaders(dev, r.state, vs)) return false;
    const gpu::ShaderInfo& vs_info = g_backend->Info(r.state.vs);
    read[0] = vs_info.constants[0];
    read[1] = vs_info.constants[1];
    if (r.state.ps) {
        const gpu::ShaderInfo& ps_info = g_backend->Info(r.state.ps);
        read[2] = ps_info.constants[0];
        read[3] = ps_info.constants[1];
    }
    Streams(dev, *vs, up_data, up_bytes, up_stride, r.streams);
    if (vs_info.control_points) r.streams.back() = a.corners;
    const std::vector<GpuLoad>* loads = DeviceLoads(dev);
    SentInPlace sent(dev);
    ReadRecordedDevice(dev, r.state);
    CopyBanks(r.state, read, r);
    std::copy(std::begin(read), std::end(read), t_read);
    CleanLoads(dev, loads, r.loads);
    r.predicate = PredicateOf(dev);
    r.draw = a;
    // read where the title keeps it until a fence passes the run, as the GPU reads it; user pointer data is copied
    r.draw.fenced = kFencesFollowDraws && !up_stride;
    return true;
}

void FlushVertices(uint32_t dev);

// user pointer data copied as it is recorded, as the library copies it into the command buffer
void KeepUserData(Recorded& r, uint32_t data, uint32_t bytes) {
    const uint8_t* from = static_cast<const uint8_t*>(HostPtr(data));
    r.vertices.assign(from, from + bytes);
    for (gpu::StreamFetch& sf : r.streams) {
        if (sf.data) sf.data = r.vertices.data();
    }
    if (!r.draw.indices) return;
    size_t index_bytes = size_t(r.draw.count) * (r.draw.index32 ? 4 : 2);
    r.indices.assign(r.draw.indices, r.draw.indices + index_bytes);
    r.draw.indices = r.indices.data();
}

// a draw on a recording device; the buffers it reads stay the title's until the command buffer ran, as on the console.
// F3's calls.txt: a draw whose shader object the host never saw made
void NoteLeftOut(uint32_t dev, const gpu::DrawArgs& a) {
    if (!gpu::g_calls) return;
    gpu::g_calls.Add("draw prim %u count %u left out, vertex shader object %08X unknown", a.prim, a.count,
                     R32(dev + kDevVertexShader));
}

std::string Describe(const Recorded& r) {
    auto hash = [](const gpu::Shader* s) { return static_cast<unsigned long long>(s ? s->hash : 0); };
    char text[128];
    if (r.op == RecordedOp::Draw) {
        std::snprintf(text, sizeof(text), "draw prim %u count %u vs %016llx ps %016llx", r.draw.prim, r.draw.count,
                      hash(r.state.vs), hash(r.state.ps));
    } else if (r.op == RecordedOp::Clear) {
        std::snprintf(text, sizeof(text), "clear flags %X colour %g %g %g %g z %g", r.flags, r.color[0], r.color[1],
                      r.color[2], r.color[3], r.z);
    } else if (r.op == RecordedOp::Hook) {
        std::snprintf(text, sizeof(text), "hook command %u", r.id);
    } else {
        std::snprintf(text, sizeof(text), "resolve %u to %08X format %u clear %X", r.resolve.source, r.resolve.dst_base,
                      r.resolve.dst_format, r.resolve.clear);
    }
    return text;
}

void NoteRecorded(uint32_t buffer, const Recorded& r) {
    if (gpu::g_calls) gpu::g_calls.Add("record into %08X: %s", buffer, Describe(r).c_str());
}

// Built in its list, as a Recorded is 14 KB; the list is the recording thread's until the buffer runs.
void RecordDraw(uint32_t dev, uint32_t buffer, const gpu::DrawArgs& a, uint32_t up_data, uint32_t up_bytes,
                uint32_t up_stride, std::shared_ptr<const Indices> corners) {
    if (g_pending_count.load(std::memory_order_acquire)) {
        std::lock_guard lock(g_lock);
        FlushVertices(dev);
    }
    Commands* list = &ListOf(buffer).Now();
    Recorded& r = list->Add();
    PrefetchAhead(*list);
    if (!Snapshot(dev, a, up_data, up_bytes, up_stride, r)) {
        list->DropLast();
        NoteLeftOut(dev, a);
        return;
    }
    if (up_stride) KeepUserData(r, up_data, up_bytes);
    RectsToQuads(r.draw, r.streams, r.vertices);
    r.corners = std::move(corners);
    NoteRecorded(buffer, r);
}

// the device's tiling a recorded command runs in, read under g_lock, and the predication bits its run selects
struct RunTiling {
    uint32_t width = 0;
    uint32_t height = 0;
    gpu::Rect predicated{};
    uint32_t select = ~0u;
};

RunTiling TilingNow() {
    if (!g_tiling.on) return {};
    return {uint32_t(g_tiling.extent.x2), uint32_t(g_tiling.extent.y2), SelectedTiles()};
}

// a recorded command's banks, tiling and fences as it runs; its constant loads apart, as a batch's lanes apply them
void ReadyState(Recorded& r, const RunTiling& tiling, uint64_t fences) {
    if (r.banks) PointBanks(r);
    r.state.tiled_width = tiling.width;
    r.state.tiled_height = tiling.height;
    r.state.predicated = tiling.predicated;
    if (r.op != RecordedOp::Draw) return;
    r.draw.streams = r.streams.empty() ? nullptr : r.streams.data();
    r.draw.fences = fences;
}

void Ready(Recorded& r, const RunTiling& tiling, uint64_t fences) {
    ApplyLoads(r.loads, tiling.select, r.bank_bytes.data());
    ReadyState(r, tiling, fences);
}

void RunRecorded(gpu::Backend* backend, Recorded& r, const RunTiling& tiling, uint64_t fences) {
    Ready(r, tiling, fences);
    if (r.op == RecordedOp::Draw) {
        backend->Draw(r.state, r.draw);
    } else if (r.op == RecordedOp::Clear) {
        backend->Clear(r.state, r.flags, r.color, r.z, r.stencil, r.has_rect ? &r.rect : nullptr);
    } else if (r.op == RecordedOp::Hook) {
        backend->HookCommand(r.state, r.id, r.values.data(), uint32_t(r.values.size()));
    } else {
        backend->Resolve(r.state, r.resolve);
    }
}

// BeginVertices draws: the title writes the vertices after the call and ends it by setting the ring write pointer
// to Device_VerticesEnd, no call the host sees, so each is drawn at its device's next call in its begin's state
XDK_VALUE kDevVerticesEnd = XDK_Device_VerticesEnd;

struct PendingVertices {
    Recorded draw;
    uint32_t buffer = 0;   // the command buffer recording it, 0 for none
    uint32_t ring_at = 0;  // the ring write pointer at the begin, which the end moves
    uint32_t data = 0;
    uint32_t bytes = 0;
    uint32_t index_data = 0;
    uint32_t index_bytes = 0;
};
std::unordered_map<uint32_t, PendingVertices> g_pending;  // by device, under g_lock

// guest memory a device's title writes its vertices into, one draw at a time
struct VertexRoom {
    uint32_t at = 0;
    uint32_t bytes = 0;
};
std::unordered_map<uint32_t, VertexRoom> g_rooms;  // by device, under g_lock

uint32_t RoomFor(uint32_t dev, uint32_t bytes) {
    constexpr uint32_t kMinRoom = 0x10000;
    VertexRoom& room = g_rooms[dev];
    if (room.bytes < bytes) {
        if (room.at) mem::FreeSystem(room.at);
        room.bytes = std::max(bytes, kMinRoom);
        room.at = mem::AllocSystem(room.bytes);
    }
    return room.at;
}

// the device's last BeginVertices draw, written by now: drawn, or kept by the command buffer recording it
void FlushVertices(uint32_t dev) {
    auto it = g_pending.find(dev);
    if (it == g_pending.end()) return;
    PendingVertices p = std::move(it->second);
    g_pending.erase(it);
    g_pending_count.store(g_pending.size(), std::memory_order_release);
    const uint8_t* from = static_cast<const uint8_t*>(HostPtr(p.data));
    p.draw.vertices.assign(from, from + p.bytes);
    p.draw.draw.fenced = false;  // reads the copy, which goes with the draw
    if (p.index_bytes) {
        const uint8_t* indices = static_cast<const uint8_t*>(HostPtr(p.index_data));
        p.draw.indices.assign(indices, indices + p.index_bytes);
        p.draw.draw.indices = p.draw.indices.data();
    }
    for (gpu::StreamFetch& sf : p.draw.streams) {
        if (sf.data) sf.data = p.draw.vertices.data();
    }
    RectsToQuads(p.draw.draw, p.draw.streams, p.draw.vertices);
    if (p.buffer) {
        g_buffers[p.buffer].Now().Add() = std::move(p.draw);
    } else {
        RunRecorded(Backend(), p.draw, TilingNow(), 0);
    }
}

// before a call that names no device
void FlushAllVertices() {
    while (!g_pending.empty()) FlushVertices(g_pending.begin()->first);
}

// false while the title may still be writing the device's BeginVertices draw
bool VerticesEnded(uint32_t dev) {
    auto it = g_pending.find(dev);
    return it != g_pending.end() && R32(dev + kDevRingWrite) != it->second.ring_at;
}

// what a command buffer recorded for the bits of select, after the BeginVertices draws its recording left; null for
// nothing. Under g_lock
std::shared_ptr<Commands> TakeRecorded(uint32_t buffer, uint32_t select) {
    std::vector<uint32_t> recording;
    for (auto& [d, p] : g_pending) {
        if (p.buffer == buffer) recording.push_back(d);
    }
    for (uint32_t d : recording) FlushVertices(d);
    auto it = g_buffers.find(buffer);
    if (it == g_buffers.end() || it->second.Now().size() == 0) {
        if (gpu::g_calls) gpu::g_calls.Add("run command buffer %08X, nothing recorded into it", buffer);
        return nullptr;
    }
    std::shared_ptr<Commands> list = it->second.lists[it->second.at];
    if (gpu::g_calls) {
        gpu::g_calls.Add("run command buffer %08X, %zu calls", buffer, list->size());
        for (size_t i = 0; i < list->size(); i++) {
            if (Selected((*list)[i].predicate, select)) gpu::g_calls.AddPart(Describe((*list)[i]));
        }
    }
    return list;
}

// a list's first size commands on the render thread, in order
void RunList(gpu::Backend& renderer, Commands& list, size_t size, const RunTiling& tiling, uint64_t fences) {
    // a run of draws goes as one batch, which the renderer may record on several threads
    for (size_t i = 0; i < size;) {
        size_t end = i;
        auto selected = [&](const Recorded& r) { return Selected(r.predicate, tiling.select); };
        if (!selected(list[i])) {
            i++;
            continue;
        }
        while (end < size && list[end].op == RecordedOp::Draw && selected(list[end])) end++;
        if (end == i) {
            RunRecorded(&renderer, list[i++], tiling, fences);
            continue;
        }
        auto get = [&, first = i](size_t k, const gpu::State*& s, const gpu::DrawArgs*& a) {
            constexpr size_t kReadAhead = 4;
            Recorded& r = list[first + k];
            if (first + k + kReadAhead < end) {
                PrefetchSlot(list[first + k + kReadAhead], r.state.kept_regs, kNoBlocks);
            }
            ReadyState(r, tiling, fences);
            s = &r.state;
            a = &r.draw;
        };
        auto finish = [&, first = i](size_t k) {
            Recorded& r = list[first + k];
            ApplyLoads(r.loads, tiling.select, r.bank_bytes.data());
        };
        renderer.DrawBatch(end - i, get, finish);
        i = end;
    }
}

// the title goes on as the GPU's commands would run behind it
void Replay(uint32_t dev, uint32_t buffer, uint32_t select) {
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    std::shared_ptr<Commands> list = TakeRecorded(buffer, select);
    if (!list) return;
    size_t size = list->size();
    RunTiling tiling = TilingNow();
    tiling.select = select;
    Backend()->Run([list, size, tiling](gpu::Backend& renderer, uint64_t fences) {
        RunList(renderer, *list, size, tiling, fences);
    });
}

// fetch dword 1: format and base, big endian in s.fetch
uint32_t FetchWord1(const uint8_t* fetch, uint32_t index) {
    uint32_t d1;
    std::memcpy(&d1, fetch + (index * 6 + 1) * 4, 4);
    return __builtin_bswap32(d1);
}

// the fetch constants a draw's shaders read that hold a tile copied address, a bit each
uint32_t TileCopyFetches(const gpu::State& s) {
    uint32_t found = 0;
    for (const gpu::Shader* shader : {s.vs, s.ps}) {
        if (!shader) continue;
        for (const gpu::TextureBinding& b : shader->info.textures) {
            uint32_t d1 = FetchWord1(s.fetch, b.fetch);
            bool copied = g_tiling.copies.contains(d1 & 0xFFFFF000);
            bool flat = b.dimension <= 1;  // 1D or 2D, as the copies are
            if (copied && flat && HeldOnHost(d1 & 0x3F)) found |= 1u << b.fetch;
        }
    }
    return found;
}

// under g_lock: a draw reading tile copies runs once per tile it covers, scissored to it, with that tile's copies
void DrawTiles(gpu::Backend* backend, gpu::State& s, const gpu::DrawArgs& a) {
    uint32_t fetches = g_tiling.copies.empty() ? 0 : TileCopyFetches(s);
    if (!fetches) {
        backend->Draw(s, a);
        return;
    }
    static uint8_t own[kFetchBytes];
    const uint8_t* guest = s.fetch;
    gpu::Rect selected = s.predicated;
    bool all = selected.x2 <= selected.x1;
    for (size_t i = 0; i < g_tiling.tiles.size(); i++) {
        const gpu::Rect& t = g_tiling.tiles[i];
        gpu::Rect r = t;
        if (!all) r = {std::max(t.x1, selected.x1), std::max(t.y1, selected.y1), std::min(t.x2, selected.x2),
                       std::min(t.y2, selected.y2)};
        if (r.x2 <= r.x1 || r.y2 <= r.y1) continue;
        std::memcpy(own, guest, kFetchBytes);
        for (uint32_t m = fetches; m; m &= m - 1) {
            uint32_t index = uint32_t(std::countr_zero(m));
            uint32_t base = FetchWord1(guest, index) & 0xFFFFF000;
            if (!(g_tiling.copies[base] >> i & 1)) continue;
            uint8_t* d1 = own + (index * 6 + 1) * 4;
            d1[0] = uint8_t(d1[0] | (i + 1) << (kTileCopyShift - 24));
        }
        s.fetch = own;
        s.predicated = r;
        backend->Draw(s, a);
    }
    s.fetch = guest;
    s.predicated = selected;
}

void Draw(uint32_t dev, gpu::DrawArgs& a, uint32_t up_data = 0, uint32_t up_bytes = 0, uint32_t up_stride = 0,
          std::shared_ptr<const Indices> corners = nullptr) {
    if (uint32_t buffer = RecordingTo(dev)) {
        RecordDraw(dev, buffer, a, up_data, up_bytes, up_stride, std::move(corners));
        return;
    }
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    gpu::Backend* backend = Backend();
    static gpu::State s;  // kept from draw to draw, under g_lock: its 4 KB of registers are cleared once
    static uint32_t raw[gpu::kRegCount];  // s's registers in guest order
    static std::vector<GpuLoad> loads;  // kept from draw to draw, under g_lock
    static std::vector<gpu::StreamFetch> streams;  // kept from draw to draw, under g_lock
    static std::vector<uint8_t> quads;  // a rect list's, under g_lock
    ShaderEntry* vs = nullptr;
    if (!ReadShaders(dev, s, vs)) return NoteLeftOut(dev, a);
    Streams(dev, *vs, up_data, up_bytes, up_stride, streams);
    if (backend->Info(vs->shader).control_points) streams.back() = a.corners;
    SentInPlace sent(dev);
    ReadDevice(dev, s, raw, true);
    LoadsFor(dev, loads);
    ApplyLoads(loads, ~0u, static_cast<uint8_t*>(HostPtr(dev + kDevConsts)));
    a.fenced = kFencesFollowDraws && !up_stride;
    RectsToQuads(a, streams, quads);
    a.streams = streams.data();
    DrawTiles(backend, s, a);
}

// a draw whose primitives are triangles the GPU cuts up; drawn as they are by a shader that takes no corners
[[maybe_unused]] void DrawTessellated(uint32_t dev, gpu::DrawArgs d) {
    uint32_t segments = SegmentsOf(dev);
    bool triangles = d.prim >= gpu::kPrimTriangleList && d.prim <= gpu::kPrimTriangleStrip;
    if (!segments || !triangles) {
        static std::atomic<bool> logged = false;
        if (!logged.exchange(true)) LOGR("d3d: tessellated primitive %u, %u cuts, left out", d.prim, segments);
        if (gpu::g_calls) gpu::g_calls.Add("tessellated draw prim %u count %u left out", d.prim, d.count);
        return;
    }
    std::shared_ptr<const Indices> corners = KeepCorners(d);
    uint32_t patches = std::min(uint32_t(corners->size() / 3), kMaxPatches);
    if (!patches) return;
    constexpr uint32_t kPatchBytes = 3 * 4;
    d.corners.data = reinterpret_cast<const uint8_t*>(corners->data());
    d.corners.size = patches * kPatchBytes;
    d.corners.fetch = {0, kPatchBytes, 0, segments};
    d.prim = gpu::kPrimTriangleList;
    d.count = patches * segments * segments * 3;
    d.start = 0;
    d.indices = reinterpret_cast<const uint8_t*>(PatchIndices(segments, patches).data());
    d.index32 = true;
    d.index_endian = 0;
    d.base_vertex = 0;
    Draw(dev, d, 0, 0, 0, std::move(corners));
}

// the library writes its own fences once the device is in the mode that does not wait on a GPU
void UseCpuFences(uint32_t dev) { W8(dev + kDevGpuFlags, R8(dev + kDevGpuFlags) | kGpuFlagCpuFences); }

std::atomic<uint32_t> g_signals = 0;  // fences queued by PassFence

// the GPU writes a fence once it ran the commands before it; here the render thread does, in their order
void PassFence(uint32_t writeback, uint32_t fence) {
    if (!kFencesFollowDraws || !g_backend) {
        W32(writeback, fence);
        return;
    }
    std::lock_guard lock(g_lock);
    g_backend->Signal(static_cast<uint32_t*>(HostPtr(writeback)), __builtin_bswap32(fence));
    g_signals.fetch_add(1, std::memory_order_release);
}

// D3DCLEAR flags on the bound targets, within rect or the scissor; colour is a guest float4, 0 for black
[[maybe_unused]] void ClearBound(uint32_t dev, uint32_t flags, uint32_t color, float z, uint32_t stencil,
                                 const gpu::Rect* rect) {
    flags &= gpu::kClearColors | kClearDepth | kClearStencil;
    for (uint32_t i = 0; i < 4; i++) {
        if (!R32(dev + kDevTargets + i * 4)) flags &= ~(1u << i);
    }
    if (!R32(dev + kDevDepth)) flags &= ~(kClearDepth | kClearStencil);
    if (!flags) return;
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    gpu::State s;
    ReadRegisters(dev, s);
    float rgba[4] = {};
    if (color) {
        for (uint32_t i = 0; i < 4; i++) rgba[i] = GF(color + i * 4);
    }
    if (uint32_t buffer = RecordingTo(dev)) {
        Recorded& r = g_buffers[buffer].Now().Add();
        r.op = RecordedOp::Clear;
        r.predicate = PredicateOf(dev);
        r.state = s;
        r.flags = flags;
        std::memcpy(r.color, rgba, sizeof(rgba));
        r.z = z;
        r.stencil = stencil;
        r.has_rect = rect != nullptr;
        if (rect) r.rect = *rect;
        NoteRecorded(buffer, r);
        return;
    }
    Backend()->Clear(s, flags, rgba, z, stencil, rect);
}

// a resolve as the library takes it: the source rect (null for the destination's size), where it lands, then the clear
struct ResolveCall {
    uint32_t flags = 0;
    uint32_t tex = 0;  // the destination texture
    const gpu::Rect* rect = nullptr;
    int32_t dst_x = 0;
    int32_t dst_y = 0;
    uint32_t level = 0;
    uint32_t face = 0;
    uint32_t color = 0;  // the clear's guest float4, 0 for black
    float z = 1;
    uint32_t stencil = 0;
};

void ResolveTo(uint32_t dev, const ResolveCall& c) {
    if (!c.tex) return;
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    gpu::State s;
    ReadRegisters(dev, s);
    gpu::ResolveArgs r;
    r.source = c.flags & 7;
    uint32_t f = c.tex + XDK_Texture_FetchConstant;
    uint32_t d1 = R32(f + 4);
    uint32_t d2 = R32(f + 8);
    // the texture header holds a CPU address, draws fetch the GPU address SetTexture makes of it
    r.dst_base = mem::PhysicalFromVirtual(d1 & 0xFFFFF000);
    r.dst_format = d1 & 0x3F;
    // the library sets RB_COPY_DEST_INFO's swap when the destination reads red from z
    r.swap = (R32(f + 12) >> 1 & 7) != 0;
    // the library moves flags bits 26 to 31 into RB_COPY_DEST_INFO's signed exponent bias
    r.exp_bias = int32_t(c.flags) >> 26;
    // as the library: fetch dword 3 bit 0 integer texels, dword 0 bits 2 to 3 the first component's sign
    uint32_t d3 = R32(f + 12);
    bool is_signed = (R32(f) >> 2 & 3) == 1;
    r.dst_number = (d3 & 1 ? 2 : 0) + is_signed;
    // float formats, the _EXPAND ones (27 to 29) among them
    constexpr uint64_t kFloatFormats = 0x7ull << 27 | 0x7ull << 30 | 0x7ull << 36 | 1ull << 57 | 1ull << 63;
    if (kFloatFormats >> r.dst_format & 1) r.dst_number = 7;
    r.dst_exp_adjust = int32_t(d3 << 13) >> 26;
    uint32_t width = (d2 & 0x1FFF) + 1;
    r.dst_height = (d2 >> 13 & 0x1FFF) + 1;
    // the copy spans the texture as its fetch reads it, not the pitch past its width
    r.dst_pitch = width;
    // fetch dword 4 bits 6 to 9: the last mip level
    r.dst_level = c.level;
    uint32_t most = uint32_t(std::bit_width(std::max(width, r.dst_height)));
    r.dst_levels = std::max(std::min((R32(f + 16) >> 6 & 0xF) + 1, most), c.level + 1);
    int32_t level_w = int32_t(std::max(width >> c.level, 1u));
    int32_t level_h = int32_t(std::max(r.dst_height >> c.level, 1u));
    r.rect = c.rect ? *c.rect : gpu::Rect{0, 0, level_w, level_h};
    r.dst_x = c.dst_x;
    r.dst_y = c.dst_y;
    constexpr uint32_t kDimensionCube = 3;  // fetch dword 5 bits 9 to 10
    if ((R32(f + 20) >> 9 & 3) == kDimensionCube && width == r.dst_height && c.face < 6) {
        r.dst_faces = 6;
        r.dst_face = c.face;
    }
    if (c.flags & kResolveClearTarget && r.source != kResolveSourceDepth) r.clear |= 1u << r.source;
    if (c.flags & kResolveClearDepth) r.clear |= kClearDepth | kClearStencil;
    if (c.color) {
        for (uint32_t i = 0; i < 4; i++) r.clear_color[i] = GF(c.color + i * 4);
    }
    r.clear_z = c.z;
    r.clear_stencil = c.stencil;
    if (uint32_t buffer = RecordingTo(dev)) {
        Recorded& rec = g_buffers[buffer].Now().Add();
        rec.op = RecordedOp::Resolve;
        rec.predicate = PredicateOf(dev);
        rec.state = s;
        rec.resolve = r;
        NoteRecorded(buffer, rec);
        return;
    }
    int tile = c.rect ? TileOf(*c.rect) : -1;
    if (tile >= 0 && r.dst_faces == 1 && HeldOnHost(r.dst_format)) {
        // before the resolve's own clear
        gpu::ResolveArgs own = r;
        own.dst_base = TileCopyBase(r.dst_base, uint32_t(tile));
        own.clear = 0;
        Backend()->Resolve(s, own);
        g_tiling.copies[r.dst_base] |= 1u << tile;
    }
    Backend()->Resolve(s, r);
}

// SetViewport's whole target viewport, which the library's tiling code sets on its way in and out
[[maybe_unused]] uint32_t WholeViewport() {
    static uint32_t vp = 0;
    if (!vp) {
        constexpr uint32_t kWhole = 0x7FFFFFFF;
        constexpr uint32_t kOne = 0x3F800000;  // 1.0f
        vp = mem::AllocSystem(24);
        const uint32_t v[6] = {0, 0, kWhole, kWhole, 0, kOne};
        for (uint32_t i = 0; i < 6; i++) W32(vp + i * 4, v[i]);
    }
    return vp;
}

// a texture's fetch constant with a GPU address
[[maybe_unused]] void TextureFetchOf(uint32_t texture, uint32_t out[6]) {
    for (uint32_t i = 0; i < 6; i++) out[i] = R32(texture + XDK_Texture_FetchConstant + i * 4);
    out[1] = mem::PhysicalFromVirtual(out[1] & 0xFFFFF000) | (out[1] & 0xFFF);
}

// the same for a surface, mip_min set to its level. Without the layout key it holds its own copy of the constant
[[maybe_unused]] void SurfaceFetch(uint32_t surface, uint32_t out[6]) {
    if (XDK_Surface_Texture == xdk::kUnknown) return TextureFetchOf(surface, out);
    TextureFetchOf(R32(surface + XDK_Surface_Texture), out);
    uint32_t level = R32(surface + XDK_Surface_Texture + 4) >> 28;
    out[4] = (out[4] & ~0x3Cu) | level << 2;  // mip_min, bits 2 to 5
}

}  // namespace

void SendState(uint32_t dev, const StatePart& part, const void* data) {
    SentState* state = nullptr;
    {
        std::lock_guard lock(g_loads_lock);
        state = &g_sent[dev];
    }
    g_sent_used.store(true, std::memory_order_release);
    size_t end = part.at + part.bytes;
    if (state->bytes.size() < end) {
        state->bytes.resize(end);
        state->sent.resize(end / 4);
    }
    std::memcpy(state->bytes.data() + part.at, data, part.bytes);
    if (!state->sent[part.at / 4]) state->parts.push_back(part);
    state->sent[part.at / 4] = true;
    W64(dev + part.dirty_at, R64(dev + part.dirty_at) & ~part.dirty);
}

void Post(uint32_t dev, uint32_t id, const float* p, uint32_t n) {
    std::lock_guard lock(g_lock);
    if (!g_backend) return;
    FlushVertices(dev);
    gpu::State s;
    ReadRegisters(dev, s);
    if (uint32_t buffer = RecordingTo(dev)) {
        Recorded& r = g_buffers[buffer].Now().Add();
        r.op = RecordedOp::Hook;
        r.predicate = PredicateOf(dev);
        r.state = s;
        r.id = id;
        r.values.assign(p, p + n);
        NoteRecorded(buffer, r);
        return;
    }
    g_backend->HookCommand(s, id, p, n);
}

void MoveBytes(uint32_t dev, uint32_t to, uint32_t from, uint32_t bytes) {
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    Backend()->MoveBytes(to, from, bytes);
}

// Shaders: the library makes its object, the host translates the container's microcode as created
HLE_AFTER(D3DDevice_CreateVertexShader) { CreateShader(a[0], uint32_t(ctx.r[3]), true); }
HLE_AFTER(D3DDevice_CreatePixelShader) { CreateShader(a[0], uint32_t(ctx.r[3]), false); }

// (device, primitive, start vertex, vertex count)
HLE_FUNC(D3DDevice_DrawVertices) {
    gpu::DrawArgs d;
    d.prim = a[1];
    d.start = a[2];
    d.count = a[3];
    Draw(a[0], d);
    return 0;
}

// (device, primitive, base vertex, start index, index count); false without an index buffer
static bool IndexedArgs(const Args& a, gpu::DrawArgs& d) {
    uint32_t ib = R32(a[0] + kDevIndices);
    if (!ib) return false;
    uint32_t format = R32(ib + XDK_IndexBuffer_Format);
    d.prim = a[1];
    d.base_vertex = int32_t(a[2]);
    d.count = a[4];
    d.index32 = format >> 31 & 1;
    // the format's endian where the library keeps one, else the index size's
    if (XDK_IndexBuffer_Endian != xdk::kUnknown) {
        d.index_endian = format >> XDK_IndexBuffer_Endian & 3;
    } else {
        d.index_endian = d.index32 ? 2 : 1;
    }
    // the buffer keeps its CPU address, the library converts it for the GPU itself
    uint32_t first = R32(ib + XDK_IndexBuffer_Address) + a[3] * (d.index32 ? 4 : 2);
    d.indices = static_cast<const uint8_t*>(HostPtr(first));
    return true;
}

HLE_FUNC(D3DDevice_DrawIndexedVertices) {
    gpu::DrawArgs d;
    if (IndexedArgs(a, d)) Draw(a[0], d);
    return 0;
}

// (device, primitive, vertex count, data, stride)
HLE_FUNC(D3DDevice_DrawVerticesUP) {
    gpu::DrawArgs d;
    d.prim = a[1];
    d.count = a[2];
    Draw(a[0], d, a[3], a[2] * a[4], a[4]);
    return 0;
}

// entry points some XDK builds lack
#ifdef SUB_D3DDevice_DrawTessellatedVertices
// as DrawVertices
HLE_FUNC(D3DDevice_DrawTessellatedVertices) {
    gpu::DrawArgs d;
    d.prim = a[1];
    d.start = a[2];
    d.count = a[3];
    DrawTessellated(a[0], d);
    return 0;
}
#endif

#ifdef SUB_D3DDevice_DrawIndexedTessellatedVertices
// as DrawIndexedVertices
HLE_FUNC(D3DDevice_DrawIndexedTessellatedVertices) {
    gpu::DrawArgs d;
    if (IndexedArgs(a, d)) DrawTessellated(a[0], d);
    return 0;
}
#endif

#ifdef SUB_D3DDevice_DrawIndexedVerticesUP
// (device, primitive, min vertex index, vertex count, index count, index data, index format, vertex data, stride)
HLE_FUNC(D3DDevice_DrawIndexedVerticesUP) {
    constexpr uint32_t kIndex32 = 4;  // the format's bit for D3DFMT_INDEX32
    gpu::DrawArgs d;
    d.prim = a[1];
    d.count = a[4];
    if (!a[5]) return 0;
    d.indices = static_cast<const uint8_t*>(HostPtr(a[5]));
    d.index32 = a[6] & kIndex32;
    // the title's own big endian indices
    d.index_endian = d.index32 ? 2 : 1;
    uint32_t stride = a[8];
    Draw(a[0], d, a[7], (a[2] + a[3]) * stride, stride);
    return 0;
}
#endif

#ifdef SUB_D3DDevice_ClearF
// (device, flags, rect, colour float4, f1 z, r8 stencil): flags bits 0 to 3 the colour targets, 0x10 z, 0x20 stencil
HLE_FUNC(D3DDevice_ClearF) {
    gpu::Rect rect{};
    if (a[2]) rect = ReadRect(a[2]);
    ClearBound(a[0], a[1], a[3], float(a.Float(0)), a[5], a[2] ? &rect : nullptr);
    return 0;
}
#endif

// (device, flags, source rect, destination texture, destination point, level, slice, clear colour, f1 clear z,
// clear stencil)
HLE_FUNC(D3DDevice_Resolve) {
    constexpr uint32_t kClearStencilArg = 9;  // after the float's slot
    gpu::Rect rect{};
    if (a[2]) rect = ReadRect(a[2]);
    ResolveCall c;
    c.flags = a[1];
    c.tex = a[3];
    c.rect = a[2] ? &rect : nullptr;
    if (a[4]) {
        c.dst_x = int32_t(R32(a[4]));
        c.dst_y = int32_t(R32(a[4] + 4));
    }
    c.level = a[5];
    c.face = a[6];
    c.color = a[7];
    c.z = float(a.Float(0));
    c.stencil = a[kClearStencilArg];
    ResolveTo(a[0], c);
    return 0;
}

// texture locks by either name: LockRect (texture, level) or its body LockRectFace, UnlockRect or its body UnlockLevels
#if defined(SUB_D3DTexture_LockRect) || defined(SUB_D3DTexture_LockRectFace)
#define HLE_TEXTURE_LOCKS 1
#endif
#if defined(SUB_D3DTexture_UnlockRect) || defined(SUB_D3DTexture_UnlockLevels)
#define HLE_TEXTURE_UNLOCKS 1
#endif

#ifdef HLE_TEXTURE_LOCKS
#ifdef HLE_TEXTURE_UNLOCKS
// level 0 of each locked texture as its lock found it
std::unordered_map<uint32_t, uint64_t> g_locked;

uint64_t LevelHash(uint32_t texture) {
    uint32_t fetch[6];
    for (uint32_t i = 0; i < 6; i++) fetch[i] = R32(texture + XDK_Texture_FetchConstant + i * 4);
    xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
    xenos::Level l = xenos::Levels(t)[0];
    size_t bytes = size_t(l.pitch_blocks) * l.rows_blocks * xenos::Info(t.format).bytes;
    return gpu::Hash64(HostPtr(l.address), bytes);
}
#endif

// the CPU reads level 0 from now on, so its resolves reach guest memory
void LockLevel0(uint32_t texture) {
    gpu::CopyArgs c;
    TextureFetchOf(texture, c.src);
    std::lock_guard lock(g_lock);
    Backend()->ReadExports(xenos::DecodeTextureFetch(c.src).base);
    Backend()->Copy(c);
#ifdef HLE_TEXTURE_UNLOCKS
    g_locked[texture] = LevelHash(texture);
#endif
}
#endif

#ifdef SUB_D3DTexture_LockRect
// (texture, level, locked rect, rect, flags)
HLE_AFTER(D3DTexture_LockRect) {
    if (a[0] && !a[1]) LockLevel0(a[0]);
}
#endif

#ifdef SUB_D3DTexture_LockRectFace
// (texture, face, level, locked rect, rect, flags): LockRect's body, which LTCG titles call themselves
HLE_AFTER(D3DTexture_LockRectFace) {
    if (a[0] && !a[1] && !a[2]) LockLevel0(a[0]);
}
#endif

#if defined(HLE_TEXTURE_LOCKS) && defined(HLE_TEXTURE_UNLOCKS)
// level 0 changed since the lock, the CPU wrote it, so its resolve gives way to guest memory
void UnlockLevel0(uint32_t texture) {
    std::lock_guard lock(g_lock);
    auto it = g_locked.find(texture);
    if (it == g_locked.end()) return;
    bool wrote = LevelHash(texture) != it->second;
    g_locked.erase(it);
    if (!wrote) return;
    gpu::CopyArgs c;
    TextureFetchOf(texture, c.dst);
    Backend()->Copy(c);
}

#ifdef SUB_D3DTexture_UnlockRect
// (texture, level)
HLE_AFTER(D3DTexture_UnlockRect) {
    if (!a[1]) UnlockLevel0(a[0]);
}
#endif

#ifdef SUB_D3DTexture_UnlockLevels
// (texture, base, mips): UnlockRect's body for every level, level 0's hash tells whether the CPU wrote it
HLE_AFTER(D3DTexture_UnlockLevels) { UnlockLevel0(a[0]); }
#endif
#endif

#ifdef SUB_D3DXLoadSurfaceFromSurface
// (dst surface, palette, dst rect, src surface, palette, src rect, filter, colour key): D3DX copies guest memory,
// which holds no resolve, so the renderer copies a resolved source too
HLE_AFTER(D3DXLoadSurfaceFromSurface) {
    if (int32_t(ctx.r[3]) < 0 || !a[0] || !a[3]) return;
    gpu::CopyArgs c;
    SurfaceFetch(a[0], c.dst);
    SurfaceFetch(a[3], c.src);
    if (a[2]) c.dst_rect = ReadRect(a[2]);
    if (a[5]) c.src_rect = ReadRect(a[5]);
    std::lock_guard lock(g_lock);
    Backend()->Copy(c);
}
#endif

#ifdef SUB_D3DDevice_BeginTiling
// what the library's own code reads of the tiles: their rects, as given and aligned to 32
void WriteTileRects(uint32_t dev) {
    auto align = [](int32_t v, int32_t round) { return uint32_t((v + round) & ~31); };
    for (size_t i = 0; i < g_tiling.tiles.size(); i++) {
        const gpu::Rect& r = g_tiling.tiles[i];
        uint32_t at = uint32_t(i) * 16;
        const uint32_t exact[4] = {uint32_t(r.x1), uint32_t(r.y1), uint32_t(r.x2), uint32_t(r.y2)};
        const uint32_t aligned[4] = {align(r.x1, 0), align(r.y1, 0), align(r.x2, 31), align(r.y2, 31)};
        for (uint32_t k = 0; k < 4; k++) W32(dev + kDevTileRects + at + k * 4, exact[k]);
        for (uint32_t k = 0; k < kTileAlignedStride / 4; k++)
            W32(dev + kDevTileRectsAligned + uint32_t(i) * kTileAlignedStride + k * 4, aligned[k]);
    }
    W32(dev + kDevTileCount, uint32_t(g_tiling.tiles.size()));
    // SetViewport and SetScissorRect size to the extent while the targets are these
    W32(dev + kDevTilingExtent, uint32_t(g_tiling.extent.x2));
    W32(dev + kDevTilingExtent + 4, uint32_t(g_tiling.extent.y2));
    uint32_t color0 = R32(dev + kDevTargets);
    W32(dev + kDevTilingTargets, color0 ? color0 : R32(dev + kDevDepth));
    for (uint32_t i = 0; i < 4; i++) W32(dev + kDevTilingTargets + 4 + i * 4, R32(dev + kDevTargets + i * 4));
    W32(dev + kDevTilingTargets + 20, R32(dev + kDevDepth));
}

// (device, flags, tile count, tile rects, clear colour, f1 clear z, clear stencil): the tiles become one host target,
// cleared over them unless the flags skip the first tile's clear
HLE_FUNC(D3DDevice_BeginTiling) {
    constexpr uint32_t kSkipFirstClear = 1;
    constexpr uint32_t kMaxTiles = 15;  // the device's rect arrays
    uint32_t dev = a[0];
    uint32_t count = std::min(a[2], kMaxTiles);
    uint32_t color = a[4];
    float z = float(a.Float(0));
    uint32_t stencil = a[6];
    bool clear = false;
    gpu::Rect extent{};
    {
        std::lock_guard lock(g_lock);
        FlushVertices(dev);
        g_tiling = {};
        for (uint32_t i = 0; i < count; i++) {
            gpu::Rect r = ReadRect(a[3] + i * 16);
            g_tiling.tiles.push_back(r);
            g_tiling.extent.x2 = std::max(g_tiling.extent.x2, r.x2);
            g_tiling.extent.y2 = std::max(g_tiling.extent.y2, r.y2);
        }
        g_tiling.on = count > 0;
        WriteTileRects(dev);
        if (g_tiling.on) W8(dev + kDevTilingFlags, uint8_t(R8(dev + kDevTilingFlags) | kTilingOn));
        clear = g_tiling.on && !(a[1] & kSkipFirstClear);
        extent = g_tiling.extent;
    }
    CallGuest(ctx, SYM(D3DDevice_SetPredication), {dev, 0});
    // the scissor sized to the extent first: the clear keeps within it, and the last pass's may be smaller
    CallGuest(ctx, SYM(D3DDevice_SetViewport), {dev, WholeViewport()});
    if (clear) ClearBound(dev, gpu::kClearColors | kClearDepth | kClearStencil, color, z, stencil, &extent);
    return 0;
}
#endif

#ifdef SUB_D3DDevice_EndTiling
// (device, resolve flags, resolve rects, destination texture, clear colour, f1 clear z, clear stencil, parameters):
// one resolve over every tile, then the clear the flags ask for
HLE_FUNC(D3DDevice_EndTiling) {
    uint32_t dev = a[0];
    {
        std::lock_guard lock(g_lock);
        FlushVertices(dev);
        gpu::Rect area{};
        for (size_t i = 0; i < g_tiling.tiles.size(); i++) {
            gpu::Rect r = a[2] ? ReadRect(a[2] + uint32_t(i) * 16) : g_tiling.tiles[i];
            area = i ? Union(area, r) : r;
        }
        if (!g_tiling.tiles.empty()) {
            ResolveCall c;
            c.flags = a[1];
            c.tex = a[3];
            c.rect = &area;
            c.dst_x = area.x1;
            c.dst_y = area.y1;
            c.color = a[4];
            c.z = float(a.Float(0));
            c.stencil = a[6];
            ResolveTo(dev, c);
        }
        g_tiling = {};
        W8(dev + kDevTilingFlags, uint8_t(R8(dev + kDevTilingFlags) & ~kTilingOn));
        W32(dev + kDevTilingTargets, 0);
    }
    CallGuest(ctx, SYM(D3DDevice_SetPredication), {dev, 0});
    CallGuest(ctx, SYM(D3DDevice_SetViewport), {dev, WholeViewport()});
    return 0;
}
#endif

#ifdef SUB_D3DDevice_QueryBufferSpace
PPC_EXTERN_FUNC(GUEST_ORIG(D3DDevice_QueryBufferSpace));

constexpr uint32_t kRecordedBytes = 0x100;  // about what a recorded command's packets take on the console

// (device, used out, remaining out): while tiling the console counts the ring the GPU has yet to read, and titles skip
// draws when that is short (Saints Row's sky under 64 KB); nothing reads the host's ring, so all of it is free.
// A recording's commands are the host's, so the library sees its command buffer empty; titles that begin a buffer
// again while it reports nothing used would drop what it holds (Saints Row's light jobs, 8218DA88)
PPC_FUNC(GUEST(D3DDevice_QueryBufferSpace)) {
    uint32_t dev = uint32_t(ctx.r[3]);
    uint32_t used = uint32_t(ctx.r[4]);
    uint32_t remaining = uint32_t(ctx.r[5]);
    if (uint32_t buffer = RecordingTo(dev)) {
        GUEST_ORIG(D3DDevice_QueryBufferSpace)(ctx, base);
        uint32_t commands = uint32_t(ListOf(buffer).Now().size());
        W32(used, std::max(R32(used), commands * kRecordedBytes));
        return;
    }
    if (!(R8(dev + kDevTilingFlags) & kTilingOn)) {
        GUEST_ORIG(D3DDevice_QueryBufferSpace)(ctx, base);
        return;
    }
    W32(used, 0);
    W32(remaining, R32(dev + kDevRingEnd) - R32(dev + kDevRingBase));
}
#endif

#ifdef SUB_D3DDevice_SetPredication
PPC_EXTERN_FUNC(GUEST_ORIG(D3DDevice_SetPredication));

// (device, tile bits): tile i is 3 << 2i; the draws that follow cover only the selected tiles. The library keeps its
// own fields of it.
PPC_FUNC(GUEST(D3DDevice_SetPredication)) {
    uint32_t select = uint32_t(ctx.r[4]);
    GUEST_ORIG(D3DDevice_SetPredication)(ctx, base);
    std::lock_guard lock(g_lock);
    g_tiling.select = select;
}
#endif

#ifdef SUB_D3DDevice_SetGammaRamp
// (device, flags, ramp): the library writes the ramp to the display's lookup through the ring, which nothing reads;
// the renderer applies it, through the display curve, as the frame is shown
HLE_FUNC(D3DDevice_SetGammaRamp) {
    std::array<uint16_t, kRampEntries> ramp;
    for (uint32_t i = 0; i < kRampEntries; i++) ramp[i] = R16(a[2] + i * 2);
    std::lock_guard lock(g_lock);
    SendRamp(Backend(), ramp);
    return 0;
}
#endif

#ifdef SUB_D3DDevice_GetGammaRamp
// (device, ramp): the library keeps the ramp in the device, which SetGammaRamp above does not write
HLE_FUNC(D3DDevice_GetGammaRamp) {
    std::lock_guard lock(g_lock);
    for (uint32_t i = 0; i < kRampEntries; i++) W16(a[1] + i * 2, g_ramp[i]);
    return 0;
}
#endif

namespace {

constexpr uint32_t kAcquire = 0xB1;  // KfAcquireSpinLock
constexpr uint32_t kRelease = 0xB4;  // KfReleaseSpinLock

// (ordinal, first two arguments): a kernel export as the library calls it, its result; the argument registers stay
uint32_t CallExport(PPCContext& ctx, uint8_t* base, uint32_t ordinal, uint32_t a0, uint32_t a1) {
    kernel::ExportFn fn = kernel::FindExport(kernel::Library::Kernel, ordinal);
    if (!fn) return 0;
    const uint64_t saved[] = {ctx.r[3], ctx.r[4], ctx.r[5]};
    ctx.r[3] = a0;
    ctx.r[4] = a1;
    ctx.r[5] = 0;
    fn(ctx, base);
    uint32_t result = uint32_t(ctx.r[3]);
    std::copy(std::begin(saved), std::end(saved), &ctx.r[3]);
    return result;
}

// the title's swap callback (7978 on) with {front buffer given, swaps, vertical blanks, blank last shown at, percent of
// the refresh passed, blank to show at}; it may change the last
void SwapCallback(PPCContext& ctx, uint32_t dev, bool front) {
    constexpr uint32_t kRefreshTicks = 50000000 / 60;  // time base ticks between vertical blanks
    XDK_VALUE kVblankCallback = XDK_Device_VblankCallback;
    XDK_VALUE kFlips = XDK_Device_Swaps;
    XDK_VALUE kCount = XDK_Device_VblankCount;
    const uint32_t kCallback = kVblankCallback - 4;
    const uint32_t kSwaps = kFlips - 4;
    const uint32_t kTime = kCount + 4;  // the time base at the count
    const uint32_t kShown = kCount + 8;
    uint32_t swaps = R32(dev + kSwaps) + 1;
    W32(dev + kSwaps, swaps);
    uint32_t fn = R32(dev + kCallback);
    if (!fn) return;
    static uint32_t data = mem::AllocSystem(24);
    uint32_t lock = dev + XDK_Device_VblankLock;
    uint32_t irql = CallExport(ctx, kernel::g_base, kAcquire, lock, 0);
    uint32_t count = R32(dev + kCount);
    uint64_t passed = uint32_t(ppc_timebase()) - R32(dev + kTime);
    W32(data, front);
    W32(data + 4, swaps);
    W32(data + 8, count);
    W32(data + 12, R32(dev + kShown));
    W32(data + 16, uint32_t(std::min<uint64_t>(passed * 100 / kRefreshTicks + 1, 100)));
    W32(data + 20, count);
    CallGuest(ctx, fn, {data});
    W32(dev + kShown, R32(data + 20));
    CallExport(ctx, kernel::g_base, kRelease, lock, irql);
}

// the frame rate the title's present interval gives on the console's 60 Hz
uint32_t TitleRate(uint32_t dev) {
    constexpr uint32_t kTwo = 2;    // D3DPRESENT_INTERVAL_TWO
    constexpr uint32_t kThree = 4;  // D3DPRESENT_INTERVAL_THREE
    if (XDK_Device_PresentInterval == xdk::kUnknown) return 60;
    switch (R32(dev + XDK_Device_PresentInterval)) {
        case kTwo: return 30;
        case kThree: return 20;
        default: return 60;
    }
}

}  // namespace

// (device, front buffer texture, parameters)
HLE_FUNC(D3DDevice_Swap) {
    app::WaitWhileUnfocused();
    app::SplashFirstFrame();
    app::HandoverSwap();
    DropCorners();
    if (g_backend) g_backend->WaitForGates();
    bool shown = a[1] != 0;
    {
        std::lock_guard lock(g_lock);
        // another thread may swap while the title writes them
        if (VerticesEnded(a[0])) FlushVertices(a[0]);
        UseCpuFences(a[0]);
        if (shown) {
            uint32_t front[6];
            for (uint32_t i = 0; i < 6; i++) front[i] = R32(a[1] + XDK_Texture_FetchConstant + i * 4);
            front[1] = mem::PhysicalFromVirtual(front[1] & 0xFFFFF000) | (front[1] & 0xFFF);
            Backend()->QueuePresent(front);
        }
    }
    // without g_lock, or the threads recording the next frame would stand still until the renderer is through this one
    if (shown) {
        g_backend->WaitForPresent();
        std::lock_guard lock(g_lock);
        g_backend->EndPresent();
    }
    if (XDK_Device_FlipQueue != xdk::kUnknown) SwapCallback(ctx, a[0], shown);
    app::Pace(TitleRate(a[0]));
    return 0;
}

// The library asks for room in its command ring. Nothing reads the ring, so it starts over; the fence its kick writes
// passes once the commands before it ran.
HLE_FUNC(D3D_MakeSpace) {
    constexpr uint32_t kScratchRing = 0x10000;
    uint32_t dev = a[0];
    UseCpuFences(dev);
    if (kDevRingBase != xdk::kUnknown) {
        // a device that only records command buffers has no ring: a scratch one, which nothing reads
        if (!R32(dev + kDevRingBase)) {
            W32(dev + kDevRingBase, mem::AllocSystem(kScratchRing));
            W32(dev + kDevRingSegment, kScratchRing);
        }
        uint32_t ring = R32(dev + kDevRingBase);
        uint32_t segment = R32(dev + kDevRingSegment) & ~3u;
        W32(dev + kDevRingSegmentStart, ring);
        W32(dev + kDevRingWrite, ring - 4);
        W32(dev + kDevRingSegmentEnd, ring + segment);
        W32(dev + kDevRingLimit, ring + segment - kRingReserve);
    } else {
        W32(dev + kDevRingWrite, R32(dev + kDevRingSegmentStart) - 4);
    }
    // the fence the library's kick would have written
    if (XDK_Device_KickFences == 1) W32(dev + kDevFence, R32(dev + kDevFence) + 2);
    uint32_t writeback = R32(dev + kDevWriteback);
    if (writeback) PassFence(writeback, R32(dev + kDevFence) - 2);
    return R32(dev + kDevRingWrite);
}

#ifdef SUB_D3DDevice_BeginCommandBuffer
PPC_EXTERN_FUNC(GUEST_ORIG(D3DDevice_BeginCommandBuffer));

// (device, command buffer, ...): it records from now, what it held before is gone
PPC_FUNC(GUEST(D3DDevice_BeginCommandBuffer)) {
    uint32_t dev = uint32_t(ctx.r[3]);
    uint32_t buffer = uint32_t(ctx.r[4]);
    {
        std::lock_guard lock(g_lock);
        FlushVertices(dev);
        // a recording starts with every constant dirty
        std::lock_guard loads_lock(g_loads_lock);
        g_loads[dev].clear();
        g_sent.erase(dev);
        g_predicates.erase(dev);
    }
    GUEST_ORIG(D3DDevice_BeginCommandBuffer)(ctx, base);
    std::lock_guard lock(g_lock);
    g_buffers[buffer].Clear();
}
#endif

#ifdef SUB_D3DDevice_RunCommandBuffer
// (device, command buffer, predication bits): what it recorded for those bits or for every run goes now; the library's
// packets for it go nowhere
HLE_FUNC(D3DDevice_RunCommandBuffer) {
#ifdef SUB_D3DDevice_InsertAsyncCommandBufferCall
    if ((R32(a[1]) & 0xF) == 10) {  // the resource type of an asynchronous call
        CallGuest(ctx, SYM(D3DDevice_InsertAsyncCommandBufferCall), {a[0], a[1], a[2], 0});
        return 0;
    }
#endif
    Replay(a[0], a[1], a[2]);
    return 0;
}
#endif

#ifdef SUB_D3DDevice_InsertAsyncCommandBufferCall
// Asynchronous command buffer calls: the title puts one among the device's commands before its command buffers are
// recorded. The GPU waits there until a recording thread gives them, here the render thread does.
PPC_EXTERN_FUNC(GUEST_ORIG(D3DAsyncCommandBufferCall_FixupAndSignal));
PPC_EXTERN_FUNC(GUEST_ORIG(D3DAsyncCommandBufferCall_Reset));

namespace {

constexpr uint32_t kResourceFence = 8;
constexpr uint32_t kCallInserted = 0x20;
constexpr uint32_t kCallGiven = 0x40;

struct AsyncCall {
    struct Buffer {
        std::shared_ptr<Commands> list;
        size_t size;
        std::optional<uint32_t> select;  // the insert's when not given
    };
    std::shared_ptr<gpu::Gate> given = std::make_shared<gpu::Gate>(false);
    std::vector<Buffer> buffers;  // left alone once given
};
std::unordered_map<uint32_t, std::shared_ptr<AsyncCall>> g_async;  // by the title's call, under g_lock

std::shared_ptr<AsyncCall>& AsyncCallOf(uint32_t call) {
    std::shared_ptr<AsyncCall>& c = g_async[call];
    if (!c) c = std::make_shared<AsyncCall>();
    return c;
}

}  // namespace

// (device, call, predication bits, flags)
HLE_FUNC(D3DDevice_InsertAsyncCommandBufferCall) {
    uint32_t dev = a[0];
    uint32_t call = a[1];
    uint32_t select = a[2];
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    // the commands before it kicked, so their fence passes without this call or one after it
    CallGuest(ctx, SYM(D3D_MakeSpace), {dev});
    W32(call + kResourceFence, R32(dev + kDevFence));
    std::atomic_ref<uint32_t> state(*static_cast<uint32_t*>(HostPtr(call + XDK_AsyncCall_State)));
    uint32_t before = __builtin_bswap32(state.fetch_or(__builtin_bswap32(kCallInserted)));
    // the call's fence to its buffers and what they use, which giving them does when it comes second
    if (before & kCallGiven) CallGuest(ctx, SYM(D3D_FenceAsyncCommandBuffers), {dev, call, 0, 0});
    std::shared_ptr<AsyncCall> c = AsyncCallOf(call);
    Backend()->RunAfter(c->given, [c, select, tiling = TilingNow()](gpu::Backend& renderer, uint64_t fences) {
        for (AsyncCall::Buffer& b : c->buffers) {
            RunTiling run = tiling;
            run.select = b.select.value_or(select);
            RunList(renderer, *b.list, b.size, run, fences);
        }
    });
    return 0;
}

// (call, command buffers, predication bits each, count, flags): bit 0 leaves the bits to the insert
PPC_FUNC(GUEST(D3DAsyncCommandBufferCall_FixupAndSignal)) {
    constexpr uint32_t kInsertSelects = 1;
    uint32_t call = uint32_t(ctx.r[3]);
    uint32_t buffers = uint32_t(ctx.r[4]);
    uint32_t selects = ctx.r[7] & kInsertSelects ? 0 : uint32_t(ctx.r[5]);
    uint32_t count = buffers ? uint32_t(ctx.r[6]) : 0;
    GUEST_ORIG(D3DAsyncCommandBufferCall_FixupAndSignal)(ctx, base);
    std::lock_guard lock(g_lock);
    std::shared_ptr<AsyncCall>& c = AsyncCallOf(call);
    if (*c->given) c = std::make_shared<AsyncCall>();  // given again, for the inserts from now on
    for (uint32_t i = 0; i < count; i++) {
        uint32_t buffer = R32(buffers + i * 4);
        if (!buffer) continue;
        std::optional<uint32_t> select;
        if (selects) select = R32(selects + i * 4);
        std::shared_ptr<Commands> list = TakeRecorded(buffer, select.value_or(~0u));
        if (list) c->buffers.push_back({list, list->size(), select});
    }
    *c->given = true;
    c->given->notify_all();
}

// (call, ...): waits for its last run, then it takes other buffers
PPC_FUNC(GUEST(D3DAsyncCommandBufferCall_Reset)) {
    uint32_t call = uint32_t(ctx.r[3]);
    GUEST_ORIG(D3DAsyncCommandBufferCall_Reset)(ctx, base);
    std::lock_guard lock(g_lock);
    g_async.erase(call);
}
#endif

#if HAS_D3DDevice_AsyncResourceLock && HAS_D3DDevice_AsyncResourceUnlock
// Asynchronous resource locks: the GPU waits at one until the title's threads have filled the resources and unlocked
// them, while the title goes on drawing. Here the render thread waits.
PPC_EXTERN_FUNC(GUEST_ORIG(D3DDevice_AsyncResourceLock));
PPC_EXTERN_FUNC(GUEST_ORIG(D3DDevice_AsyncResourceUnlock));

namespace {

struct ResourceLock {
    uint32_t number;
    std::shared_ptr<gpu::Gate> unlocked;
};
std::mutex g_resource_locks_lock;
std::deque<ResourceLock> g_resource_locks;  // the ones the GPU waits at, oldest first

// it and every lock before it: locks is the last one's number, above it a bit for each still locked, the last one's
// lowest
bool Unlocked(uint64_t locks, uint32_t number) {
    constexpr uint32_t kMostLocked = 32;
    uint32_t since = uint32_t(locks) - number;
    return since >= kMostLocked || !(locks >> 32 >> since);
}

}  // namespace

// (device, resource count, resources, call count, calls, flags): the lock's number in the upper half, 0 for no room
PPC_FUNC(GUEST(D3DDevice_AsyncResourceLock)) {
    constexpr uint32_t kGpuRunsOn = 4;
    uint32_t dev = uint32_t(ctx.r[3]);
    uint32_t flags = uint32_t(ctx.r[8]);
    {
        std::lock_guard lock(g_lock);
        FlushVertices(dev);
    }
    // without g_lock, it may wait for an unlock
    GUEST_ORIG(D3DDevice_AsyncResourceLock)(ctx, base);
    uint64_t id = ctx.r[3];
    if (!id || flags & kGpuRunsOn) return;
    auto unlocked = std::make_shared<gpu::Gate>(false);
    {
        std::lock_guard locks(g_resource_locks_lock);
        g_resource_locks.push_back({uint32_t(id >> 32), unlocked});
    }
    std::lock_guard lock(g_lock);
    Backend()->RunAfter(unlocked, [](gpu::Backend&, uint64_t) {});
    // the draws after its fence read the resources again
    CallGuest(ctx, SYM(D3D_MakeSpace), {dev});
}

// (device, the lock)
PPC_FUNC(GUEST(D3DDevice_AsyncResourceUnlock)) {
    uint32_t dev = uint32_t(ctx.r[3]);
    GUEST_ORIG(D3DDevice_AsyncResourceUnlock)(ctx, base);
    std::lock_guard lock(g_resource_locks_lock);
    uint64_t locks = R64(dev + XDK_Device_ResourceLocks);
    while (!g_resource_locks.empty() && Unlocked(locks, g_resource_locks.front().number)) {
        gpu::Gate& unlocked = *g_resource_locks.front().unlocked;
        unlocked = true;
        unlocked.notify_all();
        g_resource_locks.pop_front();
    }
}
#endif

#ifdef SUB_D3DDevice_SetCommandBufferPredication
PPC_EXTERN_FUNC(GUEST_ORIG(D3DDevice_SetCommandBufferPredication));

// (device, tile bits, the title's bits): what is recorded next is for runs that select one of them, both 0 for every
// run. The host draws every tile at once, so a command for some tiles is for every run.
PPC_FUNC(GUEST(D3DDevice_SetCommandBufferPredication)) {
    uint32_t dev = uint32_t(ctx.r[3]);
    uint32_t tiles = uint32_t(ctx.r[4]);
    uint32_t bits = uint32_t(ctx.r[5]);
    GUEST_ORIG(D3DDevice_SetCommandBufferPredication)(ctx, base);
    std::lock_guard lock(g_loads_lock);
    g_predicates[dev] = tiles ? 0 : bits;
    g_predicates_used.store(true, std::memory_order_release);
}
#endif

#ifdef SUB_D3DDevice_GpuLoadShaderConstantF4
// (device, stage 0 vertex 1 pixel, first register, data, float4 count): the GPU loads the constants from memory as
// it reaches this, so the draws after it read the memory as it is when they run
HLE_FUNC(D3DDevice_GpuLoadShaderConstantF4) {
    uint32_t first = std::min(a[1] * kStageRegs + a[2], 2 * kStageRegs);
    uint32_t count = std::min(a[4], 2 * kStageRegs - first);
    AddLoad(a[0], {first, count, a[3]});
    return 0;
}
#endif

#ifdef SUB_D3DDevice_GpuBeginShaderConstantF4
// (device, stage, first register, float4 count): room the title writes the constants into before its next draw, for
// the GPU to load them from
HLE_FUNC(D3DDevice_GpuBeginShaderConstantF4) {
    uint32_t first = std::min(a[1] * kStageRegs + a[2], 2 * kStageRegs);
    uint32_t count = std::min(a[3], 2 * kStageRegs - first);
    uint32_t at = mem::AllocSystem(a[3] * kRegBytes);
    if (!at) return 0;
    auto free_room = [](const uint32_t* room) {
        mem::FreeSystem(*room);
        delete room;
    };
    AddLoad(a[0], {first, count, at, 0, {new uint32_t(at), free_room}});
    return at;
}
#endif

#ifdef SUB_D3DDevice_BeginVertices
// (device, primitive, vertex count, stride): room the title writes the vertices into, 0 for none
HLE_FUNC(D3DDevice_BeginVertices) {
    uint32_t dev = a[0];
    uint32_t bytes = a[2] * a[3];
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    uint32_t room = RoomFor(dev, bytes);
    // the title's own end sets the ring write pointer to this: a dword on, so the end shows
    uint32_t ring_at = R32(dev + kDevRingWrite);
    W32(dev + kDevVerticesEnd, ring_at + 4);
    PendingVertices p;
    gpu::DrawArgs d;
    d.prim = a[1];
    d.count = a[2];
    if (gpu::g_calls) gpu::g_calls.Add("begin vertices prim %u count %u, drawn at the next call", d.prim, d.count);
    if (!Snapshot(dev, d, room, bytes, a[3], p.draw)) {
        NoteLeftOut(dev, d);
        return room;
    }
    p.buffer = RecordingTo(dev);
    p.ring_at = ring_at;
    p.data = room;
    p.bytes = bytes;
    g_pending[dev] = std::move(p);
    g_pending_count.store(g_pending.size(), std::memory_order_release);
    return room;
}
#endif

#ifdef SUB_D3DDevice_BeginIndexedVertices
// (device, primitive, base vertex, vertex count, index count, index format, stride, index room out, vertex room out):
// as BeginVertices, the title writing the indices too
HLE_FUNC(D3DDevice_BeginIndexedVertices) {
    constexpr uint32_t kIndex32 = 4;  // the format's bit for D3DFMT_INDEX32
    constexpr uint32_t kIndexAlign = 16;
    uint32_t dev = a[0];
    uint32_t stride = a[6];
    bool index32 = a[5] & kIndex32;
    uint32_t bytes = (a[2] + a[3]) * stride;
    uint32_t index_at = (bytes + kIndexAlign - 1) & ~(kIndexAlign - 1);
    uint32_t index_bytes = a[4] * (index32 ? 4 : 2);
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    uint32_t room = RoomFor(dev, index_at + index_bytes);
    W32(a[7], room + index_at);
    W32(a[8], room);
    uint32_t ring_at = R32(dev + kDevRingWrite);
    W32(dev + kDevVerticesEnd, ring_at + 4);
    PendingVertices p;
    gpu::DrawArgs d;
    d.prim = a[1];
    d.count = a[4];
    d.base_vertex = int32_t(a[2]);
    d.index32 = index32;
    // the title's own big endian indices
    d.index_endian = index32 ? 2 : 1;
    if (gpu::g_calls) gpu::g_calls.Add("begin vertices prim %u count %u, drawn at the next call", d.prim, d.count);
    if (!Snapshot(dev, d, room, bytes, stride, p.draw)) {
        NoteLeftOut(dev, d);
        return 0;
    }
    p.buffer = RecordingTo(dev);
    p.ring_at = ring_at;
    p.data = room;
    p.bytes = bytes;
    p.index_data = room + index_at;
    p.index_bytes = index_bytes;
    g_pending[dev] = std::move(p);
    g_pending_count.store(g_pending.size(), std::memory_order_release);
    return 0;
}
#endif

#ifdef SUB_D3D_WaitForGpu
// (wait state): a turn of the library's wait on a fence, which gives up once the GPU looks hung; the oldest fence
// queued passes each turn, so the wait goes on to see them and ends at its own. A fence not queued yet waits for the
// thread that kicks it, which a turn holding g_lock again and again would starve.
HLE_FUNC(D3D_WaitForGpu) {
    thread_local uint32_t passed = UINT32_MAX;
    uint32_t signals = g_signals.load(std::memory_order_acquire);
    if (signals == passed) return 1;
    if (g_backend && g_backend->FencesShut()) {
        std::this_thread::yield();
        return 1;
    }
    if (!g_backend) return 1;
    gpu::Backend::FenceWait fence;
    {
        std::lock_guard lock(g_lock);
        fence = g_backend->NextFence();
    }
    // without g_lock, which the title's other threads draw under
    g_backend->WaitForFence(fence);
    if (!fence.more) passed = signals;
    return 1;
}
#endif

// Builds whose library reads the GPU's registers itself (2417): the reads go, the rest is the library's

#ifdef SUB_D3D_SubmitIndirect
// (device, buffers, count): a segment handed to the GPU's ring and its write pointer register; nothing reads it
HLE_FUNC(D3D_SubmitIndirect) { return 0; }
#endif

#ifdef SUB_D3D_InterruptHandler
PPC_EXTERN_FUNC(GUEST_ORIG(D3D_InterruptHandler));

namespace {

// the block whose word 1 the presentation wait clears
uint32_t WaitFlag(uint32_t dev) { return R32(dev + kDevWriteback + 4); }

// the title's vertical blank callback with {vertical blanks, swaps, 0}, one interrupt at a time
void CallVblank(PPCContext& ctx, uint32_t fn, uint32_t count, uint32_t swaps) {
    static uint32_t data = mem::AllocSystem(12);
    W32(data, count);
    W32(data + 4, swaps);
    W32(data + 8, 0);
    CallGuest(ctx, fn, {data});
}

// a block of callback, count, count at the swap wait's end, swap wait, swaps (2417 to 3529)
[[maybe_unused]] void BlockVblank(PPCContext& ctx, uint32_t dev) {
    XDK_VALUE kCallback = XDK_Device_Vblank;
    const uint32_t kCount = kCallback + 4;
    const uint32_t kSwapAt = kCallback + 8;
    const uint32_t kWait = kCallback + 12;
    const uint32_t kSwaps = kCallback + 16;
    W32(dev + kCount, R32(dev + kCount) + 1);
    int32_t wait = int32_t(R32(dev + kWait));
    if (wait > 0) {
        W32(dev + kWait, uint32_t(--wait));
        if (!wait) {
            W32(WaitFlag(dev) + 4, 0);
            W32(dev + kSwapAt, R32(dev + kCount));
        }
    }
    if (uint32_t fn = R32(dev + kCallback)) CallVblank(ctx, fn, R32(dev + kCount), R32(dev + kSwaps));
}

// a queue of 16 flips {front address, due count} with its read then write index after it (7978 on): due flips leave
// it, one of no address ends the presentation wait; the display base the others set is the host's present
[[maybe_unused]] void QueueVblank(PPCContext& ctx, uint8_t* base, uint32_t dev) {
    constexpr uint32_t kSetEvent = 0x9D;  // KeSetEvent
    constexpr uint32_t kEntries = 16;
    XDK_VALUE kQueue = XDK_Device_FlipQueue;
    const uint32_t kRead = kQueue + kEntries * 8;
    const uint32_t kWrite = kRead + 4;
    XDK_VALUE kCount = XDK_Device_VblankCount;
    const uint32_t kTime = kCount + 4;  // the time base at the count
    XDK_VALUE kSwaps = XDK_Device_Swaps;
    uint32_t lock = dev + XDK_Device_VblankLock;
    uint32_t irql = CallExport(ctx, base, kAcquire, lock, 0);
    uint32_t count = R32(dev + kCount) + 1;
    W32(dev + kCount, count);
    W32(dev + kTime, uint32_t(ppc_timebase()));
    for (uint32_t read = R32(dev + kRead); read != R32(dev + kWrite); W32(dev + kRead, ++read)) {
        uint32_t entry = dev + kQueue + (read % kEntries) * 8;
        if (count < R32(entry + 4)) break;
        W32(dev + kSwaps, R32(dev + kSwaps) + 1);
        if (!R32(entry)) W32(WaitFlag(dev) + 4, 0);
    }
    if (uint32_t fn = R32(dev + XDK_Device_VblankCallback)) CallVblank(ctx, fn, count, R32(dev + kSwaps));
    if (XDK_Device_VblankEvent != xdk::kUnknown) {
        CallExport(ctx, base, kSetEvent, dev + XDK_Device_VblankEvent, 1);
    }
    CallExport(ctx, base, kRelease, lock, irql);
}

}  // namespace

// (source, device): the host's interrupt 0 is always a vertical blank, so the display status register is not read
PPC_FUNC(GUEST(D3D_InterruptHandler)) {
    constexpr uint32_t kVerticalBlank = 0;
    if (uint32_t(ctx.r[3]) != kVerticalBlank) {
        GUEST_ORIG(D3D_InterruptHandler)(ctx, base);
        return;
    }
    uint32_t dev = uint32_t(ctx.r[4]);
    if (XDK_Device_FlipQueue != xdk::kUnknown) {
        QueueVblank(ctx, base, dev);
    } else {
        BlockVblank(ctx, dev);
    }
}
#endif

#ifdef SUB_D3DDevice_InsertCallback
namespace {

struct GpuCallback {
    uint32_t fn;
    uint32_t context;
};

std::mutex g_callback_lock;
std::condition_variable g_callback_ready;
std::deque<GpuCallback> g_callbacks;
std::once_flag g_callback_thread;

// the callbacks the renderer has passed, one at a time on a thread of their own as the console's interrupt runs them
void RunCallbacks(PPCContext& ctx) {
    for (;;) {
        GpuCallback c;
        {
            std::unique_lock lock(g_callback_lock);
            g_callback_ready.wait(lock, [] { return !g_callbacks.empty(); });
            c = g_callbacks.front();
            g_callbacks.pop_front();
        }
        CallGuest(ctx, c.fn, {c.context});
    }
}

}  // namespace

// (device, hardware threads in bits 24 to 29, callback, context): the library writes packets that interrupt the CPU
// once the GPU reaches them, which no ring here reads; the callback runs once the renderer is past the commands before
// and the resolves among them the CPU reads are in memory
HLE_FUNC(D3DDevice_InsertCallback) {
    uint32_t dev = a[0];
    GpuCallback c{a[2], a[3]};
    std::call_once(g_callback_thread, [] { StartHostThread("gpu callbacks", RunCallbacks); });
    std::lock_guard lock(g_lock);
    FlushVertices(dev);
    Backend()->Run([c](gpu::Backend& b, uint64_t) {
        b.FinishCpuReads();
        {
            std::lock_guard queue(g_callback_lock);
            g_callbacks.push_back(c);
        }
        g_callback_ready.notify_one();
    });
    return 0;
}
#endif

#ifdef SUB_D3D_CreateHardwareThreads
// (device): the device as made without hardware threads, so the library hands them no work and its threads never
// read the GPU's registers; 1 as the library returns then
HLE_FUNC(D3D_CreateHardwareThreads) {
    uint32_t flags = a[0] + XDK_Device_CreateFlags;
    W32(flags, R32(flags) | XDK_Device_NoHardwareThreads);
    return 1;
}
#endif

#ifdef SUB_D3D_InitializeEngines
// (device): the library's interrupt handler is registered as the library does, the RB register copy starts clear and
// fences are the CPU's from the start
PPC_FUNC(GUEST(D3D_InitializeEngines)) {
    constexpr uint32_t kSetInterruptCallback = 0x1D5;  // VdSetGraphicsInterruptCallback
    constexpr uint32_t kRbShadow = 0x28A0;
    uint32_t dev = uint32_t(ctx.r[3]);
    if (kernel::ExportFn set = kernel::FindExport(kernel::Library::Kernel, kSetInterruptCallback)) {
        ctx.r[3] = SYM(D3D_InterruptHandler);
        ctx.r[4] = dev;
        set(ctx, base);
    }
    W32(dev + kRbShadow, 0);
    UseCpuFences(dev);  // nothing reads the rings, so the library's waits for room end at once
    ctx.r[3] = 1;
}
#endif

#ifdef SUB_D3D_SetDefaultRegisters
// (device): XDK 2417's defaults for the register copy, without its reads of the hardware's and its ring packets
HLE_FUNC(D3D_SetDefaultRegisters) {
    constexpr uint32_t kTextureFetches = 26;
    constexpr uint32_t kTextureStride = 0x18;
    constexpr uint32_t kVertexFetches = 18;
    constexpr uint32_t kVertexStride = 8;
    uint32_t dev = a[0];
    W64(dev + 0x2C98, 0xFFFFFFFFull);
    for (uint32_t i = 0; i < kTextureFetches; i++) {
        uint32_t f = dev + 0x480 + i * kTextureStride;
        W32(f, R32(f) & ~3u);
    }
    for (uint32_t i = 0; i < kVertexFetches; i++) {
        uint32_t f = dev + 0x6F0 + i * kVertexStride;
        W32(f, (R32(f) & ~3u) | 1);
    }
    W32(dev + 0x2CFC, 0x20002000);
    W32(dev + 0x2E14, 0x000FF000);
    W32(dev + 0x2DAC, 8);
    W32(dev + 0x2DC4, 0xE);
    W32(dev + 0x2E50, 0xE);
    W32(dev + 0x2E88, 2);
    W32(dev + 0x2D0C, 0x00FFFFFF);
    W32(dev + 0x2D94, 4);
    W32(dev + 0x2E00, 4);
    W32(dev + 0x2E18, 0x000FF100);
    W32(dev + 0x2E54, 0x10);
    W32(dev + 0x2D84, R32(dev + 0x2D84) | 0x80000);
    W32(dev + 0x2D88, R32(dev + 0x2D88) | 0x10000);
    for (uint32_t dirty = 0x10; dirty <= 0x30; dirty += 8) W64(dev + dirty, ~0ull);
    W32(dev + 0x28A8, 0x100);
    W32(dev + 0x28A0, 0);
    return 0;
}
#endif

// Occlusion queries count on the host; other types stay with the library
namespace {
struct Query {
    uint32_t slot;
    bool open;  // begun, not ended
};
std::unordered_map<uint32_t, Query> g_queries;               // by the library's own
std::array<uint32_t, gpu::kQuerySlots> g_query_slots = {};  // which of those has each host slot
uint32_t g_next_query_slot = 0;

// a slot each begin, from the query begun longest ago. Titles free queries and make new ones all the time, so a slot
// kept for life came to be shared
uint32_t TakeQuerySlot(uint32_t query) {
    auto known = g_queries.find(query);
    if (known != g_queries.end() && known->second.open) return known->second.slot;
    uint32_t slot = g_next_query_slot++ % gpu::kQuerySlots;
    auto last = g_queries.find(g_query_slots[slot]);
    if (last != g_queries.end() && last->second.slot == slot) g_queries.erase(last);
    g_query_slots[slot] = query;
    g_queries[query] = {slot, true};
    return slot;
}
}  // namespace

PPC_EXTERN_FUNC(GUEST_ORIG(D3DQuery_Issue));
PPC_EXTERN_FUNC(GUEST_ORIG(D3DQuery_GetData));

// (query, flags): bit 1 begin, bit 0 end
PPC_FUNC(GUEST(D3DQuery_Issue)) {
    uint32_t query = uint32_t(ctx.r[3]);
    uint32_t flags = uint32_t(ctx.r[4]);
    if (R32(query + XDK_Query_Type) != kQueryOcclusion) {
        GUEST_ORIG(D3DQuery_Issue)(ctx, base);
        return;
    }
    std::lock_guard lock(g_lock);
    // a BeginVertices draw counts in the query it was made in: a title may end its vertices inline
    FlushAllVertices();
    gpu::Backend* backend = Backend();
    if (flags & 2) backend->BeginQuery(TakeQuerySlot(query));
    auto it = g_queries.find(query);
    if (flags & 1 && it != g_queries.end()) {
        backend->EndQuery(it->second.slot);
        it->second.open = false;
    }
}

// (query, data, size, flags): S_FALSE while pending
PPC_FUNC(GUEST(D3DQuery_GetData)) {
    uint32_t query = uint32_t(ctx.r[3]);
    uint32_t data = uint32_t(ctx.r[4]);
    if (R32(query + XDK_Query_Type) != kQueryOcclusion) {
        GUEST_ORIG(D3DQuery_GetData)(ctx, base);
        return;
    }
    std::lock_guard lock(g_lock);
    auto it = g_queries.find(query);
    uint32_t samples = 0;
    bool done = it == g_queries.end() || Backend()->QueryResult(it->second.slot, samples);
    if (done && data) W32(data, samples);
    ctx.r[3] = done ? 0 : kHrPending;
}

}  // namespace d3d
