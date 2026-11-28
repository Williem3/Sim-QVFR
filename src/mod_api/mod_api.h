/* Sim-QVFR's game-mod ABI (docs/architecture/mod-manager-plan.md): the one contract between the core (sim-qvfr.dll,
 * the OpenXR layer) and a game mod (sim-qvfr-<game>.dll), first-party or not.
 *
 * ABI 1 IS FROZEN (2026-11-25). From here on:
 *   - the tables (SqvfrHost, SqvfrMod, SqvfrFocusImages) and every sized struct only grow at their end;
 *   - an entry or field is never removed, moved or reordered: a retired one stays where it is, the core no longer
 *     calling or filling it (a mod reading it gets its default);
 *   - an entry's or field's meaning never changes: a new meaning is a new entry;
 *   - SQVFR_ABI_VERSION 2 only for what can't be done by appending, and the core then refuses ABI 1 mods by name;
 *   - one mod per game, one game per process: everything the host calls back (observers, the hang watch) belongs to
 *     the one mod loaded. A second mod in a game (an add-on beside a game mod) is an ABI 2 change.
 *
 * Plain C on purpose: no C++ types, no STL, no OpenXR or Direct3D headers, so a mod built with any compiler and any
 * runtime library talks to any core of the same ABI. Two tables cross the boundary, each starting with its own size
 * and the ABI version it was built against:
 *
 *   SqvfrHost  core -> mod: the services a mod may use (log, its ini and settings, the D3D11 hooks)
 *   SqvfrMod   mod -> core: what the core asks of a game (src/games/adapter.h GameAdapter's generic methods)
 *
 * Each table also has an `extension` entry: a further table by name and version. That is where anything that is one
 * game's, or Sim-QVFR's own, crosses (src/mod_api/mod_ext.h, not in the SDK), so this header only holds what every
 * mod may rely on.
 *
 * The one export of a mod DLL is sqvfr_mod_entry (SqvfrModEntry): the core calls it once, with its host table, and the
 * mod returns its table (it lives for the process).
 *
 * Growing the ABI without breaking it: new entries are only ever appended to a table, and each side reads an entry only
 * when the other side's `size` covers it. A core reading a mod's table treats an entry beyond its size, or null, as the
 * GameAdapter default; a mod must do the same with the host's. A change that can't be an append (an entry's meaning,
 * a struct's layout) is a new SQVFR_ABI_VERSION, and the core refuses a table of another version.
 *
 * Sized structs: every struct passed by pointer starts with its own `size` (sizeof as the side that filled it was
 * built), so it can grow at its end as the tables do. A side reading a struct takes only the fields its `size` covers
 * (the rest: zero, or the reader's default); a side writing into a struct the other passed (an "out" struct, its `size`
 * set by the caller) writes only as far as that `size`, and leaves `size` as it is. An array of a sized struct
 * (SqvfrView) has every element's `size` the same, and the first's is the array's stride. mod.hpp's sqvfr::read_sized,
 * write_sized and sized_at do this for a C++ mod.
 *
 * Booleans cross as int32_t (0 false, 1 true). A query's int32_t result below 0 means "the core's default" (what
 * GameAdapter's own implementation answers), so a mod answers only what it knows. Strings: paths are UTF-16 (wchar_t
 * on Windows), everything else UTF-8 (char); owned by the side that passes them and valid only during the call, but
 * for those the host returns (they live for the process).
 */
#ifndef SIM_QVFR_MOD_API_H
#define SIM_QVFR_MOD_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SQVFR_ABI_VERSION 1u

/* The export a mod DLL provides, by this name. */
#define SQVFR_MOD_ENTRY_NAME "sqvfr_mod_entry"

#define SQVFR_FOCUS_POINTS_MAX 10 /* quad/focus_shape.h kFocusPointsMax */

/* ---- Plain data, copied field by field from and to the core's own types ---- */

/* quad/views4_layout.h Views4Layout: where the four views sit in the game's target. */
typedef struct SqvfrLayout {
    uint32_t size;
    double outer, focus, focusHeight; /* linear scale of the native eye width / height */
    double cropWidth, cropHeight;     /* the outer views' kept share of the eye (FOV crop) */
    double width[4];                  /* fraction of the target width */
    double height[4];                 /* fraction of the target height */
    double layerFloor;                /* one view size: every view at least this large, in native eye sizes */
    int32_t live;                     /* width/height come from a live layout */
    int32_t sharedColumnWidth;        /* eye columns: every view as wide as the outer view */
    int32_t secondViewRoom;           /* room for the focus view in its eye's image (multi-view) */
    int32_t secondViewBeside;         /* ... beside the eye rather than below */
} SqvfrLayout;

