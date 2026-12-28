/* Sim-QVFR's own extensions of the mod ABI (mod_api.h): services and entries only Sim-QVFR's own game mods use,
 * looked up by name (SqvfrHost::extension, SqvfrMod::extension) rather than frozen into the public tables. Not part of
 * the SDK: an extension is no promise to community mods, and one can go away (the lookup then answers null) without
 * breaking ABI 1.
 *
 * mod_api.h's freeze rule holds here too, per name and version: a table only grows at its end; anything else is the
 * same name at the next version, and the old version may then stop being answered.
 *
 * Each extension is a table that starts with its own size (a mod's extension then its `self`), read and grown like the
 * ABI's tables, under a name and a version: a change that can't be an append is the same name at the next version.
 * Each side answers a name only at the version it has. Every host extension here is for first-party mods only: a
 * community mod asking for one gets null, and the log says so.
 */
#ifndef SIM_QVFR_MOD_EXT_H
#define SIM_QVFR_MOD_EXT_H

#include "mod_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==== core -> mod (SqvfrHost::extension) ==== */

/* Patching and hooking the game's own code (engine/code_patch.h). AGENTS.md section 2: a community mod works at the API
 * layer, never on the game's code. */
#define SQVFR_EXT_GAME_CODE "sqvfr.game_code"
#define SQVFR_EXT_GAME_CODE_VERSION 1u
typedef struct SqvfrExtGameCode {
    uint32_t size;
    /* Function hooks, shared with the core's (one hook library per process): `detour` replaces `target`, and
     * `*original` receives the trampoline that calls the target as it was. 1 on success (also when the target was
     * already hooked by this caller). */
    int32_t (*hook)(void* target, void* detour, void** original);
    /* Turns a hook from `hook` off again (the detour stays allocated: a thread may still be inside it). */
    int32_t (*unhook)(void* target);
    /* The core's MinHook in its own steps, for hooks made first and turned on together (engine/code_patch.h
     * hook_create ... hook_apply_queued). Each answers MinHook's status, 0 when done. */
    int32_t (*hook_create)(void* target, void* detour, void** original);
    int32_t (*hook_enable)(void* target);
    int32_t (*hook_disable)(void* target);
    int32_t (*hook_remove)(void* target);
    int32_t (*hook_queue_enable)(void* target);
    int32_t (*hook_apply_queued)(void);
    const char* (*hook_status_name)(int32_t status);
    /* Code patches on the game's exe, by RVA from its base. */
    uintptr_t (*module_base)(void);
    int32_t (*code_matches)(uintptr_t rva, const uint8_t* anchor, size_t size);
    int32_t (*code_write)(uintptr_t rva, const void* bytes, size_t size);
    int32_t (*code_redirect)(uintptr_t rva, const uint8_t* anchor, size_t size, const uint8_t* stub, size_t stubSize);
    uintptr_t (*vtable_slot)(uintptr_t slotRva);
    int32_t (*vtable_slot_replace)(uintptr_t slotRva, uintptr_t expectedRva, const void* replacement);
    /* `size` bytes at `address` are committed and readable. */
    int32_t (*readable)(const void* address, size_t size);
} SqvfrExtGameCode;

/* NVIDIA Nsight Aftermath GPU crash dumps (probe/aftermath.h; dev builds with the SDK, else they do nothing). */
#define SQVFR_EXT_AFTERMATH "sqvfr.aftermath"
#define SQVFR_EXT_AFTERMATH_VERSION 1u
typedef struct SqvfrExtAftermath {
    uint32_t size;
    int32_t (*built)(void);
    int32_t (*enable_dumps)(void);
    int32_t (*attach)(void* device, void* context, int32_t shaderErrors);
    void (*mark)(uint64_t code);
    int32_t (*marking)(void);
    void (*set_marker_names)(void (*name)(uint64_t code, char* out, unsigned size));
    void (*after_removal)(unsigned waitMs);
    void (*detach)(void);
} SqvfrExtAftermath;

/* The core's D3D12 pass census (probe/pass_census.h): whether it runs, a barrier after the next dispatch, and the four
 * views' columns (left edge and width each). */
#define SQVFR_EXT_PASS_CENSUS "sqvfr.pass_census"
#define SQVFR_EXT_PASS_CENSUS_VERSION 1u
typedef struct SqvfrExtPassCensus {
    uint32_t size;
    int32_t (*installed)(void);
    void (*barrier_after_next_dispatch)(void);
    void (*set_view_columns)(const int32_t left[4], const int32_t width[4]);
} SqvfrExtPassCensus;

