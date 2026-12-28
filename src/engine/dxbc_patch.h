// DXBC (D3D11 shader model 4 and 5 bytecode) edits for drawing a second view in the same pass: for NVIDIA's multi-view
// rendering (add_second_view) or for any GPU by instancing (add_instanced_view, below).
//
// add_second_view turns a vertex shader into one that also writes the second view's clip position, for NVIDIA's
// single-pass stereo with a full XYZW second position (NV_XYZW_RIGHT): second = (a x + b w, c y + d w, z, w) of its
// SV_Position, with (a, b, c, d) the x and y of a constant buffer's first vector (`cbSlot`, bound by the caller). That
// is quad/focus clip remap: a focus view that shares its eye's camera and differs only in the projection's x and y
// scale and offset. It also writes the viewport mask (NV_VIEWPORT_MASK): with NVAPI's independent viewport mask on,
// its low 16 bits are view 0's viewports and its high 16 bits view 1's (tests/nvapi_stereo_check.cpp, RTX 5070 Ti,
// NVAPI's second-mask semantic type isn't read for two views). The default sends view 0 to viewport 0 and
// view 1 to viewport 1 of the same target.
//
// How: every instruction that writes SV_Position is cloned to write a new temp as well (shader model 4 and 5 can't
// read an output back); before each ret the second position and the mask are written from it. The output signature
// gains the new elements after the last register, so a pixel shader linked to the original still links. The
// container's checksum is recomputed (the modified MD5 the runtime checks).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::dxbc {

// The checksum DXBC containers carry at bytes 4-19: MD5 over bytes 20 to the end, with DXBC's own final block.
void checksum(const uint8_t* data, size_t size, uint32_t (&out)[4]);
bool checksum_ok(const uint8_t* data, size_t size);
void sign(std::vector<uint8_t>& container);  // writes the checksum

inline constexpr const char* kRightSemantic = "NV_XYZW_RIGHT";
inline constexpr const char* kMaskSemantic = "NV_VIEWPORT_MASK";

struct SecondViewOptions {
    uint32_t cbSlot = 13;          // the remap's constant buffer: its first vector is (a, b, c, d)
    bool viewportMask = true;      // write NV_VIEWPORT_MASK
    uint32_t mask = 0x00020001;    // its value: view 0's viewports in bits 0-15, view 1's in bits 16-31
    // A game whose draws already hold both eyes as instances (UE's instanced stereo, ACC: eye = SV_InstanceID's lowest
    // bit): the remap is the constant buffer's first vector for even instances and its second for odd ones, each eye's
    // own (its focus view's projection). The shader must read SV_InstanceID (refused otherwise).
    bool remapByInstance = false;
    // With remapByInstance: the mask for odd instances (the right eye), 0 = `mask` for both. ACC gives each focus view
    // its own viewport (0x00020001 left, 0x00040001 right), so a scissor per view keeps an eye's geometry out of the
    // other eye's focus view (big cockpit meshes past their box spilled into the neighbour).
    uint32_t maskOdd = 0;
};

struct SecondView {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    uint32_t rightRegister = 0;     // NV_XYZW_RIGHT's output register (.xyzw)
    bool hasMask = false;
    uint32_t maskRegister = 0;      // NV_VIEWPORT_MASK's output register (.x)
    uint32_t positionRegister = 0;  // the shader's own SV_Position register
    int positionWrites = 0;         // instructions that write it (each cloned)
    uint32_t instanceRegister = 0;  // remapByInstance: SV_InstanceID's input register
};

SecondView add_second_view(const uint8_t* data, size_t size, const SecondViewOptions& options = {});