/* adapter.h QvfrStart: QVFR's launch settings, all known at xrCreateInstance. */
typedef struct SqvfrQvfrStart {
    uint32_t size;
    const SqvfrLayout* layout; /* the launch layout (a sized struct of its own; never null) */
    double focusFraction;  /* the focus box: share of each eye's tangent width (0: the eyes' own cameras) */
    double focusFractionY; /* and height (<= 0: as focusFraction) */
    int32_t dlssLive;      /* live resolution resizes the views below DLSS */
    int32_t focusCull;     /* the focus views skip draws outside their frustum */
    double focusCullScale; /* the cull box's extent, a multiple of the focus box */
    int32_t focusCullGaze; /* the cull box follows the gaze */
    const wchar_t* ini;    /* the launch's ini (the game's own [experiment] keys) */
} SqvfrQvfrStart;

/* adapter.h Views4Frame: what one game frame's views were rendered with. */
typedef struct SqvfrViews4Frame {
    uint32_t size;
    float outerTan[2][4]; /* per eye: left, right, up, down tangents */
    float focusTan[2][4];
    float turn[2][4];     /* per eye: the focus camera's turn, a quaternion x, y, z, w */
    int32_t live;
    double width[4], height[4];             /* the view layout in the game's output */
    double renderWidth[4], renderHeight[4]; /* the views rendered (DLSS's input; else the same) */
    int32_t eyesOnly;                       /* the game drew only its two eyes this frame */
} SqvfrViews4Frame;

/* quad/focus_mask.h FocusArea: the focus shape as the compositor composes it. */
typedef struct SqvfrFocusArea {
    uint32_t size;
    float point[2 * SQVFR_FOCUS_POINTS_MAX];
    int32_t points;
    float radius;
    float aspect;
    float visible[4]; /* left, top, right, bottom shares of the box the headset shows */
} SqvfrFocusArea;

/* engine/dlss_settings.h DlssSettings: Sim-QVFR's own (side-loaded) DLSS. */
typedef struct SqvfrDlssSettings {
    uint32_t size;
    int32_t on;
    const wchar_t* folder; /* empty: the nvngx_dlss.dll Sim-QVFR includes */
    int32_t focusScale, focusPreset, eyePreset, textureSharpening;
    int32_t carVectors;
    int32_t upscaler; /* 0 DLSS, 1 FSR */
} SqvfrDlssSettings;

/* adapter.h GameAdapter::LiveView: the headset menu's sizes, live, for a game composing its own box. */
typedef struct SqvfrLiveView {
    uint32_t size;
    double periphery, focusX, focusY, density, feather, cornerRadius;
    int32_t border;
    float borderColor[4];
    int32_t gaze;
} SqvfrLiveView;

/* OpenXR's XrView, without OpenXR's headers: the pose and the field of view. Passed as an array (qvfr_note_views,
 * qvfr_jitter_views): the first element's `size` is the stride. */
typedef struct SqvfrView {
    uint32_t size;
    float orientation[4]; /* x, y, z, w */
    float position[3];
    float fov[4]; /* angleLeft, angleRight, angleUp, angleDown (radians) */
} SqvfrView;

/* adapter.h QvfrMultiView: how the focus views were drawn (the overlay's badge). */
enum {
    SQVFR_MULTI_VIEW_NONE = 0,
    SQVFR_MULTI_VIEW_NVIDIA = 1,
    SQVFR_MULTI_VIEW_SOFTWARE = 2,
    SQVFR_MULTI_VIEW_FALLBACK = 3,
    SQVFR_MULTI_VIEW_EYES_ONLY = 4
};

enum { SQVFR_LOG_INFO = 0, SQVFR_LOG_DEBUG = 1 };

/* SqvfrHost::qvfr_off's reason (the core's games/qvfr_off.h QvfrOffReason) */
#define SQVFR_QVFR_OFF_GAME_BUILD 0 /* the game's build isn't one the mod runs on (an update) */
#define SQVFR_QVFR_OFF_RENDERING 1  /* the build was accepted, but the game draws in a way the mod doesn't follow */
/* SqvfrHost::qvfr_off_test's `when` */
#define SQVFR_QVFR_OFF_TEST_START 0
#define SQVFR_QVFR_OFF_TEST_RUNNING 1
#define SQVFR_QVFR_OFF_TEST_VALUE 2 /* the switch's value itself (0 off, 1 at the start, N seconds) */

/* SqvfrHost::flags */
#define SQVFR_HOST_DEV_BUILD 0x1u /* a development build of the core (diagnostic switches allowed) */

