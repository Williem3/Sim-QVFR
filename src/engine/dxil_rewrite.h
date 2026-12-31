// DXIL (D3D12 shader model 6) edits by signature semantics: a game's own stereo draws widened to four views (both eyes
// and both focus views) without knowing the game's constants. Game-agnostic: every transform keys on the shader's
// signature (SV_InstanceID, SV_ViewportArrayIndex, SV_Position), never on a game's buffers or rows.
//
// How: dxcompiler.dll disassembles the container's DXIL part to LLVM IR text, a transform edits that text, IDxcAssembler
// builds a new container from it (signature, PSV0 and feature parts regenerated from the module's metadata) and
// dxil.dll's validator checks and signs it (the retail hash). Without dxil.dll the container can carry the BYPASS hash
// instead (16 bytes of 0x01; the D3D12 runtime takes it from Agility SDK 1.615 on, when
// D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED says so), unvalidated.
//
// A transform either edits every place it needs or refuses with a reason: never a partial edit.
//
// The remap constants (a constant buffer the transforms declare at b<reg> space<space>, default b0 space999, which the
// caller binds; its root signature gains that parameter), float4 rows:
//   0: the left eye's focus clip remap   (scale.x, scale.y, offset.x, offset.y): clip.xy' = clip.xy * scale + offset * w
//   1: the right eye's
//   2: the left focus view's pixel map    (focusOrigin.x, focusOrigin.y, eyeOrigin.x, eyeOrigin.y)
//   3: the left focus view's inverse scale (invScale.x, invScale.y, unused, unused)
//   4, 5: the right focus view's, as 2 and 3
//   3.z: behind a view-instanced twin (kStereoToQuadViewId), the x where the right focus view starts in slice 1
//   3.w, 5.w: the focus views' store scale, x and y (focus screen masks: their reads and the mask producer's): a UV over
//      the eye atlas times it is the UV over the store the focus views are read from. 1 in slice 1 (the atlas's own
//      size); the atlas's size over the focus texture's (2 x focusW, focusH) in one of its own
//      (ace_multiview_focus_textures). Integer loads at pixel coordinates need none (same pixels in both).
//   6: x the focus pass flag (Options::focusFromFlag: a per-eye draw made again with 1; else unused); y, z (Options::
//      mipBias) the mip levels added to the eyes' (y) and the focus views' (z) implicit-LOD texture samples; w (Options::
//      arrayIndex) the focus views' array slice: 1 in the targets' slice 1, 0 in a focus texture of one slice of their
//      own (ace_multiview_focus_textures). A focus vertex writes SV_RenderTargetArrayIndex = focus x (w != 0).
//   7: (focus screen masks only: Options::screenMasks or maskProducer) the atlas size (x, y), and the mask slots
//      resolved this frame (z: their bits, as a float's bit pattern; w: a mask producer's bindings, by their place in
//      producerMapped, the caller found aren't room textures at its draw: read at the eye-atlas UV, as a bit pattern)
//   8-15: (screenMasks) the index value each resolved slot was resolved for, at uint `slot`: a draw whose own
//      index differs (another pass, a mirror) reads the game's mask
// A per-eye pipeline (kPerEyeToPair) reads rows 0, 2 and 3 only: the caller binds a view of the buffer whose rows hold
// that draw's eye. A view-instanced twin (kStereoToQuadViewId) reads rows 0 and 1; its pixel shader 2-5.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::dxil {

// Duplicate the recognized scatter store to the private UAV. Refuse unknown shader layouts.
std::vector<uint8_t> fog_mirror_cs(const uint8_t* data, size_t len, uint32_t original, uint32_t extra, uint32_t depth,
                                   uint32_t reg, uint32_t space, std::string& error);