// add_instanced_view is the vendor-neutral way to the same two views (any D3D11.3 GPU that lets a vertex shader pick
// the viewport: D3D11_FEATURE_DATA_D3D11_OPTIONS3::VPAndRTArrayIndexFromAnyShaderFeedingRasterizer). The caller draws
// every draw with twice its instances; the converted shader takes view = SV_InstanceID & 1 and, for any use of the
// instance it had, the game's own instance SV_InstanceID >> 1 (per-instance vertex data needs its step rate doubled in
// the input layout, which is the caller's). View 0 writes SV_Position exactly as before, view 1 the clip remap of it
// (cbSlot's first vector, as add_second_view); SV_ViewportArrayIndex = view, so view 0 lands in viewport 0 and view 1
// in viewport 1.
//
// How: every instruction that wrote SV_Position writes a new temp instead; before each ret SV_Position is that temp or
// its remap, chosen by the view (movc), and the viewport index is written. SV_InstanceID joins the input signature after
// its last register if the shader didn't read it (a system value: the input layout needn't change); a shader that did
// reads the halved one from a temp. SV_ViewportArrayIndex joins the output signature after its last register (a pixel
// shader linked to the original still links). The SFI0 chunk gains the feature's flag, as the compiler sets it.
inline constexpr const char* kViewportIndexSemantic = "SV_ViewportArrayIndex";
inline constexpr const char* kInstanceIdSemantic = "SV_InstanceID";
inline constexpr uint64_t kRequiresViewportIndexFromAnyShader = 0x2000;  // SFI0: ..._FROM_ANY_SHADER_FEEDING_RASTERIZER

struct InstancedViewOptions {
    uint32_t cbSlot = 13;  // the remap's constant buffer: its first vector is (a, b, c, d)
    // A game whose draws already hold both eyes as instances (UE's instanced stereo, ACC): its eye = its own instance
    // (SV_InstanceID >> 1) & 1; view 1's remap is the constant buffer's vector [eye] and its viewport 1 + eye (each
    // focus view its own viewport and scissor, as NVIDIA's twins with SecondViewOptions::maskOdd).
    bool remapByInstance = false;
};

struct InstancedView {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    uint32_t positionRegister = 0;  // the shader's SV_Position output register
    int positionWrites = 0;         // instructions that wrote it (each redirected)
    uint32_t viewportRegister = 0;  // SV_ViewportArrayIndex's output register (.x)
    uint32_t instanceRegister = 0;  // SV_InstanceID's input register (.x)
    bool hadInstance = false;       // the shader read SV_InstanceID itself
    int instanceReads = 0;          // its instructions reading it (now the halved one)
};

InstancedView add_instanced_view(const uint8_t* data, size_t size, const InstancedViewOptions& options = {});

// add_focus_mip_bias is for DLSS super resolution on a focus view drawn in its eye's pass (either way above: view 1 in
// its own viewport of the same target). DLSS wants textures sampled with a negative mip bias where it upscales, but one
// draw draws both views through the same sampler, so the bias comes from the pixel shader: its plain samples (sample,
// with or without offsets) become sample_b with a bias of the constant buffer's second vector's x inside the rectangle
// of its first vector (x0, y0, x1, y1 in target pixels: the focus view's viewport) and its y outside it (the eye view's
// own; 0 samples as before). NVIDIA's DLSS guide (3.5): bias = log2(render width / output width) - 1, so -1 under DLAA.
// Depth compares (shadows), explicit LODs, gradients, gathers and the shader's own sample_b stay as they are.
//
// Needs SV_Position in the input signature (LMU's scene pixel shaders have it, mostly without reading it: the
// declaration is added then). How: before the first instruction the bias goes into a new temp (ge and lt against the
// rectangle, and-ed together, then a movc of the two biases); each sample's opcode becomes sample_b with that temp's x
// as its last operand. Checked on a WARP device and on LMU's 133 scene pixel shaders (tests/dxbc_patch_test.cpp).
// add_eye_march: UE's deferred light pixel shader ray-marches its contact shadows in screen space. For a focus view
// drawn with the eye's View laid out around it, the march's reads (sample_l at a computed position from the depth and
// GBuffer slots `from`) move to the slots `to`, where the caller binds the EYE's own textures, and its screen-position
// bias (cb`cbFrom`[`cbRegister`], UE's ScreenPositionScaleBias) is read from cb`cbTo`, the eye's own View: the focus
// pixel's contact shadows marched over the eye's whole depth, as the periphery's (ACC).
struct EyeMarchOptions {
    uint32_t from[3] = {2, 3, 4};
    uint32_t to[3] = {20, 21, 22};
    uint32_t cbFrom = 0, cbRegister = 66, cbTo = 12;
};
struct EyeMarch {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int marchReads = 0;  // sample_l reads moved to the eye's textures
    int biasReads = 0;   // screen-position bias reads moved to the eye's View
};
EyeMarch add_eye_march(const uint8_t* data, size_t size, const EyeMarchOptions& options = {});