/* engine/context_hooks.h Entry, as bits for SqvfrHost::d3d11_hooks_install's `wanted` (1 << entry). */
enum {
    SQVFR_D3D11_OM_SET_RENDER_TARGETS = 0,
    SQVFR_D3D11_OM_SET_RENDER_TARGETS_AND_UAVS = 1,
    SQVFR_D3D11_DRAW_INDEXED = 2,
    SQVFR_D3D11_DRAW = 3,
    SQVFR_D3D11_DRAW_INDEXED_INSTANCED = 4,
    SQVFR_D3D11_DRAW_INSTANCED = 5,
    SQVFR_D3D11_DRAW_INDEXED_INSTANCED_INDIRECT = 6,
    SQVFR_D3D11_DRAW_INSTANCED_INDIRECT = 7,
    SQVFR_D3D11_EXECUTE_COMMAND_LIST = 8,
    SQVFR_D3D11_RS_SET_VIEWPORTS = 9,
    SQVFR_D3D11_RS_SET_SCISSOR_RECTS = 10,
    SQVFR_D3D11_VS_SET_CONSTANT_BUFFERS1 = 11,
    SQVFR_D3D11_PS_SET_CONSTANT_BUFFERS1 = 12,
    SQVFR_D3D11_UNMAP = 13,
    SQVFR_D3D11_RESOLVE_SUBRESOURCE = 14, /* SqvfrD3D11Observers' resolve / resolved */
    /* Appended (ACC's API-level focus views): the observers after other_targets. */
    SQVFR_D3D11_MAP = 15,                    /* map_before / map */
    SQVFR_D3D11_UPDATE_SUBRESOURCE = 16,     /* update */
    SQVFR_D3D11_DISPATCH = 17,               /* dispatch / dispatch_replace / dispatch_after */
    SQVFR_D3D11_DISPATCH_INDIRECT = 18,      /* dispatch (counts 0) / dispatch_after */
    SQVFR_D3D11_DRAW_AUTO = 19,              /* draw_call_after */
    SQVFR_D3D11_CLEAR_RENDER_TARGET_VIEW = 20, /* clear_target */
    SQVFR_D3D11_CLEAR_DEPTH_STENCIL_VIEW = 21, /* clear_depth */
    SQVFR_D3D11_VS_SET_CONSTANT_BUFFERS = 22,  /* bind */
    SQVFR_D3D11_PS_SET_CONSTANT_BUFFERS = 23,  /* bind */
    SQVFR_D3D11_CS_SET_CONSTANT_BUFFERS = 24,  /* bind */
    SQVFR_D3D11_CS_SET_CONSTANT_BUFFERS1 = 25, /* bind (with first / num) */
    SQVFR_D3D11_PS_SET_SHADER_RESOURCES = 26,  /* bind */
    SQVFR_D3D11_CS_SET_SHADER_RESOURCES = 27,  /* bind */
    SQVFR_D3D11_CLEAR_STATE = 28               /* bind (count 0, items null) */
};

/* context_hooks.h DrawCall. */
typedef struct SqvfrDrawCall {
    uint32_t size;
    uint32_t count, instances, start, startInstance;
    int32_t baseVertex;
    /* Appended (draw_call_after): which draw (SQVFR_D3D11_*), the indirect forms' buffer (ID3D11Buffer*) and offset. */
    int32_t entry;
    void* indirect;
    uint32_t indirectOffset;
} SqvfrDrawCall;

/* context_hooks.h Observers, each null or a function of the mod's. D3D11 objects as opaque pointers (`context` an
 * ID3D11DeviceContext*, `rtvs` ID3D11RenderTargetView* const*, `viewports` D3D11_VIEWPORT, `rects` D3D11_RECT,
 * `buffers` ID3D11Buffer*, `dst`/`src` ID3D11Resource*, `format` a DXGI_FORMAT), entries as SQVFR_D3D11_*. Booleans
 * returned as int32_t. `other_targets`: a target bind on another immediate context than the observed one
 * (SqvfrHost::d3d11_hooks_retarget moves to it). */
typedef struct SqvfrD3D11Observers {
    uint32_t size;
    void (*targets)(void* context, uint32_t count, void* const* rtvs, void* dsv);
    void (*draw)(void* context, int32_t entry, uint32_t count, uint32_t instances);
    void (*execute)(void* context, void* list);
    int32_t (*draw_replace)(void* context, int32_t entry, const SqvfrDrawCall* call);
    void (*draw_after)(void* context, int32_t entry, uint32_t count, uint32_t instances, uint32_t start);
    int32_t (*viewports)(void* context, uint32_t count, const void* in, void* out);
    int32_t (*scissors)(void* context, uint32_t count, const void* in, void* out);
    int32_t (*constant_buffers)(void* context, int32_t pixel, uint32_t start, uint32_t count, void* const* in,
                                void** out);
    void (*unmap)(void* context, void* resource, uint32_t subresource);
    void (*resolve)(void* context, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format);
    void (*resolved)(void* context, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format);
    void (*other_targets)(void* context, uint32_t count, void* const* rtvs, void* dsv);
    /* Appended (ACC's API-level focus views; each with its SQVFR_D3D11_* bit). `type` a D3D11_MAP, `mapped` a
     * D3D11_MAPPED_SUBRESOURCE (after it succeeded), `box` a D3D11_BOX or null. dispatch: before Dispatch (and
     * DispatchIndirect, counts 0); dispatch_replace: 1 when the mod dispatched in the game's place; dispatch_after: after
     * either went on. draw_call_after: after any draw went on, all its arguments. clear_target / clear_depth: before
     * they go on (`rtv` / `dsv` the views). bind: a binding before it goes on (`entry` SQVFR_D3D11_*: the constant
     * buffers of a stage, `first` and `num` null without ranges; the PS/CS shader resources; ClearState with count 0
     * and items null). */
    void (*map_before)(void* context, void* resource, uint32_t subresource, uint32_t type);
    void (*map)(void* context, void* resource, uint32_t subresource, uint32_t type, const void* mapped);
    void (*update)(void* context, void* resource, uint32_t subresource, const void* box, const void* data,
                   uint32_t rowPitch, uint32_t depthPitch);
    void (*dispatch)(void* context, uint32_t x, uint32_t y, uint32_t z);
    int32_t (*dispatch_replace)(void* context, uint32_t x, uint32_t y, uint32_t z);
    void (*dispatch_after)(void* context);
    void (*draw_call_after)(void* context, const SqvfrDrawCall* call);
    void (*clear_target)(void* context, void* rtv, const float color[4]);
    void (*clear_depth)(void* context, void* dsv, uint32_t flags, float depth, uint32_t stencil);
    void (*bind)(void* context, int32_t entry, uint32_t start, uint32_t count, void* const* items, const uint32_t* first,
                 const uint32_t* num);
} SqvfrD3D11Observers;

