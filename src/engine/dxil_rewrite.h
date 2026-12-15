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
// A per-eye pipeline (kPerEyeToPair) reads rows 0, 2 and 3 only: the caller binds a view of the buffer whose rows hold
// that draw's eye.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::dxil {

inline constexpr uint32_t kRemapSpace = 999;
inline constexpr uint32_t kRemapRegister = 0;
inline constexpr uint32_t kRemapRows = 6;
inline constexpr uint32_t kRemapBytes = kRemapRows * 16;

enum class Transform {
    kNone,  // the round trip only: disassembled and assembled again unchanged
    // A stereo vertex shader (reads SV_InstanceID, writes SV_ViewportArrayIndex; eye = instance & 1) drawn with twice
    // the instances: the original code sees (id >> 2) * 2 + (id & 1); focus = (id >> 1) & 1; a focus instance's
    // SV_Position.xy is remapped with its eye's row and its viewport index gains 2 (viewports 2 and 3: the focus views).
    kStereoToQuad,
    // A per-eye vertex shader (no SV_ViewportArrayIndex) drawn with twice the instances: the original code sees id >> 1;
    // focus = id & 1 is written to SV_ViewportArrayIndex (viewport 0: the eye, 1: its focus view), row 0's remap.
    kPerEyeToPair,
    // A pixel shader that reads SV_Position: SV_ViewportArrayIndex read too; in a focus view (index >= firstFocusViewport)
    // SV_Position.xy is mapped back to its eye's pixels: eyeOrigin + (pos.xy - focusOrigin) * invScale.
    kPixelFocusToEye,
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
    // The shader's dx.valver newer than dxil.dll's validator: lowered to the validator's (a test of an older DXC) instead
    // of refused.
    bool lowerValidatorVersion = false;
};

struct Result {
    std::vector<uint8_t> container;  // empty when refused or failed (`error` says why)
    std::string error;
    std::string stage;     // "vs", "ps", ... from the shader model
    bool changed = false;  // false with no error: the transform had nothing to do (a pixel shader without SV_Position)
    bool validated = false;  // dxil.dll's validator passed it (and signed it, with Hash::kValidator)
    std::string notes;       // what the transform did, for the log
};

// The pure text step: a disassembly (as Disassemble returns it) edited by `options.transform`. Empty `error` on success;
// `ir` unchanged with `changed` false when there was nothing to do. linkedVsIr: the linked vertex shader's disassembly
// (kPixelFocusToEye), empty for none.
struct IrEdit {
    std::string ir;
    std::string error;
    std::string notes;
    bool changed = false;
};
IrEdit transform_ir(const std::string& ir, const Options& options, const std::string& linkedVsIr = {});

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

// Compiles HLSL with dxcompiler (tests and fixtures): `args` as dxc's command line, e.g. {L"-T", L"vs_6_5"}.
std::vector<uint8_t> compile_hlsl(const std::string& source, const std::vector<std::wstring>& args,
                                  std::string* error = nullptr);

}  // namespace simqvfr::dxil