struct FocusMipBiasOptions {
    uint32_t cbSlot = 13;  // (x0, y0, x1, y1), then (focus view's bias, eye view's bias, -, -)
    // Only the samples whose results reach a discard (UE's opacity mask, clip()): alpha-tested leaves and fences cut at
    // the eye's mip level in the focus view, their colour and normals left sharp (ACC).
    bool discardOnly = false;
};

struct FocusMipBias {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    uint32_t positionRegister = 0;  // SV_Position's input register
    bool positionRead = false;      // the shader declared it itself
    int samples = 0;                // sample instructions now biased
    int leftAlone = 0;              // other sample kinds left as they were
};

FocusMipBias add_focus_mip_bias(const uint8_t* data, size_t size, const FocusMipBiasOptions& options = {});

// add_pixel_position_remap is for a scene draw's focus view drawn in its eye's pass (ACC's MVR): a pixel
// shader that works out its world position from SV_Position with its View's SvPositionToTranslatedWorld (UE's landscape
// and others) gets the eye's matrix, so for the focus view's pixels SV_Position must say where that point is on the
// EYE's screen. The twin reads SV_Position through a temp: inside rectangle k (cb[cbSlot][2k] = x0, y0, x1, y1) its x
// and y become xy * cb[2k+1].xy + cb[2k+1].zw (z and w, the same in both views, stay); elsewhere as it was. Two
// rectangles: the two focus views beside each other. A read with an operand modifier (-v, |v|, -|v|) keeps it, on
// the temp.
struct PixelPositionRemapOptions {
    uint32_t cbSlot = 12;
};
struct PixelPositionRemap {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int reads = 0;  // SV_Position reads now from the remapped temp
};
PixelPositionRemap add_pixel_position_remap(const uint8_t* data, size_t size, const PixelPositionRemapOptions& options = {});