/* quad/views4_layout.h ViewRect: a view's pixel rect in the game's target (SqvfrHost::view_rect). */
typedef struct SqvfrRect {
    uint32_t size;
    int32_t left, top, width, height;
} SqvfrRect;

/* probe/gpu_load.h GpuLoad: the adapter's busiest 3D or compute engine (`busy`) and this process on it (`game`), in
 * percent. `valid` 0 before the second sample or without the counters. */
typedef struct SqvfrGpuLoad {
    uint32_t size;
    int32_t valid;
    double busy, game;
} SqvfrGpuLoad;

/* engine/nvapi_stereo.h Support. */
typedef struct SqvfrNvapiSupport {
    uint32_t size;
    int32_t loaded, singlePassStereo, xyzw, multiView;
    int32_t status;
} SqvfrNvapiSupport;

/* SqvfrHost::multi_view_shaders_option */
enum {
    SQVFR_MVS_POSITION_TWINS = 0,  /* mvr_probe_position_twins */
    SQVFR_MVS_OWN_PIXEL_LOADS = 1, /* mvr_probe_own_pixel_loads */
    SQVFR_MVS_TINT_ROWS = 2,       /* mvr_probe_tint_rows */
    SQVFR_MVS_CB_ROWS = 3          /* mvr_probe_cb_rows */
};
enum { SQVFR_MVS_BACKEND_NONE = 0, SQVFR_MVS_BACKEND_NVAPI = 1, SQVFR_MVS_BACKEND_INSTANCED = 2 };
/* SqvfrHost::multi_view_shaders_count: the service's flags and counters (engine/multi_view_shaders.h). */
enum {
    SQVFR_MVS_COUNT_USABLE = 0,                  /* mvr_probe_usable (0/1) */
    SQVFR_MVS_COUNT_INSTANCED = 1,               /* mvr_probe_instanced (0/1) */
    SQVFR_MVS_COUNT_INSTANCED_LAYOUTS = 2,       /* mvr_probe_instanced_layouts */
    SQVFR_MVS_COUNT_LAYOUTS_TO_CHECK = 3,        /* mvr_probe_layouts_to_check (0/1) */
    SQVFR_MVS_COUNT_LAYOUT_GENERATION = 4,       /* mvr_probe_layout_generation */
    SQVFR_MVS_COUNT_SHADER_GENERATION = 5,       /* mvr_shader_generation */
    SQVFR_MVS_COUNT_PIXEL_SHADER_GENERATION = 6  /* mvr_pixel_shader_generation */
};

/* quad/focus_images.h FocusImagesStart: what the core settles at the session's start, for a mod that renders the
 * focus views itself at the D3D12 level. `device` an ID3D12Device*, `queue` the ID3D12CommandQueue* that presents
 * (both null in `early`). Booleans as int32_t. Starts with its own size (append-only, like the tables). */
typedef struct SqvfrFocusImagesStart {
    uint32_t size;
    void* device;
    void* queue;
    const wchar_t* ini;  /* the launch's ini: the mod reads its own switches there */
    int32_t mode;        /* [experiment] replay_probe: 1/2 cost probes, 3 the focus views */
    int32_t compose;     /* the core composes the focus image with the game's eyes this launch */
    int32_t apiPath;     /* the game's QVFR by this path (the mod's own switches default on) */
    double boxFraction, boxFractionY; /* the focus box: half extent in each eye's NDC (Y 0: as X) */
    double pixelScale, pixelScaleY;   /* focus pixels per eye pixel (Y 0: as X) */
    int32_t post;        /* the focus views' own post (tonemap, bloom, fxaa): needed to compose */
    int32_t dlss;        /* the focus views through the mod's DLSS */
    double dlssScale;    /* their render share (1: DLAA) */
} SqvfrFocusImagesStart;