/* Diagnostics of the core's that a game's code feeds. */
#define SQVFR_EXT_DIAGNOSTICS "sqvfr.diagnostics"
#define SQVFR_EXT_DIAGNOSTICS_VERSION 1u
typedef struct SqvfrExtDiagnostics {
    uint32_t size;
    /* Developer probes on the game's exe: `fn(self)` at each entry to the named target. None since 2026-11-27 (the
     * engine probes went with ACE's addresses): always 0. Kept: the table's layout is frozen. */
    int32_t (*probe_set_observer)(const char* name, void (*fn)(void* self));
    /* The layer's own work inside the game's xrEndFrame, by part (probe/frame_parts.h FramePart): `ticks` of
     * QueryPerformanceCounter added to `part`, one call counted. */
    void (*frame_part_add)(int32_t part, uint64_t ticks);
    /* The D3D11 frame capture hotkey's arm (probe/d3d11_capture.h d3d11_capture_armed): 0 none. */
    uint64_t (*d3d11_capture_armed)(void);
    /* Asks the game to close as its window's close button does (diagnostic runs); how many windows were asked. */
    int32_t (*request_game_exit)(const char* why);
} SqvfrExtDiagnostics;

/* The layer's switches a game's code shares (quad/showcase.h, car_lighting.h). */
#define SQVFR_EXT_SWITCHES "sqvfr.switches"
#define SQVFR_EXT_SWITCHES_VERSION 1u
typedef struct SqvfrExtSwitches {
    uint32_t size;
    int32_t (*stock_wanted)(void);
    void (*set_stock_active)(int32_t on);
    void (*note_scene_frame)(void);
    uint64_t (*car_lighting_bits)(void); /* quad/car_lighting.h's packed settings */
} SqvfrExtSwitches;

/* The multi-view shader service's counters of one game's post chain (engine/multi_view_shaders.h MvrProbeStats). */
#define SQVFR_EXT_MULTI_VIEW_COUNTERS "sqvfr.multi_view_counters"
#define SQVFR_EXT_MULTI_VIEW_COUNTERS_VERSION 1u
enum { SQVFR_MVC_YEBIS_COPIES = 0, SQVFR_MVC_YEBIS_COMPOSITES = 1, SQVFR_MVC_FINAL_BLITS = 2 };
typedef struct SqvfrExtMultiViewCounters {
    uint32_t size;
    uint64_t (*count)(int32_t what); /* SQVFR_MVC_*; 0 for one it doesn't know */
} SqvfrExtMultiViewCounters;

/* A game's own short notice in the headset, on the layer's notice card (games/game_notice.h): a UTF-8 title and lines
 * (split at '\n') for `ms` milliseconds (0: the card's usual time). Any thread, never blocks; a later one replaces it. */
#define SQVFR_EXT_NOTICE "sqvfr.notice"
#define SQVFR_EXT_NOTICE_VERSION 1u
typedef struct SqvfrExtNotice {
    uint32_t size;
    void (*show)(const char* titleUtf8, const char* linesUtf8, uint32_t ms);
} SqvfrExtNotice;

/* LMU's dash digits (engine/screen_changes.h): the multi-view shader service's slot twins get their screen mark twins
 * (engine/multi_view_shaders.h mvr_probe_screen_mark_twins), asked for before the service is installed. Not in the public
 * tables: the marks travel in the car slots' target and LMU's own pass, which no public entry hands a mod yet. */
#define SQVFR_EXT_SCREEN_MARKS "sqvfr.screen_marks"
#define SQVFR_EXT_SCREEN_MARKS_VERSION 1u
typedef struct SqvfrExtScreenMarks {
    uint32_t size;
    void (*want_twins)(int32_t on);
} SqvfrExtScreenMarks;

/* ==== mod -> core (SqvfrMod::extension): one game's features, each a table with the mod's `self` ==== */

/* NVIDIA's multi-view vertex shaders a mod converts itself (engine/nvapi_stereo.h create_second_view_shader: ACC's
 * twins of UE's instanced-stereo shaders). `bytecode` the converted shader (dxbc_patch.h add_second_view), the registers
 * its custom semantics are in; `shader` receives an ID3D11VertexShader*. NvAPI_Status (0: OK). */
#define SQVFR_EXT_NVAPI_SHADERS "sqvfr.nvapi_shaders"
#define SQVFR_EXT_NVAPI_SHADERS_VERSION 1u
typedef struct SqvfrExtNvapiShaders {
    uint32_t size;
    int32_t (*create_second_view_shader)(void* device, const void* bytecode, size_t size, uint32_t rightRegister,
                                         int32_t hasMask, uint32_t maskRegister, void** shader);
} SqvfrExtNvapiShaders;