// add_own_pixel_loads is for a scene draw's focus view in its eye's pass (the SCS games): a pixel shader that
// reads the target's own lit image and G-buffer at its pixel through a texel it computes from an interpolant: the
// vertex shader's projected position (x: w, yz: screen 0..1 times w), divided by its w and scaled by constants
// (normalized_to_texture, viewport_size) into a texel, then `ftoi` and `ld`. With both views drawn in one pass the
// interpolants are the eye's (NVIDIA's multi-view shares every output but the position), so the focus view's pixels
// read the eye's corner at the periphery's resolution: ATS's regulatory and warning signs a mosaic in the focus box,
// following the periphery's size (RenderDoc, ats_signs_frame3536: PS 10395's ld at the eye's texel). The texel those
// loads want is the pixel being drawn, in either view (the eye's corner and the focus region sit where the targets'
// own pixels are), so that `ftoi` reads SV_Position.xy instead.
//
// Matched strictly: `div rA.ab, vN.ab', vN.c` (an interpolant's two components over a third of the same one), then only
// `mul`s of rA.ab by other values, then `ftoi rB.xy, rA.ab` whose rB is an `ld`'s coordinate before rB is written again.
// Anything else touching rA.ab first (an add: a refraction offset) drops the match. Needs SV_Position in the input
// signature (declared when the shader didn't read it). Everything else stays as the shader had it.
// add_eye_trace: UE's translucency (TranslucentBasePass) traces its own screen-space reflections: the pixel's world
// position and reflected end point projected by the View (TranslatedWorldToClip), marched over the HZB through
// HZBUvFactorAndInvFactor, the hit reprojected (ClipToPrevClip) into last frame's colour through
// PrevScreenPositionScaleBias, faded at the screen's edges. In a focus view that trace stays inside the focus box: rays
// leave it before reaching what the glass reflects, which then falls back to the reflection probes ("frosted" glass in
// the focus views, glossy in the periphery: ACC). This twin runs that trace block (the `if` block holding
// the first read of cb`paramsSlot`[`paramsRegister`]) on other slots: every constant buffer and texture it reads moves
// to a free slot, where the caller binds the EYE's own (its View, its translucency parameters, its HZB and history), so
// the focus pixel's reflection is traced over the eye's whole image, as the periphery's. Its result (a colour mixed
// into the shading) and everything outside the block stay the focus view's.
struct EyeTraceOptions {
    uint32_t paramsSlot = 3, paramsRegister = 135;
    uint32_t firstFreeCb = 8;        // the moved constant buffers go to the free slots from here (up to 13)
    uint32_t firstFreeResource = 64;  // and the moved textures from here (up to 127)
};
struct EyeTrace {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    std::vector<std::pair<uint32_t, uint32_t>> cbs;        // constant buffer slot -> its slot in the block
    std::vector<std::pair<uint32_t, uint32_t>> resources;  // texture slot -> its slot in the block
    int blockInstructions = 0, operandsMoved = 0;
};
EyeTrace add_eye_trace(const uint8_t* data, size_t size, const EyeTraceOptions& options = {});

// add_ms_dims is for a texture made wider than the game asked (engine/texture_widen.h): a pixel shader that asks a
// multisampled texture its size (resinfo, any return type: float, _uint, _rcpFloat, on a Texture2DMS or
// Texture2DMSArray: HLSL's GetDimensions) and scales a coordinate by it reads the widened size and lands elsewhere
// (Assetto Corsa's depth copy: resinfo_uint on t1, times TEXCOORD, ftoi, ldms). The twin keeps every resinfo and then
// overwrites the components that came from the width and height with constants of the constant buffer at `cbSlot`:
// row `firstRow + t` for texture register t holds (width, height as uint, 1 / width, 1 / height as float), each
// return type reading its own (_uint the uints, float the uints converted, _rcpFloat the floats), through the same
// swizzle; the other components (array size, mip count) stay as resinfo answered. sampleinfo and everything else are
// untouched. Refused when the shader declares that constant buffer slot, or isn't a pixel shader; "no resinfo on a
// multisampled texture" for a shader without the pattern (then `reads` 0).
struct MsDimsOptions {
    uint32_t cbSlot = 12;
    uint32_t firstRow = 4;  // after the pixel-position remap's four rows (sqvfr::MultiViewPixelConstants)
};
struct MsDims {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int reads = 0;                  // resinfo instructions on multisampled textures (found even when refused)
    uint32_t registers[4] = {};     // the texture registers they ask (bit t % 32 of registers[t / 32])
    uint32_t rows = 0;              // the constant buffer's rows the twin declares (firstRow + the highest register + 1)
};
MsDims add_ms_dims(const uint8_t* data, size_t size, const MsDimsOptions& options = {});