inline constexpr uint32_t kRemapSpace = 999;
inline constexpr uint32_t kRemapRegister = 0;
inline constexpr uint32_t kRemapRows = 7;
inline constexpr uint32_t kRemapBytes = kRemapRows * 16;
// Focus screen masks: row 7 declared too (kRemapBytes + 16), a table of kMaskSlots SRVs at t0 space maskSpace.
inline constexpr int kMaskRow = 7;
inline constexpr int kMaskValueRow = 8;  // rows 8-15: 32 index values
inline constexpr uint32_t kMaskRows = 16;
// A mask producer's twin: row 15.zw = 1 - the live region's share (x, y) for its reads left at the eye-atlas UV (a
// texture of the eyes' that isn't remade for the focus views: drawn packed into the region while live); 0 at the
// launch size (the read as before). The producer's own rows (per_eye_producer_cbv) read no mask slot there.
inline constexpr int kProducerLiveRow = 15;
// The focus twins' screen-tile lookups (Options::screenTiles): row 14 = the eye's launch width, live width, launch
// height, live height in pixels (whole numbers as floats); 0 at the launch size or with the key off (the lookup as
// before). Rows 8-15 hold the mask slots' values only up to slot kMaskSlots - 1 (rows 8 and 9): row 14 is free.
inline constexpr int kTileLiveRow = 14;
// The focus twins' screen reads by an index (Options::screenReads): row 15.xy = 1 - the live share (x, y), its own
// switch beside the masks' 15.zw (ace_multiview_live_read_fix); 0 at the launch size or with the key off.
inline constexpr int kReadLiveRow = 15;
// The sky eye fix (Options::skyEye): rows 10-11 the left eye's remap of its screen UV, 12-13 the right eye's
// (a, b, c, d), (e, f, g, h): u' = (a u + b v + c) / (g u + h v + 1), v' = (d u + e v + f) / the same; a per-eye
// twin reads 10-11 (the draw's eye). a = 0: the game's read. Rows 10-13 hold no mask slot's value (kMaskSlots 8).
// With both a's 0, rows 11 and 13 may hold the sky's own map's index pairs instead (Options::skyOwnMap).
inline constexpr int kSkyRow = 10;
// (8: a few masks a game reads by index, each frame slot's table small enough to share a heap tail with the post
// stage's remade tables: a game's heap near the device's limit leaves a tail of a few hundred slots)
inline constexpr uint32_t kMaskSlots = 8;
inline constexpr uint32_t kMaskSpace = 998;

enum class Transform {
    kNone,  // the round trip only: disassembled and assembled again unchanged
    // A stereo vertex shader (reads SV_InstanceID, writes SV_ViewportArrayIndex; eye = instance & 1) drawn with twice
    // the instances (instance doubling): the original code sees id >> 1 (its eye and any object index as the game
    // computed them); focus = id & 1; a focus instance's SV_Position.xy is remapped with its eye's row and its viewport
    // index gains 2 (viewports 2 and 3: the focus views). The twin's input layout doubles each per-instance element's
    // step rate (step rate 0 stays 0); StartInstanceLocation stays the game's (it offsets the fetch, not the id).
    kStereoToQuad,
    // A per-eye vertex shader (no SV_ViewportArrayIndex) drawn with twice the instances: the original code sees id >> 1;
    // focus = id & 1 is written to SV_ViewportArrayIndex (viewport 0: the eye, 1: its focus view), row 0's remap.
    kPerEyeToPair,
    // A pixel shader that reads SV_Position: SV_ViewportArrayIndex read too; in a focus view (index >= firstFocusViewport)
    // SV_Position.xy is mapped back to its eye's pixels: eyeOrigin + (pos.xy - focusOrigin) * invScale.
    kPixelFocusToEye,
    // A stereo vertex shader (as kStereoToQuad's) in a pipeline with D3D12 view instancing, 2 view instances: view 0 is
    // the game's draw unchanged, view 1 its focus views. The game's code, instances and SV_ViewportArrayIndex stores stay
    // as they are (the pipeline's view instance location for view 1 adds the focus viewports' offset and slice 1); only
    // SV_Position.xy is remapped where SV_ViewID != 0, with its eye's row (eye = SV_InstanceID & 1). One draw, four views,
    // ExecuteIndirect's GPU-written counts untouched. No output is added (viewOutput doesn't apply): kPixelFocusToEye
    // behind it reads SV_ViewID itself (view 1: a focus view) and takes the right eye from SV_Position.x >= row 3.z.
    kStereoToQuadViewId,
    // A shader that makes a float divisor from a uint constant (uitofp of a cbuffer load, used only as fdiv's divisor:
    // 1 / size): those divisors from row divRow's components divComps read divSrcRow's same components instead; every
    // other use of the row (a bound test) stays. Keyed by a game's fingerprint (its caller's rule), not by semantics:
    // live eyes' histogram, whose flags uv must stay over the launch size while its bound test takes the region's.
    kDivisorFromRow,
};