/* quad/focus_images.h FocusImage: the focus views' image as the core composes it. `image` an ID3D12Resource* (both
 * eyes side by side, after the post, the swapchain's format), `state` its D3D12_RESOURCE_STATES. */
typedef struct SqvfrFocusImage {
    uint32_t size;
    void* image;
    int32_t state;
    double box, boxY;     /* the focus box's half extent in each eye's NDC */
    float offset[2][2];   /* each eye's box centre off its forward axis (the gaze this frame used) */
} SqvfrFocusImage;

/* quad/focus_images.h FocusDlssState: what DLSS runs for the eyes and the focus views (the headset menu's note). */
typedef struct SqvfrFocusDlssState {
    uint32_t size;
    int32_t seen, forcedDlaa;
    int32_t gameQuality;  /* the in-game mode as the game asked (NGX's PerfQuality value) */
    uint32_t width, height, outWidth, outHeight;  /* the eyes' feature as made */
    int32_t eyePreset, focusPreset;
    int32_t focusRunning;
} SqvfrFocusDlssState;

/* quad/focus_images.h FocusImages: a D3D12 mod's own focus views (SqvfrMod::focus_images). Every entry takes the
 * table's `self`; read each only where `size` covers it (null: not offered). Booleans as int32_t. */
typedef struct SqvfrFocusImages {
    uint32_t size; /* sizeof(SqvfrFocusImages) as the mod was built */
    void* self;
    /* xrCreateInstance, before the game makes its device, swap chain or renderer (no device or queue). */
    void (*early)(void* self, const SqvfrFocusImagesStart* start);
    int32_t (*start)(void* self, const SqvfrFocusImagesStart* start);
    void (*frame_end)(void* self);
    /* Where each eye's focus box sits, off its forward axis in the eye's NDC (x right, y up), for the next frame. */
    void (*set_gaze)(void* self, const float ndc[2][2]);
    /* Live: the output size as a share of the eye each way and the render share (0: unchanged). */
    void (*set_size)(void* self, double k, double kY, double renderScale);
    void (*set_box)(void* self, double box, double boxY);
    void (*set_eye_scale)(void* self, double scale);  /* the live periphery: the game's eyes at `scale` (1: off) */
    void (*set_stock)(void* self, int32_t on);        /* no focus views, the game's eyes at launch size */
    void (*set_eye_texture_match)(void* self, double share, double mips);
    int32_t (*focus_image)(void* self, SqvfrFocusImage* out);  /* 0 before the first focus image */
    int32_t (*eye_region)(void* self, float* fx, float* fy);   /* the share of each eye's image in use */
    void (*eye_allow)(void* self, int32_t composed);
    void (*gpu_scope)(void* self, int32_t compositor);
    int32_t (*census)(void* self, uint32_t frames);           /* development builds: the draw census */
    void (*set_live_diag)(void* self, uint32_t bits);
    /* DLSS: the eyes' and the focus views' presets (0: the game's own), at launch before `early` and live. */
    void (*set_dlss_presets)(void* self, int32_t eye, int32_t focus);
    int32_t (*dlss_state)(void* self, SqvfrFocusDlssState* out);  /* 0: nothing to report */
    /* Appended (ACE's fingerprints, 2026-11-27): at xrCreateInstance, before the eyes' sizes and `early`, whether the
     * mod's path may run on the game build in use: 0 leaves the launch as mode=off, `why` (UTF-8, `whyBytes` with its
     * terminator) naming what failed. Not offered: it may. */
    int32_t (*allowed)(void* self, const wchar_t* ini, char* why, uint32_t whyBytes);
    /* 1 once after the mod's path turned itself off while running (the core shows its notice). Not offered: never. */
    int32_t (*take_off_notice)(void* self);
} SqvfrFocusImages;

/* ---- core -> mod ---- */

