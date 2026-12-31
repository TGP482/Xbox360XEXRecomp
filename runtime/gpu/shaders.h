#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Xenos shader microcode to HLSL. Registers the HLSL reads: b0 the stage's float constants, b1 FlowConstants,
// b2 DrawConstants, b3 a VertexFetchConstant per ShaderInfo::fetches, t0 and s0 up a texture and sampler per
// ShaderInfo::textures, t0 space1 the draw's vertex bytes. SPIR-V moves them where Vulkan's sets hold them: the pixel
// stage's floats to kSpirvPixelFloats and the vertex bytes to t0 space0, both in set 0, and each stage's textures and
// samplers into set 1 (vertex) or 2 (pixel)
namespace gpu {

struct State;  // gpu/state.h

enum class ShaderStage : uint8_t { Vertex, Pixel };
// what a renderer's compiler makes of the HLSL: DXIL for Direct3D 12, DXBC for Direct3D 11, SPIR-V for Vulkan
enum class ShaderTarget : uint8_t { Dxil, Dxbc, Spirv };
constexpr size_t kShaderTargets = 3;
constexpr uint32_t kDxbcSamplers = 16;  // Direct3D 11's sampler slots per stage
constexpr uint32_t kDxbcVertexSlot = 32;  // DXBC: the vertex bytes' texture slot, past every texture
// SPIR-V bindings, as the compiler shifts each register kind: space 0 holds b from binding 0 and t, s and u past them
// (a draw's vertex bytes, a pass's views, samplers and buffers); spaces 1 up hold t from 0 and s from
// kSpirvSamplerBinding
constexpr uint32_t kSpirvPixelFloats = 6;     // the pixel stage's b0
constexpr uint32_t kSpirvVertexBinding = 16;  // t0 space0, the vertex bytes
constexpr uint32_t kSpirvPassTexture = 16;    // t0 space0 of a pass
constexpr uint32_t kSpirvPassSampler = 32;    // s0 space0 of a pass
constexpr uint32_t kSpirvPassStorage = 48;    // u0 space0 of a pass
constexpr uint32_t kSpirvSamplerBinding = 64;  // s0 of spaces 1 up
// the buffer memory exports go to: space3 of DXIL and SPIR-V, past the colour targets in DXBC
constexpr uint32_t kDxbcExportSlot = 4;

// the instruction's own filters, else the fetch constant's
inline constexpr uint8_t kFilterFromFetch = 3;
inline constexpr uint8_t kAnisoFromFetch = 7;

// a texture the shader samples: one texture and one sampler slot each
struct TextureBinding {
    uint8_t fetch = 0;      // texture fetch constant
    uint8_t dimension = 0;  // xenos::Dimension
    uint8_t mag = kFilterFromFetch;
    uint8_t min = kFilterFromFetch;
    uint8_t mip = kFilterFromFetch;
    uint8_t aniso = kAnisoFromFetch;
    bool texel_coords = false;  // some fetch of it is unnormalized
};

// a vertex fetch instruction; the draw fills its VertexFetchConstant from the declaration element naming address
struct VertexFetch {
    uint16_t address = 0;  // instruction index, what the shader container's elements name
    uint8_t fetch = 0;     // vertex fetch constant as compiled
    uint8_t dst = 0;       // register
    bool anywhere = false;  // at an index the shader computed, not its own
    // the element as the instruction itself reads it, for draws whose declaration names none: byte offset, stride and
    // VertexFetchConstant format
    uint32_t offset = 0;
    uint32_t stride = 0;
    uint32_t format = 0;
};

struct ShaderInfo {
    std::vector<TextureBinding> textures;
    std::vector<VertexFetch> fetches;
    uint32_t taps = 0;  // pixel: textures entries fetched more than once, a bit each
    uint32_t exports = 0;  // vertex: interpolators written, pixel: colour targets
    uint8_t inputs = 16;   // pixel: interpolators 0 up to this one may be read before anything writes them
    bool writes_depth = false;
    bool writes_point_size = false;  // vertex: exports a point diameter
    bool kills = false;
    bool memexport = false;  // writes guest memory, see memexport.h
    int16_t export_stream = -1;  // the float constant that says where, -1 none
    bool fetch_anywhere = false;  // vertex: a fetch reads at an index the shader computed, not its own
    // vertex: drawn tessellated, r1 holds its triangle's three indices and r0 the weights. The last of fetches is the
    // host's own then, {indices of each triangle, 12, 0, segments a side}, see kPatchShift
    bool control_points = false;
    uint32_t unknown = 0;    // instructions not understood, translated as zero
    uint64_t constants[2] = {};  // a bit per two float constants read, all when read relative
    uint64_t position[2] = {};  // vertex: of those, the ones its position may depend on
    // DXBC: each texture's sampler slot, textures of one fetch constant sharing one past kDxbcSamplers
    std::vector<uint8_t> sampler_slots;
};

struct ShaderOptions {
    // vertex: export register to interpolator, how the pixel shader links its inputs
    uint8_t export_map[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    int8_t vpos_reg = -1;  // pixel: register the shader reads VPOS and VFACE from, -1 none
    bool alpha_test = false;
    uint8_t tex_flags[32] = {};  // per ShaderInfo::textures entry, the hooks' (RenderHooks::Sampled)
    bool flat[32] = {};  // per ShaderInfo::textures entry: a 3D or stacked fetch whose texture is 2D, sampled as 2D
    bool deep[32] = {};  // per ShaderInfo::textures entry: a 2D fetch whose texture is 3D, sampled as 3D
    uint8_t gamma[32] = {};  // per ShaderInfo::textures entry: the fetched components its texture holds as gamma, a bit each
    int8_t exp[32] = {};  // per ShaderInfo::textures entry: its fetch constant's exponent adjust, the texel times 2 to it
    uint8_t biased[32] = {};  // per ShaderInfo::textures entry: the fetched components read as twice the texel less 1
    uint8_t first_mip[32] = {};  // per ShaderInfo::textures entry: the mip whose texels unnormalized fetches count in
    bool plain[32] = {};  // pixel, per ShaderInfo::textures entry: its texture is no resolve, fetched as it is
    bool half[32] = {};  // per ShaderInfo::textures entry: an integer fetch of 16 bit texels (xenos::Integer16)
    bool motion = false;  // also the previous position and a motion vector into colour target kMotionTarget
    bool sampler_heap = false;  // samplers picked from the whole heap by DrawConstants' slots
    bool title_depth = false;  // depth kept as the title writes it, for titles that keep far at 0 themselves
    bool barycentrics = false;  // pixel, DXIL or SPIR-V at ps_6_1: inputs and gradients from the triangle's vertices
    uint8_t variant = 0;  // ShaderHooks::VertexVariant's or PixelVariant's
    uint8_t trim = 0;  // TrimPair's, 0 keeps the whole interface; the size stays a multiple of 8, written as bytes
};

// what a vertex shader hands its pixel shader, the same in both: every bit of it costs on each vertex and triangle
enum : uint8_t {
    kTrimInputs = 0x1F,  // the interpolators kept plus one
    kTrimSprite = 0x20,  // keeps the sprite coordinates
    kTrimClip = 0x40,    // vertex: keeps the clip distances
};

// a vertex fetch's VertexFetchConstant format and swizzle, known when the shader is built
struct FetchLayout {
    uint32_t format = 0;
    uint32_t swizzle = 0;
    bool operator==(const FetchLayout&) const = default;
};
using FetchLayouts = std::vector<FetchLayout>;

// a vertex fetch of a shader D3D bound a declaration to: it sorts them and swizzles each as its element says
struct BoundFetch {
    uint16_t at = 0;       // instruction index
    uint16_t from = 0;     // its index in the title's files
    uint16_t swizzle = 0;  // Fetch::DstSwizzle
    uint16_t mini = 0;     // Fetch::VertexMini
};
using BoundFetches = std::vector<BoundFetch>;

constexpr uint32_t kSamplerHeapSlots = 2048;  // D3D12's most shader visible samplers
constexpr uint32_t kMotionTarget = 4;  // past the title's four


// a pixel shader's set greater (or equal) of one value against a register its last 2D fetches from a flagged texture
// wrote, or of that register against the value, after a getWeights of a flagged texture: a percentage closer filter's
// compare, as ShaderHooks::Compare sees it
struct CompareSite {
    uint32_t texture = 0;  // ShaderInfo::textures index of the fetches
    uint8_t flags = 0;     // ShaderOptions::tex_flags
    std::string sampler;
    std::string coords;  // float3, the last of those fetches' coordinates
    std::string value;   // float, what the fetched values are compared against
    bool flipped = false;  // lit where a fetched value is above value, not at or below it
};

// what a game's render hooks add to every translated shader
struct ShaderHooks {
    virtual ~ShaderHooks() = default;
    // the Draw cbuffer's line for DrawConstants::ext
    virtual std::string Constants() const { return "    float4 g_ext;\n"; }
    // after a fetch from texture i with the flags Sampled gave it: the result in ft
    virtual std::string Fetched(uint32_t /*i*/, uint8_t /*flags*/) const { return {}; }
    // a float4 in place of a CompareSite's compare, which may read g_pixel; empty keeps it
    virtual std::string Compare(const CompareSite&) const { return {}; }
    // ahead of a shader whose compare Compare replaced
    virtual std::string Helpers() const { return {}; }
    // the vertex position in pos before the host maps it
    virtual std::string Position() const { return {}; }
    // the colours in oC[0..3] before the alpha test
    virtual std::string Output() const { return {}; }
    // which version of its shaders a draw takes, 0 the console's; Vertex and Pixel write the others from its HLSL
    virtual uint8_t VertexVariant(const State&) const { return 0; }
    virtual uint8_t PixelVariant(const State&) const { return 0; }
    virtual std::string Vertex(std::string hlsl, uint8_t /*variant*/) const { return hlsl; }
    virtual std::string Pixel(std::string hlsl, uint8_t /*variant*/) const { return hlsl; }
};
inline const ShaderHooks* g_shader_hooks = nullptr;

// DXBC also reads b4, a uint4 per four textures: each texture's swizzle, 3 bits per component as the fetch
// constant numbers them, which Direct3D 11's views can't apply. layouts, one per vertex fetch, makes a shader for those
// formats alone; empty reads them from b3
std::string TranslateShader(ShaderStage stage, const uint32_t* code, size_t dwords, const ShaderOptions& opt,
                            ShaderInfo& info, ShaderTarget target = ShaderTarget::Dxil,
                            const FetchLayouts& layouts = {});

// what a pixel shader's first instruction fetches its first texture at: an interpolator and two of its components, reg
// -1 when that instruction is no such fetch. A ray tracer runs a draw's alpha test on that texture alone
struct FirstFetch {
    int8_t reg = -1;
    uint8_t x = 0;
    uint8_t y = 1;
};
FirstFetch FindFirstFetch(const uint32_t* code, size_t dwords);

// b1, shared by both stages: one bool bank of 256 and 32 loop constants (count, start, step bytes)
struct FlowConstants {
    uint32_t bools[8];
    uint32_t loops[32];
};

// b2
struct DrawConstants {
    float ndc_scale[4];   // the title's viewport over the host target, xyz
    float ndc_offset[4];  // times w
    uint32_t alpha_func;  // compare function, 0 never to 7 always
    float alpha_ref;
    float vpos_scale;  // title pixels per host pixel
    uint32_t vtx_fmt;  // PA_CL_VTE_CNTL bits 8 to 10: xy and z already divided by w, w given as w (clear: 1/w)
    float ext[4];      // the render hooks', declared by ShaderHooks::Constants
    float clip[6][4];  // the user clip planes PA_CL_CLIP_CNTL enables, 0 for the others
    int32_t base_vertex;  // added to each index before the shader sees it, as on the console
    float input_shift;    // host pixels a pixel shader reads its inputs up and left of its centre
    uint32_t resolved_ps;  // pixel textures that are resolves, a bit each
    float resolve_shift;   // host texels those are sampled back by, so a texel reads where the console's would
    uint32_t vs_samplers[32];  // each texture's sampler in the heap, with ShaderOptions::sampler_heap
    uint32_t ps_samplers[32];
    uint32_t point_ps;  // of resolved_ps, those sampled point filtered
    uint32_t wide_ps;   // of resolved_ps, upscaled colour resolves read filtered: a tap reading one smaller averages
                        // the title's texels
    float wide_scale;   // host texels per title texel of those
    uint32_t points;    // a point list drawn as quads, 6 vertices a point
    float point_size[2];   // PA_SU_POINT_SIZE diameter, title pixels
    float point_limit[2];  // PA_SU_POINT_MINMAX, the diameter a vertex shader's size is held to
    float point_ndc[2];    // clip units per title pixel
    uint32_t depth_ps;  // of point_ps, depth maps, read at the title texel's centre when turned against the screen
    float resolve_centred;  // 1 when a resolve's title texel sits centred in its host texels, so reads stay put
    float color_exp[4];  // each colour target's RB_COLOR_INFO exponent bias, its output times 2 to it
    uint32_t snap_centres;  // a w = 1 vertex on a title pixel's centre moves to the edge the console fills from
    uint32_t float10;  // colour targets drawn as 2_10_10_10_FLOAT, a bit each: their outputs keep within its range
    uint32_t blur_ps;  // of wide_ps, blurs of what such a pass drew: a tap reading 1:1 averages its title texel
    uint32_t float10_ps;  // of resolved_ps, float texels the title reads as their bits: 2_10_10_10_FLOAT's, or with
                          // ShaderOptions::half the 16 bit floats'
};

// b3, per fetch instruction
struct VertexFetchConstant {
    uint32_t address;  // byte offset of the element in vertex 0
    uint32_t stride;   // bytes
    uint32_t format;   // xenos::TexFormat, kFetchSigned, kFetchInteger, endian from bit 8, exponent adjust from bit 10
    uint32_t swizzle;  // 3 bits per component: 0 to 3 a fetched component, 4 zero, 5 one
};
enum : uint32_t { kFetchSigned = 1 << 6, kFetchInteger = 1 << 7 };

// a tessellated vertex's index: the steps from its triangle's first corner to the second, then to the third, then the
// triangle
constexpr uint32_t kPatchStepBits = 5;
constexpr uint32_t kPatchShift = 2 * kPatchStepBits;

}  // namespace gpu