enum class Hash {
    kValidator,  // dxil.dll validates and signs; refused without it
    kBypass,     // the BYPASS hash, not validated (validated as well when dxil.dll is there)
};

struct Options {
    Transform transform = Transform::kNone;
    Hash hash = Hash::kValidator;
    uint32_t space = kRemapSpace;
    uint32_t reg = kRemapRegister;
    uint32_t firstFocusViewport = 2;  // kPixelFocusToEye: 2 behind a kStereoToQuad shader, 1 behind kPerEyeToPair
    // kPixelFocusToEye: the (rewritten) vertex shader the pixel shader is linked to, whose output signature places
    // SV_ViewportArrayIndex; the pixel shader's input takes the same register and component. Null: its first free row.
    const uint8_t* linkedVs = nullptr;
    size_t linkedVsSize = 0;
    // The vertex transforms: focus from row 6.x (1 in the focus pass, the draw made twice by the caller) instead of from
    // the instance's bits; the game's instances are then left as they are (no doubled instances, no step-rate edit).
    bool focusFromFlag = false;
    // The vertex transforms: SV_RenderTargetArrayIndex = focus x (row 6.w != 0) too (the focus views in the targets'
    // second slice, or slice 0 of a focus texture of their own when 6.w is 0).
    bool arrayIndex = false;
    // The vertex transforms: the view (0-3: eye + 2 x focus; per-eye: focus) also written to a plain nointerpolation
    // output SQVFR_VIEW at row max(viewRow, its first free output row), which kPixelFocusToEye then reads (its
    // SV_ViewportArrayIndex register may hold a rasterizer value in the pixel shader, e.g. SV_IsFrontFace).
    bool viewOutput = false;
    int viewRow = 0;
    // The shader's dx.valver newer than dxil.dll's validator: lowered to the validator's (a test of an older DXC) instead
    // of refused.
    bool lowerValidatorVersion = false;
    // kPixelFocusToEye, focus screen masks (reads of a screen-space mask): a texture read at SV_Position.xy / k (or
    // x k) through a bindless handle whose index is a constant-buffer value, in a focus view whose slot row 7 says is
    // resolved, reads our table instead (slot mask_slot(buffer, register, component) at t0 space maskSpace, a view of
    // the same texture's slice 1) at the unmapped SV_Position with the shader's own k; elsewhere the game's read.
    bool screenMasks = false;
    // kPixelFocusToEye, the mask producer (producer_shape): in a focus view each read at TEXCOORD x k + c (eye-atlas UV)
    // goes to the focus view's own UV in slice 1 (rows 2-5's pixel map, row 7.xy the atlas size); TEXCOORD itself, and
    // with it the world position rebuilt from it, stays the eye's. The caller binds slice-1 views for those reads.
    bool maskProducer = false;
    uint32_t maskSpace = kMaskSpace;
    // kPixelFocusToEye, texture detail per view: every implicit-LOD sample (Sample made SampleBias, SampleBias's own bias,
    // SampleGrad's gradients scaled by 2^bias) gets row 6.y's mip levels in an eye, row 6.z's in a focus view. Explicit
    // LODs (SampleLevel: depth pyramids, LUTs, chosen mips), comparisons (shadow maps), loads and gathers stay the
    // game's. A pixel shader without SV_Position reads is rewritten for it too (the view read from the twin).
    bool mipBias = false;
    // kDivisorFromRow: the row whose uint components (bits 0-3) are divided by, and the row read instead.
    int divRow = 0, divSrcRow = 0;
    uint32_t divComps = 0;
    // kPixelFocusToEye, screen tiles (dxil_tiles.h tile_lookups): a lookup of a screen-tile list at its pixel / 16 with
    // a row stride reads, in a focus view, the live pixel of its eye position (row 14): the eyes' lists are written
    // for the region while live. The eyes, and a focus view at the launch size, as before.
    bool screenTiles = false;
    // kPixelFocusToEye, screen reads: a sample of a texture by a bindless index from a constant buffer whose UV is
    // SV_Position / k (k not a literal) per axis plus anything not from the position (offsets, a select or phi of such
    // UVs, a clamp) reads, in a focus view while live, at that UV x the live share (row 15.xy = 1 - share), clamped
    // to the region's last texel at its mip (where the launch size's edge clamp would be): the texture is the eyes',
    // drawn packed into the region. The eyes, the launch size, and a read the mask rule rewrote, as before.
    bool screenReads = false;
    // kPixelFocusToEye, the sky eye fix: each sample of a 2D texture at exactly the eye's screen UV (the input of the
    // linked vertex shader's output skyUvName at register skyUvRow.skyUvCol, components skyUvX and skyUvY:
    // dxil_sky.h EyeUvShape) reads, in every view, at its eye's remap of that UV (rows kSkyRow-13; its denominator
    // held at 1/1024 or more); a = 0 the game's read. Behind a view-instanced twin refused (a periphery pixel's eye
    // isn't known there).
    bool skyEye = false;
    uint8_t volumeTaps = 0;  // ACE stereo lighting, qualified native pair only
    // ... and the sky's own map per eye (with skyEye, a stereo twin): each of those samples whose texture is a bindless
    // index reads, in the right eye and its focus view, the index paired with the game's in rows 11 and 13 ((left,
    // right) x 4, bit patterns) where no remap is in force (10.x and 12.x 0); an index in no pair, and the left eye, as
    // the game's.
    bool skyOwnMap = false;
    std::string skyUvName;
    int skyUvRow = -1, skyUvCol = -1, skyUvX = -1, skyUvY = -1;
};