typedef struct SqvfrHost {
    uint32_t size;  /* sizeof(SqvfrHost) as the core was built */
    uint32_t abi;   /* SQVFR_ABI_VERSION as the core was built */
    uint32_t flags; /* SQVFR_HOST_* */
    /* The game this process is (its id, "ats"), as the core recognised it from the exe. A mod serving several games
     * (one engine, several identities: SCS Software's two truck sims) picks the one it is in from this, and returns
     * that game's table. */
    const char* gameId;
    /* The id of the mod this table was given to (its mods\<id> folder), which names its settings; empty when the core
     * loaded it some other way. */
    const char* modId;

    /* ---- Logs, folders and the mod's settings ---- */

    /* A line into the game's session log (UTF-8, no newline). SQVFR_LOG_DEBUG lines only in a Detailed logs launch. */
    void (*log)(int32_t level, const char* message);
    /* Debug lines are written this launch (a mod skips building costly ones otherwise). */
    int32_t (*log_debug_on)(void);
    /* The launch's ini (the game's settings copy for this run); never null, empty when unknown. */
    const wchar_t* (*ini_path)(void);
    /* The folder the game's session log is in (debug captures and dumps go beside it); never null. */
    const wchar_t* (*log_dir)(void);
    /* The folder for the game's captures (diagnostic images); never null. */
    const wchar_t* (*captures_dir)(void);
    /* The core's own folder (the layer's DLL's): where NVIDIA's and AMD's runtime DLLs it ships sit; never null. */
    const wchar_t* (*core_dir)(void);
    /* The value of setting `key` of this mod (its settings.json, set on the launcher's Game tab; [mod_<modId>] of
     * sim-qvfr.ini; ASCII, as settings.json names its values: "1"/"0" for a toggle, an option's value for a choice, a
     * slider's number) into `out`, terminated. Its length, or -1 when it isn't set (the mod then uses its own
     * default), the key isn't a setting name, or `size` is too small. `host` is this table. sqvfr::setting (mod.hpp)
     * wraps it. */
    int32_t (*mod_setting)(const struct SqvfrHost* host, const char* key, char* out, uint32_t size);

    /* ---- The game's D3D11 calls ---- */

    /* The game's D3D11 immediate context observed at the API level (engine/context_hooks.h): one set of hooks in the
     * process, shared by the core and every mod. `wanted`: bits of SQVFR_D3D11_*; `observers` is copied (as far as
     * its `size` reaches). 1: hooked. */
    int32_t (*d3d11_hooks_install)(void* context, uint32_t wanted, const struct SqvfrD3D11Observers* observers);
    /* context_hooks.h retarget: observing moves to `context` (another immediate context of the game's). */
    int32_t (*d3d11_hooks_retarget)(void* context);
    /* The context's functions hooked again if the game (or another tool) swapped any; call it once a frame. */
    void (*d3d11_hooks_rescan)(void);
    void (*d3d11_hooks_uninstall)(void);
    int32_t (*d3d11_hooks_installed)(void);
    /* Our own calls on the game's thread pass straight through while a bypass is held: 1 enters, 0 leaves (nested). */
    void (*d3d11_hooks_bypass)(int32_t enter);

    /* ---- Multi-view: the core's shader service and NVIDIA's ---- */

    /* The core's multi-view shader service (every vertex shader given its twins at creation, the private-data GUIDs
     * the twins carry: engine/multi_view_shaders.h). One per process. */
    int32_t (*multi_view_shaders_install)(const wchar_t* ini, int32_t attachTwins, int32_t nameShaders);
    void (*multi_view_shaders_device)(void* device);
    void (*multi_view_shaders_option)(int32_t option, int32_t on); /* SQVFR_MVS_* */
    void (*multi_view_shaders_frame_end)(void);
    int32_t (*multi_view_shaders_backend)(void);        /* SQVFR_MVS_BACKEND_* */
    uint64_t (*multi_view_shaders_count)(int32_t what); /* SQVFR_MVS_COUNT_*; 0 for one it doesn't know */
    /* NVIDIA's multi-view through NVAPI (engine/nvapi_stereo.h): what the device supports (`support` an out struct: its
     * `size` set by the mod), two views on a context. */
    void (*nvapi_query)(void* device, struct SqvfrNvapiSupport* support);
    int32_t (*nvapi_set_two_views)(void* context, int32_t on, int32_t independentMasks, uint32_t targetOffset);
    const char* (*nvapi_status_name)(int32_t status);

    /* ---- QVFR ---- */

    /* Where view `view` (0 and 1 the left and right outer views, 2 and 3 their focus views) sits in a game target of
     * `targetWidth` x `targetHeight` (the whole image the game draws its eyes into: for a double-wide target both
     * eyes), as Sim-QVFR's compositor reads it: the layout of qvfr_start, or the last qvfr_set_live_layout, in the
     * image the mod asked for (qvfr_eye_columns: outer views over focus views; else side by side). `out` an out
     * struct. 1, or 0 (`out` untouched) before qvfr_start or for a view outside 0-3. `host` is this table. So a mod
     * draws its views where the core will look for them without doing the core's layout maths. */
    int32_t (*view_rect)(const struct SqvfrHost* host, int32_t view, uint32_t targetWidth, uint32_t targetHeight,
                         SqvfrRect* out);

    /* ---- The machine and the player ---- */

    /* probe/gpu_load.h gpu_load_latest: the last sample of the GPU's load (`out` an out struct). 0: none (`out` cleared). */
    int32_t (*gpu_load_latest)(SqvfrGpuLoad* out);
    /* Called when the core's hang watch fires (probe/hang_watch.h), before it writes its dump. */
    void (*hang_watch_on_fire)(void (*fn)(void));
    /* The player's one eye off (quad/eye_off.h, the game's eyeOff feature): -1 both eyes on, 0 the left off, 1 the
     * right off. */
    int32_t (*eye_off)(void);

    /* ---- Everything else, by name ---- */

    /* A service of the core's by name, at exactly `version` (a table that starts with its own size), or null when the
     * core has none by that name and version. `host` is this table. Sim-QVFR's own mods find services here that are
     * no promise to community mods (src/mod_api/mod_ext.h, not in the SDK); some are theirs alone, among them every
     * way to patch or hook a game's code: a community mod asking for one gets null, and the game's log says so. */
    const void* (*extension)(const struct SqvfrHost* host, const char* name, uint32_t version);

    /* ---- Appended to ABI 1 (2026-11-27): a core older than these has a `size` that doesn't reach them ---- */

    /* "Sim-QVFR is off": the mod's QVFR gave up for this launch, and the game renders as without Sim-QVFR (the mod
     * does its own pass-through: this only says so). `reason`: SQVFR_QVFR_OFF_*, which picks the headset notice's
     * text (an unknown one is SQVFR_QVFR_OFF_GAME_BUILD's); `detail`: what failed, short, English, UTF-8, for the log
     * only (may be null). The first report in the process logs "qvfr off: <game>: <reason> (<modId>: <detail>)" and
     * shows the headset's "Sim-QVFR is off" notice once; later ones only log. Any thread, never blocks. 1 for the
     * first report, 0 for a later one. Only for the whole launch: a frame or a stretch that falls back and comes back
     * is not one. `host` is this table. sqvfr::qvfr_off (mod.hpp) wraps it. */
    int32_t (*qvfr_off)(const struct SqvfrHost* host, int32_t reason, const char* detail);
    /* [experiment] qvfr_off_test: a forced pass-through, to check the notice without a game update (development cores
     * only; 0 in a release). `when` SQVFR_QVFR_OFF_TEST_START: 1 when the mod's start should refuse QVFR as on a build
     * it doesn't know (qvfr_off_test=1). SQVFR_QVFR_OFF_TEST_RUNNING: 1 once qvfr_off_test=N has run N seconds since
     * the first such call (ask it once a frame from the mod's per-frame gate; the clock starts at the first call). The
     * mod then passes through and reports with qvfr_off, as when its own check fails. SQVFR_QVFR_OFF_TEST_VALUE: the value
     * itself, for a mod whose own timed test takes the N. sqvfr::qvfr_off_test wraps it. */
    int32_t (*qvfr_off_test)(int32_t when);

    /* ---- Appended to ABI 1 (2026-11-28) ---- */

    /* Convergence: the core aims both eyes' focus boxes at the point the eyes look at, as far away as the mod's
     * qvfr_fixation_m says (0: parallel boxes, and near things, a dashboard, fall in one eye's box but not the other's).
     * This is the core's reader of that distance from a D3D11 game's scene depth, so a mod only says where its depth is:
     * fixation_create on the game's ID3D11Device (`tag` the log's prefix, e.g. "mygame fixation"; null when the device
     * can't, logged); each frame, on the thread that draws with the device's immediate context, fixation_request with
     * the scene depth (an ID3D11Texture2D, typeless or depth format, read without stalling a frame or two later), the
     * left eye's rectangle in it (x, y, width, height), the pixel at the focus box's centre and the step of the 3x3
     * grid read round it, the box centre's tangents in the eye (x right, y up) and the depth terms (the depth sample
     * = a + b / z, z in metres: a reversed infinite projection is a = 0, b = its near plane in metres), then
     * fixation_frame_end once (a read that came back is taken into the smoothed distance; a line in the log now and
     * then). fixation_metres from any thread is the distance to answer qvfr_fixation_m with (0 before the first read).
     * fixation_destroy at the session's end. sqvfr::Fixation (mod.hpp) wraps it. */
    void* (*fixation_create)(void* d3d11Device, const char* tag);
    void (*fixation_destroy)(void* fixation);
    int32_t (*fixation_request)(void* fixation, void* depthTexture, const int32_t rect[4], int32_t px, int32_t py,
                                int32_t step, double tanX, double tanY, double depthA, double depthB);
    void (*fixation_frame_end)(void* fixation);
    double (*fixation_metres)(void* fixation);
} SqvfrHost;