// add_sample_scale is for a multisampled texture made wider than the game asked (engine/texture_widen.h) that a pixel
// shader declares as a plain Texture2D and samples by normalized coordinates (Assetto Corsa's side passes: sample_l at
// TEXCOORD on a Texture2D the game binds a Texture2DMS view to): the hardware reads such a view as a 2D texture of the
// REAL width, so UV 0..1 spans the room too and the eye arrives squeezed. The twin multiplies the address of every
// sample and gather on a Texture2D register t (sample, sample_b, sample_l, sample_c, sample_c_lz, gather4, gather4_c,
// gather4_po, gather4_po_c) by row `firstRow + t` of the constant buffer at `cbSlot` (x, y the scale; z, w 1) through a
// temp of its own, so texel coordinates and filter weights are the asked texture's. Texel offsets (in texels) and the
// implicit gradients follow. Refused: not a pixel shader; no such sample ("no sample on a Texture2D"); sample_d on a
// Texture2D register (explicit gradients not scaled); a resource indexed at run time; the slot declared; an instruction
// grown past its length field. `samples` the instructions changed (found even when refused), `registers` their
// Texture2D registers (bit t % 32 of registers[t / 32]).
struct SampleScaleOptions {
    uint32_t cbSlot = 12;
    uint32_t firstRow = 132;  // after the MS-dims rows (sqvfr::MultiViewPixelConstants: 4 + 128)
};
struct SampleScale {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int samples = 0;
    uint32_t registers[4] = {};
    uint32_t rows = 0;  // the constant buffer's rows the twin declares (firstRow + the highest register + 1)
};
SampleScale add_sample_scale(const uint8_t* data, size_t size, const SampleScaleOptions& options = {});

// The texture registers (t#) a shader declares, any kind (dcl_resource of any dimension, raw and structured buffers),
// and those declared Texture2DMS / Texture2DMSArray: bit t % 32 of word t / 32. `ok` false: the program couldn't be
// walked, or declares a register past t127 or one it indexes as a range (nothing known then).
struct ShaderResources {
    bool ok = false;
    uint32_t declared[4] = {};
    uint32_t multisampled[4] = {};
};
ShaderResources shader_resources(const uint8_t* data, size_t size);

struct OwnPixelLoads {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int loads = 0;  // ftoi coordinates now taken from SV_Position
};
OwnPixelLoads add_own_pixel_loads(const uint8_t* data, size_t size);

// add_slot_output is for other cars' motion vectors (docs/recon-lmu.md "stage 3"): a pixel shader that also writes, to
// render target `reg` (SV_Target1 by default, a uint), the first element of a uint buffer at `srvSlot`: the draw's car
// part slot, bound per draw by the caller (unbound: 0, none). Everything the shader wrote it still writes.
//
// How: dcl_resource_buffer (uint) t<srvSlot> and dcl_output o<reg>.x join the declarations, and before the first
// instruction ld o<reg>.x, l(0, 0, 0, 0), t<srvSlot>.xxxx (an output written once and never again: SM4/5 keep it). The
// output signature gains SV_Target<reg> (uint, x) after its last element. Refused when the shader already has that
// output or declares that resource, or isn't a pixel shader.
//
// With `normalReg` (LMU's night car lighting, games/lmu/car_light.h): the surface normal the vertex shader handed on also
// goes to render target `normalReg` (float4: xyz * 0.5 + 0.5, w 1), taken from the .z of the inputs whose semantics are
// TEXCOORD<normalFirst>, +1, +2 (LMU's tangent frame rows: tangent, binormal, normal as columns; vertex_normal_rows
// says which vertex shaders write it that way). When the shader lacks those inputs (or doesn't declare their z), the
// slot alone is added and `normal` stays false.
//
// With the normal, `aoResource` (a texture register; ~0u none): the shader's own baked ambient occlusion goes to the
// normal's w, component `aoComponent` of the first sample of that texture, copied right after it (w is 1 before, so
// a path that doesn't sample it keeps 1).
struct SlotOutputOptions {
    uint32_t srvSlot = 127;
    uint32_t reg = 1;
    uint32_t normalReg = ~0u;  // ~0u: no normal output
    uint32_t normalFirst = 2;
    uint32_t aoResource = ~0u;
    uint32_t aoComponent = 1;
    // With the normal, `detailReg` (a render target; ~0u none) and `detailResource` (a texture register): the direction
    // the shader looks its first sample of that texture up with (LMU: the ambient cube map, irradDiffuse, with the
    // normal its normal maps bent), as it is (any length: a float target), copied right before that sample (its result
    // may land in the coordinate's register); until then the vertex shader's normal, as it is (a path without the sample
    // keeps that).
    uint32_t detailReg = ~0u;
    uint32_t detailResource = ~0u;
};