// A read rewritten by Options::screenMasks: the constant buffer and the register.component its bindless index comes
// from, the bindless range it indexes (its space and first register) and the table slot it reads in a focus view.
struct MaskRead {
    uint32_t cbSpace = 0, cbReg = 0;
    int reg = 0, comp = 0;
    uint32_t srvSpace = 0, srvLower = 0;
    int slot = 0;
};
// The table slot of an index at constant-buffer `cbReg`'s register `reg`, component `comp`: a pure function of where the
// index is, so every shader names the same slot for it. The buffer counts: ACE reads its AO mask's index at b1's 90.x
// and its particles' depth-fade index at b0's 90.x, which shared slot 0 when only the register did (one waits while the
// other is resolved). Two indices may still share a slot (2 registers apart): each read also compares its own index
// with the slot's resolved value (rows 8-15), so a read whose index isn't that value keeps the game's mask.
inline int mask_slot(uint32_t cbReg, int reg, int comp) {
    return (reg * 4 + comp + static_cast<int>(cbReg)) & static_cast<int>(kMaskSlots - 1);
}

struct Result {
    std::vector<uint8_t> container;  // empty when refused or failed (`error` says why)
    std::string error;
    std::string stage;     // "vs", "ps", ... from the shader model
    bool changed = false;  // false with no error: the transform had nothing to do (a pixel shader without SV_Position)
    bool validated = false;  // dxil.dll's validator passed it (and signed it, with Hash::kValidator)
    std::string notes;       // what the transform did, for the log
    std::vector<MaskRead> maskReads;  // Options::screenMasks: the reads it rewrote
    bool producer = false;            // Options::maskProducer: a producer's reads mapped
    // ... the fixed SRV bindings (space << 16 | register) it read at eye-atlas UV (mapped: the caller binds their slice
    // 1) and at any other coordinate (not mapped: they must stay slice 0's)
    std::vector<uint32_t> producerMapped, producerUnmapped;
    std::string producerWhy;  // a producer found but its reads not mapped: why (its twin stays a plain per-eye one)
    int mipBiased = 0;        // Options::mipBias: the samples given the per-view bias
    // Options::screenTiles: the lookups rewritten, those left as the game's, the pixel / 16 values that aren't lookups
    int tileLookups = 0, tileLeft = 0, tileStray = 0;
    std::string tileWhy;
    // Options::screenReads: the reads rewritten (of which `readsMoved` at more than pos / k: an offset, a select or
    // phi, a clamp), those of the form left (a size not known where it is read: a form the rule doesn't know), reads
    // at a position-derived UV that looked alike but aren't of the form (another binding, not 2D, other arithmetic),
    // and reads at a UV not from the position through an index the shader also reads at a screen UV
    int readsLive = 0, readsMoved = 0, readsLeft = 0, readsAlike = 0, readsNotAtPos = 0;
    std::string readsWhy;
    std::vector<MaskRead> readsAt;  // ... where each rewritten read's index is (slot unused)
    bool volumeRead = false;
    int skySamples = 0;             // Options::skyEye: the samples remapped, or why none
    int skyOwnHandles = 0;          // Options::skyOwnMap: the bindless handles of those samples that look up a pair
    std::string skyWhy;
};