/* games/adapter.h qvfr_set_focus_corridor: "Road focus" (LMU). */
#define SQVFR_MOD_EXT_ROAD_FOCUS "sqvfr.road_focus"
#define SQVFR_MOD_EXT_ROAD_FOCUS_VERSION 1u
typedef struct SqvfrModExtRoadFocus {
    uint32_t size;
    void* self;
    void (*set)(void* self, int32_t on, int32_t widthM, int32_t heightDm, int32_t spreadDeg, int32_t blendDm,
                int32_t show);
} SqvfrModExtRoadFocus;

/* games/adapter.h qvfr_set_object_detail (LMU). */
#define SQVFR_MOD_EXT_OBJECT_DETAIL "sqvfr.object_detail"
#define SQVFR_MOD_EXT_OBJECT_DETAIL_VERSION 1u
typedef struct SqvfrModExtObjectDetail {
    uint32_t size;
    void* self;
    void (*set)(void* self, int32_t percent);
} SqvfrModExtObjectDetail;

/* games/adapter.h qvfr_car_light_costs: what the car lighting costs (LMU). 0: not measured. */
#define SQVFR_MOD_EXT_CAR_LIGHTING "sqvfr.car_lighting"
#define SQVFR_MOD_EXT_CAR_LIGHTING_VERSION 1u
typedef struct SqvfrModExtCarLighting {
    uint32_t size;
    void* self;
    int32_t (*costs)(void* self, double* gpuMs, double* cpuMs);
} SqvfrModExtCarLighting;

/* games/adapter.h qvfr_copies_layout (ACC's gates). */
#define SQVFR_MOD_EXT_COPIES_LAYOUT "sqvfr.copies_layout"
#define SQVFR_MOD_EXT_COPIES_LAYOUT_VERSION 1u
typedef struct SqvfrModExtCopiesLayout {
    uint32_t size;
    void* self;
    int32_t (*copies_layout)(void* self, const wchar_t* ini); /* (query) */
} SqvfrModExtCopiesLayout;

/* games/adapter.h qvfr_wants_game_image, qvfr_game_image: the game's own image of the views. `texture` an
 * ID3D11Texture2D*. */
#define SQVFR_MOD_EXT_GAME_IMAGE "sqvfr.game_image"
#define SQVFR_MOD_EXT_GAME_IMAGE_VERSION 1u
typedef struct SqvfrModExtGameImage {
    uint32_t size;
    void* self;
    int32_t (*wants)(void* self); /* (query) */
    void (*image)(void* self, void* texture, const int32_t rects[4][4]);
} SqvfrModExtGameImage;

/* engine/nr_settings.h NrSettings: DLSS-NR on Sim-QVFR's own DLSS views (LMU). */
typedef struct SqvfrNrSettings {
    uint32_t size;
    int32_t on;
    const wchar_t* folder;
    int32_t preset, style, intensity, localTone, localStructure;
    int32_t autoMask, periphery;
    int32_t focusScale, peripheryScale, workingLimit, peripheryCoverage, edgeBlend;
    int32_t beforeDlss;
    int32_t exposure;
    int32_t inputGamma, autoExposure;
    int32_t maxGain;
    int32_t saveFrames;
} SqvfrNrSettings;
#define SQVFR_MOD_EXT_DLSS_NR "sqvfr.dlss_nr"
#define SQVFR_MOD_EXT_DLSS_NR_VERSION 1u
typedef struct SqvfrModExtDlssNr {
    uint32_t size;
    void* self;
    void (*set)(void* self, const SqvfrNrSettings* settings);
} SqvfrModExtDlssNr;

/* games/adapter.h qvfr_upscaler: the overlay's name for the game's upscaler of the core's engine (lives for the
 * process) and the views it has evaluated this session. 0: none. */
#define SQVFR_MOD_EXT_UPSCALER "sqvfr.upscaler"
#define SQVFR_MOD_EXT_UPSCALER_VERSION 1u
typedef struct SqvfrModExtUpscaler {
    uint32_t size;
    void* self;
    int32_t (*badge)(void* self, const wchar_t** badge, uint64_t* evaluations);
} SqvfrModExtUpscaler;

