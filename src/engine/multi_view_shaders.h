// The multi-view shader service (LMU's MVR probe at first; the SCS games use it too), log only (gate B of docs/recon-lmu.md "Multi-view rendering"; [experiment] lmu_mvr_probe=1): NVAPI's
// single-pass stereo support on the game's D3D11 device, and every vertex shader created on it converted to draw a
// second view (engine/dxbc_patch.h) and created through NVAPI with the custom semantics, then released. Nothing the
// game draws changes. Under RenderDoc (renderdoc.dll loaded: it wraps the device, which NVAPI's extensions can't
// see) the NVAPI creation is skipped and only the conversions are counted. lmu_mvr_dump=1 also saves every vertex
// shader's bytecode in logs\shaders (the game's code: local, never in the repository). With lmu_mvr=1 (gate C) the
// converted shader isn't released: each game shader carries it as private data (kMvrTwinGuid), one NVAPI
// shader per distinct bytecode.
//
// Two ways to the two views (MvrBackend): NVIDIA's multi-view rendering (RTX 20 series and newer) or Sim-QVFR's own,
// instancing (dxbc::add_instanced_view: every draw drawn twice as instances, the vertex shader picking the viewport;
// any GPU whose D3D11 driver lets a vertex shader do that, D3D11_OPTIONS3, which RenderDoc passes on too). With twins
// attached, every game shader also carries its instanced twin (kMvrInstancedTwinGuid) where the device can, so a
// session on NVIDIA's falls back to instancing if the driver ever refuses it; input layouts with per-instance data
// carry a twin with their step rates doubled (kMvrInstancedLayoutGuid). [experiment] multi_view_software=1 uses
// instancing even where NVIDIA's is there (its test on an NVIDIA card).
#pragma once

#include "multi_view_shaders_abi.h"
#include "mvr_backend_rule.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceChild;
struct ID3D11VertexShader;