// The pure text step: a disassembly (as Disassemble returns it) edited by `options.transform`. Empty `error` on success;
// `ir` unchanged with `changed` false when there was nothing to do. linkedVsIr: the linked vertex shader's disassembly
// (kPixelFocusToEye), empty for none.
struct IrEdit {
    std::string ir;
    std::string error;
    std::string notes;
    bool changed = false;
    std::vector<MaskRead> maskReads;
    bool producer = false;
    std::vector<uint32_t> producerMapped, producerUnmapped;
    std::string producerWhy;
    int mipBiased = 0;
    int tileLookups = 0, tileLeft = 0, tileStray = 0;
    std::string tileWhy;
    int readsLive = 0, readsMoved = 0, readsLeft = 0, readsAlike = 0, readsNotAtPos = 0;
    std::string readsWhy;
    std::vector<MaskRead> readsAt;
    bool volumeRead = false;
    int skySamples = 0;
    int skyOwnHandles = 0;
    std::string skyWhy;
};
IrEdit transform_ir(const std::string& ir, const Options& options, const std::string& linkedVsIr = {});

// Where a vertex shader keeps the projection it draws with (SV_Position's) and one it doesn't: another output that shares
// every constant row of SV_Position but the last matrix's (a game's unjittered position for its motion vectors, beside
// the jittered one it draws). Their difference is the projection's jitter. Found by structure (rows read from one
// constant buffer, one row per eye and component), not by any game's offsets.
struct ProjectionPair {
    bool found = false;
    uint32_t space = 0, reg = 0;  // the constant buffer both are in
    int rows[2][2][3] = {};       // [eye][0: SV_Position's, 1: the other's][x, y, w]: rows (eye 0 the lower rows)
    int other = -1;               // the other output's signature id, and name
    std::string otherName;
    int candidates = 0;  // outputs that matched (the fewest differing rows taken)
    int eyes = 0;        // 2: a projection per eye; 1: one for both
    std::string eyeOrder;  // how rows were given their eye (traced from SV_InstanceID & 1, or assumed)
    int view[2][4] = {};   // each eye's rows of that buffer SV_Position also reads (its view: a cut moves them)
    int viewRows[2] = {};
    std::string why;     // not found
};
ProjectionPair projection_pair(const std::string& ir);

// A pixel shader that writes motion vectors as k * (A.xy / A.w - B.xy / B.w) for two interpolated clip positions A and
// B (SV_Target's x and y): their semantic names and k. The current one is the vertex shader's ProjectionPair::other
// (the plain projection); the vectors then point from the previous frame to this one when it is the minuend.
struct VelocityEncoding {
    bool found = false;
    float k = 0;
    std::string minuend, subtrahend;
    std::string why;
};
VelocityEncoding velocity_encoding(const std::string& psIr);