struct SlotOutput {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    bool normal = false;  // the normal output was added
    bool ao = false;      // and the baked ambient occlusion in its w
    bool detail = false;  // and the bent normal at detailReg
};

SlotOutput add_slot_output(const uint8_t* data, size_t size, const SlotOutputOptions& options = {});

// add_screen_mark is for a screen the game draws into as it runs (a car's dash: engine/screen_changes.h): a slot twin
// (add_slot_output's) that also marks, in its slot word, the pixels where the screen's content changed since the frame
// before. At each sample of a Texture2D (sample, sample_b, sample_l) the twin looks up the change mask bound at
// `maskResource` with the sample's own coordinates and sampler, `lodBias` mips coarser (negative: finer; -1 by default:
// half a pixel's footprint, measured best for still text beside a change: tests/ngx_dash_check.cpp; at a site with a
// texel offset, at the game's own mip, where the offset means the same texels), when that texture's register is the one
// a uint buffer at `selectorResource` names (its first element; any other value: no look). Above `threshold`, `markBit`
// is ORed into the slot word. The slot word is kept in a temp from the slot's load on and written to o<slotReg>.x before
// each ret; the shader's colour and everything else it writes stay as they were. Refused: not a pixel shader, no slot
// load (o<slotReg>.x written once by an ld), no such sample, the mask's or the selector's register declared, shader
// model 5.1. Other samples of a 2D texture (sample_d, comparisons, gathers) mark nothing (`leftAlone`).
struct ScreenMarkOptions {
    uint32_t slotReg = 1;
    uint32_t maskResource = 126;
    uint32_t selectorResource = 125;
    uint32_t markBit = 0x8000;
    float threshold = 0.002f;
    float lodBias = -1.0f;
};
struct ScreenMark {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int sites = 0;           // samples now also looking the mask up
    int leftAlone = 0;       // other samples of a 2D texture
    int offsetSites = 0;     // sites with a texel offset (looked up at the game's own mip)
    uint32_t registers = 0;  // bit t: texture register t (t0-t31) has a site
    uint8_t samplers[32];    // per texture register, the sampler its first site uses (0xff: none)
};
ScreenMark add_screen_mark(const uint8_t* data, size_t size, const ScreenMarkOptions& options = {});

// A vertex shader that writes a normal's world-space x, y, z into the .z of its outputs TEXCOORD<first>, +1, +2 (one
// register's x, y, z each: `mov o5.z, r3.x`, `mov o6.z, r3.y`, `mov o7.z, r3.z`), the layout add_slot_output's
// normal reads. False: another layout, or not a vertex shader.
bool vertex_normal_rows(const uint8_t* data, size_t size, uint32_t first = 2);

// How many vectors (16 bytes) of the constant buffer in `slot` the shader declares; 0: none, or not a shader. What lies
// past that in a bound range is not the shader's (a pooled buffer's leftovers).
uint32_t constant_buffer_vectors(const uint8_t* data, size_t size, uint32_t slot);
// The rows of constant buffer slot the program reads by a fixed index (bit r % 64 of rows[r / 64], rows below 4096);
// rows read only through a relative index (an array: cb0[r0.x + 33]) aren't set. False: the program couldn't be read.
bool constant_buffer_static_rows(const uint8_t* data, size_t size, uint32_t slot, uint64_t (&rows)[64]);
// The rows of that slot the program reads by a fixed index with three or four distinct components in one operand
// (cb0[6].xyzx: a colour, a direction), as opposed to a scale pair's .xy / .zw or a single component. ATS's material
// shaders multiply their albedo by such a tint, which can sit right before the scene's viewport size (the violet flash,
// a white tint taken for normalized_to_texture). False: the program couldn't be read.
bool constant_buffer_colour_rows(const uint8_t* data, size_t size, uint32_t slot, uint64_t (&rows)[64]);