namespace simqvfr::mvs {

struct MvrProbeStats {
    uint64_t created = 0;       // vertex shaders created on a hooked device
    uint64_t converted = 0;     // add_second_view converted them
    uint64_t nvapiCreated = 0;  // and NVAPI created the converted shader
    uint64_t nvapiFailed = 0;
    uint64_t instancedConverted = 0, instancedCreated = 0, instancedFailed = 0;  // add_instanced_view's, by D3D11
    uint64_t layouts = 0, instancedLayouts = 0;  // input layouts created; those with per-instance data, twinned
    uint64_t dumped = 0;
    uint64_t repeats = 0;       // created again with a bytecode seen before (its twin reused)
    uint64_t attached = 0;      // game shaders given their twin (lmu_mvr)
    uint64_t yebisCopies = 0, yebisComposites = 0;  // YEBIS's copy and composite pixel shaders marked (yebis_shaders.h)
    uint64_t finalBlits = 0;  // the game's final blit pixel shaders marked (yebis_shaders.h)
    uint64_t lensMasks = 0, vruiPanels = 0;  // the lens mask's and VR UI panel's vertex shaders marked (VsRole)
    uint64_t positionTwins = 0;  // full-screen shaders given a position twin (mvr_probe_position_twins)
    uint64_t ownLoadsTwins = 0;  // pixel shaders given an own-pixel-loads twin (mvr_probe_own_pixel_loads)
    // A mod's pixel-position twins (mvr_probe_pixel_position_twins): pixel shaders given one, twins D3D11 refused, and
    // why the others got none ("SV_Position not read" for most).
    uint64_t pixelPositionTwins = 0, pixelPositionFailed = 0;
    std::map<std::string, uint64_t> pixelPositionRefused;
    // A mod's MS-dims twins (mvr_probe_ms_dims_twins): pixel shaders created that ask a multisampled texture its size,
    // those given the twin, twins D3D11 refused, and why the others got none.
    uint64_t msDimsShaders = 0, msDimsTwins = 0, msDimsFailed = 0;
    std::map<std::string, uint64_t> msDimsRefused;
    // A mod's sample-scale twins (mvr_probe_sample_scale_twins): pixel shaders created that sample a Texture2D, those
    // given the twin, twins D3D11 refused, and why the others got none.
    uint64_t sampleScaleShaders = 0, sampleScaleTwins = 0, sampleScaleFailed = 0;
    std::map<std::string, uint64_t> sampleScaleRefused;
    // Pixel shaders (lmu_mvr): created, given a mip bias twin (dxbc::add_focus_mip_bias; texture sharpening), and why not.
    uint64_t pixelCreated = 0, pixelTwinned = 0, pixelRepeats = 0, pixelFailed = 0;
    std::map<std::string, uint64_t> pixelRefused;
    // Their slot twins (lmu_car_vectors): made, of a mip bias twin too, not created; why refused.
    uint64_t slotTwinned = 0, slotBiasTwinned = 0, slotFailed = 0;
    uint64_t slotNormals = 0;  // night car lighting: slot twins that write the game's normal too
    uint64_t slotAos = 0;      // and its baked ambient occlusion
    uint64_t slotDetails = 0;  // and the normal its normal maps bent
    std::map<std::string, uint64_t> slotRefused;
    double convertMs = 0, maxConvertMs = 0, nvapiMs = 0, instancedMs = 0;
    std::map<std::string, uint64_t> refused;           // why add_second_view didn't convert a shader, and how often
    std::map<std::string, uint64_t> instancedRefused;  // add_instanced_view's
};

// MvrBackend (none, NVIDIA's, instancing) and the rule that picks it: mvr_backend_rule.h.
const char* mvr_backend_name(MvrBackend backend);

// xrCreateInstance: hooks D3D11 device creation (until mvr_probe_device), so the shaders the game creates before its
// OpenXR session are seen. The device's shader creation is an entry of a vtable copy it points at (object_vtable.h).
// `attachTwins` (lmu_mvr=1): the converted shaders are kept and attached to the game's.
bool mvr_probe_install(const wchar_t* ini, bool attachTwins = false, bool nameShaders = false);
// xrCreateSession with the game's device: device creation unhooked; NVAPI's flags on the device; its shader creation
// hooked if device creation wasn't.
void mvr_probe_device(ID3D11Device* device);
// The SCS games: full-screen shaders get their position twins (kFocusPositionTwinGuid) from now on.
void mvr_probe_position_twins(bool on);
// The SCS games: pixel shaders get their own-pixel-loads twins (kOwnPixelLoadsTwinGuid) from now on.
void mvr_probe_own_pixel_loads(bool on);
// A mod (SQVFR_MVS_PIXEL_POSITION_TWINS): pixel shaders that read SV_Position get their pixel-position twin
// (sqvfr::kMultiViewPixelPositionTwin: dxbc::add_pixel_position_remap at the pixel remap slot) from now on. Off by default.
void mvr_probe_pixel_position_twins(bool on);
// A mod (SQVFR_MVS_MS_DIMS_TWINS): pixel shaders that ask a multisampled texture its size are marked
// (sqvfr::kMultiViewMsDimsRegisters) and get their MS-dims twin (sqvfr::kMultiViewMsDimsTwin: dxbc::add_ms_dims at the
// pixel remap slot) from now on. Off by default.
void mvr_probe_ms_dims_twins(bool on);
// A mod (SQVFR_MVS_MARK_SEEN): every vertex and pixel shader whose creation the service examines from now on carries
// sqvfr::kMultiViewShaderSeen (the service's own twins don't). Off by default (no private data written); how many marked.
void mvr_probe_mark_seen(bool on);
uint64_t mvr_probe_seen_marked();
// With the seen marks, each such shader also carries sqvfr::kMultiViewShaderIdentity (its hash, dxbc::shader_facts).
// A mod's developer diagnostic (SQVFR_MVS_DUMP_SHADERS): every vertex and pixel shader examined from now on has its
// bytecode written once to the captures folder's shaders folder as vs-<hash>.dxbc / ps-<hash>.dxbc (at most 4096 a
// process; an existing file left alone; never throws). Off by default (nothing written); how many written.
void mvr_probe_dump_shaders(bool on);
uint64_t mvr_probe_shaders_dumped();
// A mod (SQVFR_MVS_SAMPLE_SCALE_TWINS): pixel shaders that sample a Texture2D are marked
// (sqvfr::kMultiViewSampleScaleRegisters) and get their sample-scale twin (sqvfr::kMultiViewSampleScaleTwin:
// dxbc::add_sample_scale at the pixel remap slot) from now on. Off by default.
void mvr_probe_sample_scale_twins(bool on);
// A mod (SQVFR_MVS_SHADER_RESOURCES): every vertex and pixel shader examined from now on carries
// sqvfr::kMultiViewShaderResources (dxbc::shader_resources). Off by default; how many given it.
void mvr_probe_shader_resources(bool on);
uint64_t mvr_probe_shader_resources_given();
// A mod (SQVFR_MVS_INPUT_ECHO): every vertex shader examined from now on carries sqvfr::kMultiViewInputEchoStride and,
// when it reads its layout, its input echo and the echo's stream-output shader (dxbc::make_input_echo). Off by default;
// how many given it.
void mvr_probe_input_echo(bool on);
uint64_t mvr_probe_input_echoes();
// LMU's dash digits (engine/screen_changes.h), before mvr_probe_install: the slot twins made from then on get their
// screen mark twins (kMvrScreenMarkTwinGuid). Off by default: no other game's slot twins get them. Reached by Sim-QVFR's
// own mods through the sqvfr.screen_marks extension (mod_ext.h), not the SDK.
void mvr_probe_screen_mark_twins(bool on);
// The service can make them (a game mod: the core has the extension; an older core doesn't).
bool mvr_probe_screen_mark_twins_available();
// Whether they were asked for (the core's own; checks).
bool mvr_probe_screen_mark_twins_asked();
// A mod (SQVFR_MVS_KEEP_DEVICE_HOOKS), before mvr_probe_install: D3D11 device creation stays hooked past xrCreateSession
// (mvr_probe_device leaves it) for the process's life; after the first session only a device made by the game's own
// code is hooked (a module in the game's folder that exports no OpenXR runtime, API layer or OpenVR entry point, and
// isn't Sim-QVFR's), from its creation. Off by default: the hooks go at the first session as always.
void mvr_probe_keep_device_hooks(bool on);
bool mvr_probe_keeps_device_hooks();
// D3D11 device creation is hooked now.
bool mvr_probe_device_creation_hooked();
// A mod (SQVFR_MVS_ADOPT_EXISTING_DEVICE), before mvr_probe_install (ignored after it, logged): at the install, D3D11's own
// CreateInputLayout, CreateVertexShader, CreatePixelShader, CreateTexture2D and CreateTexture2D1 are hooked as functions
// (their addresses from a throwaway device's vtable, made and released before device creation is hooked; refused and
// logged if they lie outside d3d11.dll or can't be hooked) for the process's life. A device on no copy of the service's
// whose call comes from the game's own code (creator_is_game; a call from inside d3d11.dll or dxgi.dll judged by the
// stack's first module outside them) is adopted there: hooked as hook_shaders hooks one (late: what was made before isn't
// seen), that call and all later ones served as on a device hooked at its creation. Calls through a copy, made inside a
// service, or on a device not adopted go straight on: one call is served once. Off by default: nothing is hooked.
void mvr_probe_adopt_existing(bool on);
bool mvr_probe_adopts_existing();
// The function hooks are in.
bool mvr_probe_device_functions_hooked();
// The option's outcome at the install: 0 not asked, 1 the hooks in, 2 refused (the log names the function and module);
// and how many of the five d3d11 vtable entries another hooker had overwritten in place (d3d11's own functions hooked).
int mvr_probe_adoption_state();
int mvr_probe_adoption_patched_entries();
// The hooked function (0 CreateInputLayout, 1 CreateVertexShader, 2 CreatePixelShader, 3 CreateTexture2D,
// 4 CreateTexture2D1), null when not hooked (the tests compare its code).
void* mvr_probe_device_function(int which);
// For texture_widen's GetDesc function hook (the adoption's own helpers, nothing hooked by them): where a code address
// lies, as the adoption diagnostics say it ("module+0x..", or "in no module" with its bytes and a jump thunk's target);
// and the pointer d3d11.dll's file holds at `slot` (an entry of a vtable in the module's read-only data), relocated: the
// module's own entry whatever was written over it since (null with `why`). `module`: the system's d3d11.dll (the file is
// read once, for the first module asked: the adoption's d3d11.dll and this one are the same).
std::string mvr_probe_where(const void* address);
void* mvr_probe_file_entry(void* module, const void* slot, std::string& why);
// Devices hooked so far (at creation, late or adopted), and of those adopted.
int mvr_probe_hooked_devices();
int mvr_probe_adopted_devices();
// The session's device (the last mvr_probe_device that found or hooked one): how it came to be seen, when (QPC ticks),
// and what was made on it since through the service.
enum class SessionDeviceKind { none = 0, hookedAtCreation = 1, hookedLate = 2, adopted = 3 };
struct SessionDevice {
    SessionDeviceKind kind = SessionDeviceKind::none;
    int64_t hookedQpc = 0;
    uint64_t vertexShaders = 0, pixelShaders = 0, inputLayouts = 0, textures = 0;
};
SessionDevice mvr_probe_session_device();
// The tests: the module taken as a device's creator after the first session, and as the caller judged for adoption
// (SQVFR_MVS_ADOPT_EXISTING_DEVICE) (`given` false: the real caller again).
void mvr_probe_test_creator(bool given, void* module);  // an HMODULE
// With the option: device creations made inside D3D11CreateDeviceAndSwapChain's detour (its own D3D11CreateDevice), left
// to the outer call's caller; and creations whose caller was d3d11.dll or dxgi.dll themselves without an outer detour,
// judged by the first return address on the stack outside them.
uint64_t mvr_probe_nested_creations();
uint64_t mvr_probe_stack_judged_creations();
// mvr_probe_install ran.
bool mvr_probe_installed();
// Texture widening (texture_widen.h set_rule): CreateTexture2D and CreateTexture2D1 added to every hooked device's vtable
// copy, now and for each device hooked from now on. How many devices have them.
int mvr_probe_texture_entries();
// The tests: the module a device creation called from `caller` is judged by (after the first session, with the option),
// the stack walked from here when `caller` lies in d3d11.dll or dxgi.dll. An HMODULE.
void* mvr_probe_test_judge(const void* caller);
// Whether a device made by `module` after the first session is the game's own (why not, in `why`).
bool mvr_probe_creator_is_game(void* module, std::string* why = nullptr);  // an HMODULE
// The SCS games: vertex and pixel shaders that read a constant row as a colour get kCb0TintRowsGuid from now on.
void mvr_probe_tint_rows(bool on);
// The SCS mirror diagnostic (dev builds): every shader tagged with its id (kShaderIdGuid, DXBC checksum words 0-1)
// and the rows of constant buffer slots 0-3 it reads by a fixed index (kCbRows4Guid: 4 x 64 uint64).
void mvr_probe_cb_rows(bool on);
// Called at every game vertex and pixel shader's creation on a hooked device (any thread), after the probe's own work on
// it: the SCS games' DLSS probe reads its reflection there. Set before mvr_probe_install; null: none.
using MvrShaderObserver = void (*)(bool pixel, const void* code, size_t size, ID3D11DeviceChild* shader);
void mvr_probe_shader_observer(MvrShaderObserver observer);
// Every xrEndFrame: a summary when the counts changed (at most every 5 s).
void mvr_probe_frame_end();
MvrProbeStats mvr_probe_stats();
// YEBIS's copy pixel shaders and the game's final blits marked so far: two counters, no copy of the stats (the passes ask
// at every pass's start and frame's end).
uint64_t mvr_probe_yebis_copies();
uint64_t mvr_probe_final_blits();
// The game's device can draw two views (NVAPI's single-pass stereo with XYZW, or a vertex shader picking the viewport,
// seen at its first vertex shader or at xrCreateSession) and the probe attaches the converted shaders: MVR can run.
// False before either, or with the probe off.
bool mvr_probe_usable();
// The way it draws them (NVIDIA's where the device has it on an RTX 20 or newer, unless multi_view_software=1; else
// instancing; mvr_backend_rule.h); none when not usable.
MvrBackend mvr_probe_backend();
// Instanced twins are attached (the device can and the probe attaches): the fallback when NVIDIA's is refused.
bool mvr_probe_instanced();
// Input layouts with per-instance data seen with their twin.
uint64_t mvr_probe_instanced_layouts();
// A doubled draw must look at the bound layout (kMvrLayoutKindGuid): a layout with per-instance data was seen (twinned
// or not), or layouts may have been made before the device was hooked (not known).
bool mvr_probe_layouts_to_check();
// Counts the input layouts the probe saw made (a layout looked up by its address before may be a new one since).
uint64_t mvr_probe_layout_generation();
// Counts the vertex shaders created on the hooked device (any thread): a shader looked up by its address before may be
// a new one since (mvr_pass.cpp's twin cache).
uint64_t mvr_shader_generation();
// Likewise for the pixel shaders (mvr_pass.cpp's mip bias twin cache).
uint64_t mvr_pixel_shader_generation();
// Where a vertex shader's bytecode reads its `worldMatrix` (the constant buffer slot and byte offset, from its
// reflection; kVsWorldMatrixGuid holds the same). False: it reads none.
bool mvr_world_matrix_place(const void* code, size_t size, unsigned& slot, unsigned& offset);

// The constant buffer slots the twins read their remap from (a mod's SqvfrHost::multi_view_shaders_slots): the vertex
// twins' (NVIDIA's and the instanced one; sqvfr::kMultiViewRemapSlot until set) and the pixel twins' that read a remap
// of their own (sqvfr::kMultiViewPixelRemapSlot). Taken only before mvr_probe_install and before any twin was made, each
// a D3D11 slot 0-13; false otherwise, with `why`. Every game that doesn't set them keeps the defaults, byte for byte.
bool mvr_probe_remap_slots(uint32_t vertexSlot, uint32_t pixelSlot, std::string* why = nullptr);
uint32_t mvr_probe_vertex_remap_slot();
uint32_t mvr_probe_pixel_remap_slot();
// The twin the service makes of a vertex shader's bytecode with the slots as they are now: NVIDIA's (add_second_view)
// or the instanced one; empty when refused (`why` says why). The same conversion as at the shader's creation, made
// nothing of (the tests compare its bytes).
enum class MvrTwinKind { nvidia, instanced };
std::vector<uint8_t> mvr_twin_code(const void* code, size_t size, MvrTwinKind kind, std::string* why = nullptr);
// The same for a pixel shader's pixel-position twin; `reads`: its SV_Position reads now remapped.
std::vector<uint8_t> mvr_pixel_twin_code(const void* code, size_t size, std::string* why = nullptr, int* reads = nullptr);
// The same for a pixel shader's MS-dims twin; `reads`: its resinfo on multisampled textures.
std::vector<uint8_t> mvr_ms_dims_twin_code(const void* code, size_t size, std::string* why = nullptr, int* reads = nullptr);
// The same for a pixel shader's sample-scale twin; `samples`: its samples of a Texture2D now scaled.
std::vector<uint8_t> mvr_sample_scale_twin_code(const void* code, size_t size, std::string* why = nullptr,
                                                int* samples = nullptr);

}  // namespace simqvfr::mvs