// A compute shader that makes camera motion from depth where a pixel's motion texel is zero (a game's motion-vector
// packing pass): its constant buffer's binding, the first register of its inverse, current and previous projection
// blocks (4 registers each), the factor that turns (current - previous) NDC into the texel's own convention, whether
// the rebuilt position's y input is negated (y up from top-down texels), and the row holding each dispatch's pixel
// offset (x: which eye).
struct CameraMotionEncoding {
    bool found = false;
    uint32_t cbSpace = 0, cbReg = 0;
    int inverse = -1, current = -1, previous = -1;
    float factor[2] = {};
    bool yNegated = false;
    int pixelOffsetRow = -1;
    std::string why;
};
CameraMotionEncoding camera_motion_encoding(const std::string& csIr);

// A screen-space mask's producer, found by structure: a pixel shader that reads a texture at TEXCOORD x k + c (the
// eye-atlas UV of a per-eye full-screen pass), takes that read's x as depth, and rebuilds a position from it with a 4x4
// block of one constant buffer (4 consecutive registers, one component each for w) applied to (2 TEXCOORD - 1, +-(2
// TEXCOORD - 1), depth, 1), divided by its w (at least two divides by that w). `reads`: the reads at eye-atlas UV.
struct ProducerShape {
    bool found = false;
    int reads = 0;
    uint32_t cbSpace = 0, cbReg = 0;  // the buffer the block is in, and its first register
    int block = -1;
    std::string why;
    // (producer_shape only) it reads SV_Position.xy: its twin's focus pixel is mapped at the atlas's scale, so a
    // producer drawn at another scale can't be made again
    bool readsPosition = false;
};
ProducerShape producer_shape(const std::string& psIr);

// A screen-space mask's compute producer (an ambient-occlusion pass), found by structure as producer_shape finds a
// pixel one, the thread id standing in for TEXCOORD: a texture sampled at a UV made from the thread id alone (plus
// constant-buffer values: a dispatch offset, a reciprocal size), its x taken as depth, a position rebuilt from it with
// a 4x4 block of one constant buffer applied to (2 uv - 1, +-(2 uv - 1), depth, 1) and divided by its w, and a texture
// stored at the thread's own pixel. Recognised only: no compute twin draws it for the focus views (yet).
struct ComputeProducerShape {
    bool found = false;
    int reads = 0;                    // samples at the thread's UV
    uint32_t cbSpace = 0, cbReg = 0;  // the buffer the block is in, and its first register
    int block = -1;
    std::vector<int> uvRows;            // the registers of that buffer the thread's UV and pixel are made with
    uint32_t uavSpace = 0, uavReg = 0;  // the texture stored at the thread's pixel
    std::string why;
    // The textures sampled at the thread's UV (each once): a register, or a bindless read whose index is a constant-
    // buffer value (cbRow.cbComp of the buffer at cbSpace/cbReg; -1: not traced to one). The diagnostics name them.
    struct Read {
        uint32_t space = 0, reg = 0;  // the register (bindless: the range's first)
        bool bindless = false;
        uint32_t cbSpace = 0, cbReg = 0;
        int cbRow = -1, cbComp = -1;
    };
    std::vector<Read> uvReads;
};
ComputeProducerShape compute_producer_shape(const std::string& csIr);