/* A game whose mod makes QVFR itself at the D3D11 level (rFactor 2's; games/adapter.h adapter_qvfr and what it takes). */
/* quad/regulator_settings.h GpuRegulatorSettings (booleans as int32_t; milliseconds in tenths). */
typedef struct SqvfrRegulatorSettings {
    uint32_t size;
    int32_t focus, periphery;
    int32_t decreaseAbove, increaseBelow;
    int32_t lowerFrames, raiseFrames;
    /* Appended: lower only while the GPU is at least 90% busy ([regulator] require_gpu_busy). A struct whose size ends
     * before it (an older side) means on, the setting's default. */
    int32_t requireGpuBusy;
} SqvfrRegulatorSettings;
/* games/adapter.h QvfrRegulatorStatus (booleans as int32_t). */
typedef struct SqvfrRegulatorStatus {
    uint32_t size;
    int32_t active, periphery, focus;
    double peripheryPercent, densityPercent;
    int32_t cutPeriphery, cutDensity;
    /* Appended (2026-12-20): the GPU time the regulator is fed, smoothed, ms (the overlay's gauges). A mod
     * whose struct ends before it leaves the host's -1 (not known). */
    double gpuMs;
} SqvfrRegulatorStatus;
#define SQVFR_MOD_EXT_ADAPTER_QVFR "sqvfr.adapter_qvfr"
#define SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION 1u
typedef struct SqvfrModExtAdapterQvfr {
    uint32_t size;
    void* self;
    int32_t (*adapter_qvfr)(void* self); /* (query) */
    void (*set_regulator)(void* self, const SqvfrRegulatorSettings* settings, double density);
    void (*set_density)(void* self, double peripheryScale, double focusWidth, double focusHeight);
    void (*set_focus_look)(void* self, double feather, double cornerRadius, int32_t outline, const float outlineColor[4],
                           double offsetDegrees);
    /* 0: not regulating (`out`, an out struct, untouched). */
    int32_t (*regulator_status)(void* self, SqvfrRegulatorStatus* out);
    /* Appended (the table grows at its end): the focus view's sharpening as the mod composes it ([quad] sharpen_percent
     * / 100, CAS's sharpness 0..1; 0 off), at the start and live. The host calls it only when the table's size covers it. */
    void (*set_sharpness)(void* self, double sharpness);
} SqvfrModExtAdapterQvfr;

/* A game whose mod draws the focus views into textures of its own (ACC's API path; games/adapter.h). Since 2026-12-01
 * focus_dlss, focus_own_targets, defer_swapchain_destroy, offer_scale and views_atlas_rects are SqvfrMod's public
 * entries (qvfr_focus_dlss...): the core reads those where the mod's table reaches them, and this table only from a
 * table too short for them (first-party builds from before). Kept for those builds, and for configure, which stays
 * first-party. Each a query (0/1, or the scale); a mod without either answers GameAdapter's defaults. */
#define SQVFR_MOD_EXT_FOCUS_VIEWS "sqvfr.focus_views"
#define SQVFR_MOD_EXT_FOCUS_VIEWS_VERSION 1u
typedef struct SqvfrModExtFocusViews {
    uint32_t size;
    void* self;
    int32_t (*focus_dlss)(void* self);              /* qvfr_focus_dlss: the mod runs the focus views' DLSS */
    int32_t (*focus_own_targets)(void* self);       /* qvfr_focus_own_targets: the focus views in their own textures */
    int32_t (*defer_swapchain_destroy)(void* self); /* defer_swapchain_destroy: wait for the mod's work first */
    double (*offer_scale)(void* self, const SqvfrLayout* layout); /* qvfr_offer_scale: the size offered, times this */
    void (*configure)(void* self, const wchar_t* ini);  /* configure: the adapter's launch keys, before its flags are read */
    /* qvfr_views_atlas_rects: SqvfrMod::qvfr_views_atlas with each eye's region of its submitted image (`rects`: x, y,
     * width, height per eye; ACC's eyes are halves of one double-wide image). Null texture: nothing this frame. The
     * `eyes` are the game's swapchain images already released to the runtime; on Varjo they read back black, so copy
     * from your own eye images (the sources of the game's copies into them). */
    void* (*views_atlas_rects)(void* self, void* const eyes[2], const int32_t rects[2][4], float uv[4][4]);
} SqvfrModExtFocusViews;

/* A game whose mod runs the core engine's DLSS inside the game's own anti-aliasing chain (the SCS games'; games/adapter.h
 * views_located, reference_space_created, qvfr_dlss_waiting). `info` a const XrViewLocateInfo*, `views` the game's
 * XrView array (OpenXR's own structs), `space` an XrSpace, `type` an XrReferenceSpaceType. */
#define SQVFR_MOD_EXT_DLSS_CHAIN "sqvfr.dlss_chain"
#define SQVFR_MOD_EXT_DLSS_CHAIN_VERSION 1u
typedef struct SqvfrModExtDlssChain {
    uint32_t size;
    void* self;
    /* The game's stereo views as it is about to get them, after everything else the layer does to them. */
    void (*views_located)(void* self, const void* info, void* views, uint32_t count);
    void (*reference_space_created)(void* self, uint64_t space, int32_t type);
    /* Why the mod's DLSS doesn't run though it is on (an English sentence for the headset menu, translated by the core;
     * it lives for the process), or null. */
    const wchar_t* (*dlss_waiting)(void* self);
} SqvfrModExtDlssChain;

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SIM_QVFR_MOD_EXT_H */