// add_position_remap is for a full-screen pass drawn again over a region of its screen (the SCS focus view): a vertex
// shader whose vertex position input v<reg>.xy (0..1 over the screen) reads instead v.xy * s + o, with (s, o) the
// first vector of constant buffer `cbSlot` (xy: s, zw: o), so everything the shader derives from it (clip position,
// texture rectangle, screen pixels) is the region's. Only a shader whose every read of v<reg> is one of three shapes is
// converted, so the caller knows what each derived value is:
//   - the clip position: mad r, v.x|y, l(2), l(-1) (immediates);
//   - a rectangle: mad r, v, cb0[k], cb0[k] (one row k: xy offset, zw scale) -> rectRow;
//   - screen pixels: mul r, v, cb0[s] (one row s: the viewport size) -> sizeRow.
// Anything else (another use, a relative index, an index range over the input) is refused.
struct PositionRemapOptions {
    uint32_t inputRegister = 0;
    uint32_t cbSlot = 12;
};
struct PositionRemap {
    std::vector<uint8_t> bytecode;  // empty when not converted (`error` says why)
    std::string error;
    int rectRow = -1, sizeRow = -1;  // -1: none
};
PositionRemap add_position_remap(const uint8_t* data, size_t size, const PositionRemapOptions& options = {});

// What a vertex or pixel shader's bytecode does, from one walk of its instructions (sqvfr::kMultiViewFact* bits of
// mod_multi_view.hpp: resinfo on any / on a multisampled texture, sampleinfo, samplepos, ld, ld2dms, a load with an
// immediate texel offset, sample / gather, a pixel shader's SV_Position input; kMultiViewFactVertex for a vertex
// shader). 0 when the bytecode can't be walked (not DXBC, no program, another stage); kMultiViewFactExamined otherwise.
uint32_t shader_facts(const uint8_t* data, size_t size);

// make_input_echo (appended 2026-12-08, Assetto Corsa's input layouts made before the layer loaded): a vertex shader
// that writes every input the given vertex shader reads from its input layout (its input signature's elements that
// aren't system values: SV_VertexID / SV_InstanceID come from no buffer) to an output of its own, bit for bit (`mov`),
// element k to ECHO<k> in register k with the element's own components; for stream output (`fields`: the declaration's
// entries in order, `stride` the bytes a vertex writes). Its input signature is the given shader's, so any input layout
// the given shader can draw with links to it. D3D11 can't say what a layout made before its device was seen holds; drawn
// with that layout, one vertex at instance offsets 0, 1 and 65537 and every vertex buffer slot reading a pattern, the
// echo's three outputs differ exactly where the shader reads per-instance data (sqvfr::kMultiViewInputEcho*).
struct InputEchoField {
    uint32_t semanticIndex = 0;  // ECHO<semanticIndex>
    uint8_t startComponent = 0, componentCount = 0;
};
struct InputEcho {
    std::vector<uint8_t> bytecode;  // empty: nothing to echo (readsNothing) or refused (`error`)
    std::string error;
    bool readsNothing = false;      // a vertex shader that reads no input from its layout (only system values, or none)
    std::vector<InputEchoField> fields;
    uint32_t stride = 0;            // bytes per vertex streamed out
};
InputEcho make_input_echo(const uint8_t* data, size_t size);

}  // namespace simqvfr::dxbc