// A game's own MSAA resolve with temporal history, found by structure (made again for the focus views): a compute
// shader that reads a Texture2DMS, writes one RWTexture2D at its thread id plus an offset from its constants (a
// per-viewport dispatch: offset at offsetRow.offsetComp, size at the next two components, the thread id checked against
// it), rebuilds a position from a depth texture read at that pixel with one 4-register block (`inverse`, a column per
// register: x, y, depth, 1), projects it with another (`previous`, its w checked before the divide) and reads a history
// texture where it lands. Registers are each binding's; `why` names what didn't fit.
struct MsaaResolveShape {
    bool found = false;
    std::string why;
    uint32_t cbSpace = 0, cbReg = 0, cbSize = 0;  // the constant buffer (its size in bytes)
    int offsetRow = -1, offsetComp = -1;          // the viewport's offset (x, y), its size the next two components
    int inverse = -1, previous = -1;              // the blocks' first registers
    bool yUp = true;                              // the rebuilt position's y is 1 - 2v (NDC y up)
    uint32_t msReg = 0, depthReg = 0, historyReg = 0, uavReg = 0;  // t, t, t, u (space 0)
    uint32_t samples = 0;                                          // the sample count it loops over (0: not told)
};
// mip0Only (always, but for the tests' control): its depth and history read at mip 0 only, as our one-mip copies are.
MsaaResolveShape msaa_resolve_shape(const std::string& csIr, bool mip0Only = true);

// A full-screen pass's pixel shader read for a focus texture of another size than the atlas (ACE's tonemap, its
// transparency composite): per fixed SRV binding, whether every read of it is
//   direct: a sample at a TEXCOORD's x and y exactly as interpolated (no arithmetic, no texel offset: a UV over the
//           viewport whatever the target's size), or
//   pixel:  a TextureLoad at exactly (fptosi|fptoui)(SV_Position.x), (same)(.y), a floor before allowed, mip (or sample)
//           0, no offsets (the target's own pixel: right when the texture bound there has the target's size),
// or anything else (a Load elsewhere, a gather, its size). readsPosition: SV_Position used otherwise (its z or w,
// arithmetic, a sample coordinate, a comparison, an output). `unknown`: texture reads whose binding can't be named.
struct FinalPassReads {
    std::string why;  // empty: read
    bool readsPosition = false;
    std::vector<uint32_t> direct, pixel, other;  // space << 16 | register
    int unknown = 0;
    int pixelLoads = 0;
    bool in(const std::vector<uint32_t>& v, uint32_t b) const { return std::find(v.begin(), v.end(), b) != v.end(); }
    // Every read of `b` at TEXCOORD (drawn at any size it reads the same UV).
    bool at_uv_only(uint32_t b) const { return in(direct, b) && !in(pixel, b) && !in(other, b); }
    // Every read of `b` at the target's own pixel.
    bool at_pixel_only(uint32_t b) const { return in(pixel, b) && !in(direct, b) && !in(other, b); }
};
FinalPassReads final_pass_reads(const std::string& psIr);

// dxcompiler.dll (and dxil.dll beside it), loaded once: from `folder` when given, else SIM_QVFR_DXC_DIR, else the core's
// own folder (a shipped copy), else the newest Windows SDK's bin\<version>\x64 (developer PCs).
struct DxcStatus {
    bool compiler = false;   // dxcompiler.dll: disassemble and assemble
    bool validator = false;  // dxil.dll: validate and sign
    uint32_t validatorMajor = 0, validatorMinor = 0;
    std::wstring folder;
    std::string error;
};
const DxcStatus& dxc_load(const wchar_t* folder = nullptr);

std::string disassemble(const uint8_t* data, size_t size, std::string* error = nullptr);
Result rewrite(const uint8_t* data, size_t size, const Options& options);

// Writes the BYPASS hash (16 bytes of 0x01) at bytes 4-19 of a DXBC/DXIL container.
void stamp_bypass(std::vector<uint8_t>& container);
bool is_dxil_container(const uint8_t* data, size_t size);  // "DXBC" with a DXIL part
// The first signature rows no element uses (inputs, outputs). False: not disassembled or read.
bool signature_free_rows(const uint8_t* data, size_t size, int& inputs, int& outputs);

// Compiles HLSL with dxcompiler (tests and fixtures): `args` as dxc's command line, e.g. {L"-T", L"vs_6_5"}.
std::vector<uint8_t> compile_hlsl(const std::string& source, const std::vector<std::wstring>& args,
                                  std::string* error = nullptr);

}  // namespace simqvfr::dxil