/* ---- mod -> core ---- */

/* Every entry takes the table's `self` first. Comments name the GameAdapter method an entry mirrors (adapter.h has what
 * each one means); "(query)" marks an int32_t answer where below 0 is the core's default. Opaque pointers: `device` an
 * ID3D11Device*, `eyes` ID3D11Texture2D*, `chain` an XrSwapchain, `enumerate` the next layer's
 * PFN_xrEnumerateSwapchainImages, `frameEnd` a const XrFrameEndInfo* (OpenXR's own C structs). */
typedef struct SqvfrMod {
    uint32_t size; /* sizeof(SqvfrMod) as the mod was built */
    uint32_t abi;  /* SQVFR_ABI_VERSION as the mod was built */
    void* self;    /* passed back as every entry's first argument */
    const char* gameId; /* the game this table is for (SqvfrHost::gameId): the core refuses a table for another */

    /* ---- What the game does: asked at the launch's start ---- */

    int32_t (*has_qvfr)(void* self);                                      /* (query) */
    int32_t (*own_qvfr)(void* self, const wchar_t* ini);                  /* (query) */
    int32_t (*qvfr_composable)(void* self);                               /* (query) */
    int32_t (*qvfr_compose_d3d11)(void* self);                            /* (query) */
    int32_t (*loads_cheeky)(void* self);                                  /* (query) */
    int32_t (*qvfr_eye_columns)(void* self);                              /* (query) */
    int32_t (*qvfr_one_view_size)(void* self);                            /* (query) */
    int32_t (*qvfr_separate_views)(void* self);                           /* (query) */
    int32_t (*qvfr_live_resolution)(void* self);                          /* (query) */
    int32_t (*attaches_action_sets)(void* self);                          /* (query) */
    int32_t (*observes_d3d11)(void* self);                                /* (query) */
    int32_t (*wants_gaze)(void* self);                                    /* (query) */
    int32_t (*shows_overlay)(void* self);                                 /* (query) */
    uint32_t (*hang_watch_s)(void* self);                                 /* 0: the core's default */

    /* ---- The session ---- */

    void (*early_start)(void* self, const wchar_t* ini);
    void (*instance_created)(void* self, const wchar_t* ini, const wchar_t* mode);
    void (*views_offered)(void* self, uint32_t width, uint32_t height);
    void (*session_created)(void* self, int32_t probed);
    void (*d3d11_session)(void* self, void* device);
    void (*session_running)(void* self, int32_t running);
    void (*session_destroyed)(void* self);
    void (*frame_end)(void* self);
    void (*swapchain_acquired)(void* self, uint64_t chain, uint32_t index, void* enumerate);
    void (*swapchain_releasing)(void* self, uint64_t chain);
    void (*swapchain_destroyed)(void* self, uint64_t chain);
    /* Null: the frame as it was. */
    const void* (*adjust_frame_end)(void* self, const void* frameEnd, void* enumerate);
    void (*visibility_mask_taken)(void* self, uint32_t viewIndex);

    /* ---- QVFR ---- */

    int32_t (*qvfr_start)(void* self, const SqvfrQvfrStart* start);
    void (*qvfr_set_gaze)(void* self, const float tan[2][2], const int32_t valid[2], int32_t gazeSample);
    void (*qvfr_set_live_layout)(void* self, const SqvfrLayout* live);
    void (*qvfr_set_live)(void* self, double focusFraction, double focusFractionY, double cullScale, int32_t gaze);
    void (*qvfr_set_focus_mask)(void* self, int32_t on, const SqvfrFocusArea* area, int32_t marginTexels);
    void (*qvfr_set_focus_visible)(void* self, const float visible[4]);
    void (*qvfr_set_look)(void* self, double feather, double cornerRadius, int32_t border, const float color[4]);
    void (*live_view)(void* self, const SqvfrLiveView* view);
    void (*qvfr_set_dlss)(void* self, const SqvfrDlssSettings* settings);
    int32_t (*qvfr_dlss_held)(void* self);
    void (*qvfr_target_sizes)(void* self, int32_t render[2], int32_t output[2]);
    int32_t (*qvfr_eye_extent)(void* self, uint32_t width[2], uint32_t height[2]);
    void* (*qvfr_views_atlas)(void* self, void* const eyes[2], float uv[4][4]);
    int32_t (*qvfr_take_frame)(void* self, SqvfrViews4Frame* frame);
    int32_t (*qvfr_latest_frame)(void* self, SqvfrViews4Frame* frame);
    /* Convergence: how far away the player looks, in metres (the depth at the focus box's centre); 0: the boxes stay
     * parallel. The core's reader does the work: host->fixation_* (sqvfr::Fixation). */
    double (*qvfr_fixation_m)(void* self);
    void (*qvfr_note_views)(void* self, const SqvfrView* views, uint32_t count);
    void (*qvfr_jitter_views)(void* self, SqvfrView* views, uint32_t count);
    void (*qvfr_frame_end)(void* self);
    int32_t (*qvfr_multi_view)(void* self);                               /* SQVFR_MULTI_VIEW_* */
    /* A D3D12 game whose mod renders the focus views itself (the core composes them): its table, for the process.
     * Null: none (the core's own QVFR paths). */
    const SqvfrFocusImages* (*focus_images)(void* self);

    /* ---- Everything else, by name ---- */

    /* A further table of the mod's by name, at exactly `version` (it starts with its own size, then its `self`), or
     * null. The core asks once, at load, for the one-game features it knows by name (src/mod_api/mod_ext.h: road
     * focus, car lighting...); a community mod answers null. */
    const void* (*extension)(void* self, const char* name, uint32_t version);
} SqvfrMod;

/* The mod's one export (SQVFR_MOD_ENTRY_NAME). `host` lives for the process. Null: the mod refuses this core (it logs
 * why through host->log first). */
typedef const SqvfrMod* (*SqvfrModEntry)(const SqvfrHost* host);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SIM_QVFR_MOD_API_H */
