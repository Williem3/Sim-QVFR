#include "settings_menu.h"

#include "corner_fit.h"
#include "focus_mask.h"
#include "fov_crop.h"
#include "look_to_show.h"
#include "views4_layout.h"
#include "two_view_atlas.h"

#include <algorithm>
#include <cmath>

#include <windows.h>

#include "../ini.h"
#include "../lang.h"

namespace simqvfr {
namespace {

// The menu's words in the player's language for the panel (`shown`), or in English for the log ("settings menu: ...
// -> ..." stays English whatever the language). Literals passed here are marked I18N for tools/lang_extract.py.
struct Words {
    bool shown = true;
    const wchar_t* t(const wchar_t* english) const { return shown ? lang::tr(english) : english; }
    std::wstring f(const wchar_t* english, std::initializer_list<std::pair<const wchar_t*, std::wstring>> args) const {
        return shown ? lang::trf(english, args) : lang::fill(english, args);
    }
};

struct Spec {
    MenuItem item;
    const wchar_t* label;
    int min, max, step;
};

// A slider of the shared table's key (qvfr_settings.h), so the menu's ranges and steps are the launcher's and the layer's.
constexpr Spec spec_of(MenuItem item, const wchar_t* label, const IniInt& k) { return {item, label, k.min, k.max, k.step}; }
static_assert(kCropTop.max == static_cast<int>(kCropMax * 100), "the table's crop sides are fov_crop.h's kCropMax");

constexpr Spec kSpecs[] = {
    spec_of(MenuItem::Periphery, I18N(L"Periphery resolution"), kPeripheryScale),
    spec_of(MenuItem::Density, I18N(L"Focus density"), kFocusDensity),
    spec_of(MenuItem::ObjectDetail, I18N(L"Object detail"), kObjectDetail),
    spec_of(MenuItem::Sharpening, I18N(L"Sharpening"), kSharpenPercent),
    spec_of(MenuItem::TextureMatch, I18N(L"Periphery texture match"), kPeripheryTextureMatch),
    spec_of(MenuItem::TextureDetailOn, I18N(L"Lower periphery texture detail"), kPeripheryDetailLower),
    spec_of(MenuItem::TextureDetailMips, I18N(L"Periphery texture detail drop"), kPeripheryDetailMips),
    // The Colour page (color_grade.h): the switch, exposure in tenths of a stop, the rest in percent.
    spec_of(MenuItem::ColorOn, I18N(L"Colour correction"), kColorCorrection),
    spec_of(MenuItem::ColorExposure, I18N(L"Exposure"), kColorExposure),
    spec_of(MenuItem::ColorBrightness, I18N(L"Brightness"), kColorBrightness),
    spec_of(MenuItem::ColorContrast, I18N(L"Contrast"), kColorContrast),
    spec_of(MenuItem::ColorSaturation, I18N(L"Saturation"), kColorSaturation),
    // Game Lighting Enhancement (car_lighting.h): the switch, then percent each.
    spec_of(MenuItem::CarLightOn, I18N(L"Game Lighting Enhancement"), kCarLight),
    {MenuItem::CarLightQuality, I18N(L"Quality"), 0, kCarLightPresets - 1, 1},
    spec_of(MenuItem::CarLightFill, I18N(L"Fill light"), kCarLightFill),
    spec_of(MenuItem::CarLightOcclusion, I18N(L"Ambient occlusion"), kCarLightOcclusion),
    spec_of(MenuItem::CarLightHighlights, I18N(L"Highlights"), kCarLightHighlights),
    spec_of(MenuItem::CarLightGloss, I18N(L"Paint gloss"), kCarLightGloss),
    spec_of(MenuItem::CarLightSmooth, I18N(L"Smoothing"), kCarLightSmooth),
    spec_of(MenuItem::CarLightShadows, I18N(L"Floodlight shadows"), kCarLightShadows),
    spec_of(MenuItem::CarLightDetail, I18N(L"Paint detail"), kCarLightDetail),
    spec_of(MenuItem::CarLightReflections, I18N(L"Lacquer reflections"), kCarLightReflections),
    spec_of(MenuItem::CarLightHeadlights, I18N(L"Headlight highlights"), kCarLightHeadlights),
    spec_of(MenuItem::CarLightGround, I18N(L"Shadows on the ground"), kCarLightGround),
    spec_of(MenuItem::CarLightNightVision, I18N(L"Night vision colour"), kCarLightNightVision),
    spec_of(MenuItem::EyeOff, I18N(L"Eye off"), kEyeOff),  // [quad] eye_off: none, left, right
    // Steps of kFocusQuadDistances.
    {MenuItem::FocusQuadDistance, I18N(L"Focus quad distance"), 0, kFocusQuadSteps - 1, 1},
    // [experiment] focus_layer_alpha (with focus_layer on): the focus layer's edge modes 0-8.
    {MenuItem::FocusLayerEdge, I18N(L"Focus layer edge"), 0, 8, 1},
    spec_of(MenuItem::Width, I18N(L"Focus width"), kFocusPercent),
    spec_of(MenuItem::Height, I18N(L"Focus height"), kFocusHeightPercent),
    spec_of(MenuItem::Feather, I18N(L"Feather"), kFeatherPercent),
    spec_of(MenuItem::Corners, I18N(L"Corner radius"), kCornerRadiusPercent),
    spec_of(MenuItem::Outline, I18N(L"Show focus outline"), kDebugBorder),
    spec_of(MenuItem::FocusCorridor, I18N(L"Road focus"), kFocusCorridor),
    spec_of(MenuItem::FocusCorridorWidth, I18N(L"Road width"), kFocusCorridorWidth),
    spec_of(MenuItem::FocusCorridorHeight, I18N(L"Road height"), kFocusCorridorHeight),
    spec_of(MenuItem::FocusCorridorPreset, I18N(L"Cockpit preset"), kFocusCorridorPreset),
    spec_of(MenuItem::FocusCorridorSpread, I18N(L"Road widening"), kFocusCorridorSpread),
    spec_of(MenuItem::FocusCorridorBlend, I18N(L"Road edge blend"), kFocusCorridorBlend),
    spec_of(MenuItem::FocusCorridorShow, I18N(L"Show Road focus area"), kFocusCorridorShow),
    spec_of(MenuItem::EyeTracking, I18N(L"Foveated mode"), kGaze),
    {MenuItem::FocusOffset, I18N(L"Gaze offset"), -kFocusOffsetMax, kFocusOffsetMax, 1},
    {MenuItem::FocusOffsetX, I18N(L"Horizontal gaze offset"), -kFocusOffsetMax, kFocusOffsetMax, 1},
    {MenuItem::GazeDeadzone, I18N(L"Gaze dead-zone"), 0, kGazeDeadzoneMax, 5},  // tenths of a degree, 0.5 a step
    // The Foveation section's Custom shape: which point, then its place, percent of the box from its centre
    // (focus_shape.h's kFocusPointReach).
    {MenuItem::Shape, I18N(L"Shape"), 0, 1, 1},
    {MenuItem::ShapePoint, I18N(L"Adjust point"), 0, kFocusPointsMax - 1, 1},
    {MenuItem::ShapePointY, I18N(L"Up/Down"), -kFocusPointReach, kFocusPointReach, 1},
    {MenuItem::ShapePointX, I18N(L"Left/Right"), -kFocusPointReach, kFocusPointReach, 1},
    // The performance overlay's place, degrees (the launcher's sliders).
    {MenuItem::Overlay, I18N(L"Show the overlay"), 0, 1, 1},
    {MenuItem::ShowcaseStock, I18N(L"Rendering"), 0, 1, 1},
    {MenuItem::AbTable, I18N(L"A/B table"), 0, 1, 1},
    {MenuItem::OverlayYaw, I18N(L"Horizontal"), -kOsdYawMax, kOsdYawMax, 1},
    {MenuItem::OverlayPitch, I18N(L"Vertical"), -kOsdPitchMax, kOsdPitchMax, 1},
    {MenuItem::OverlayWidth, I18N(L"Size"), kOsdWidthMin, kOsdWidthMax, 1},
    // The clock's place, degrees (its size: the launcher's slider).
    {MenuItem::Clock, I18N(L"Show the clock"), 0, 1, 1},
    {MenuItem::ClockYaw, I18N(L"Horizontal"), -kClockYawMax, kClockYawMax, 1},
    {MenuItem::ClockPitch, I18N(L"Vertical"), -kClockPitchMax, kClockPitchMax, 1},
    {MenuItem::ClockWidth, I18N(L"Size"), kClockWidthMin, kClockWidthMax, 1},
    {MenuItem::Clock24, I18N(L"24-hour clock"), 0, 1, 1},
    {MenuItem::OverlayStyle, I18N(L"Overlay style"), 0, 1, 1},
    {MenuItem::LookToShow, I18N(L"Look to show"), 0, 1, 1},
    {MenuItem::RegulatorGauges, I18N(L"Regulator gauges"), 0, 1, 1},
    {MenuItem::LookToShowDim, I18N(L"Hidden opacity"), 0, kLookDimMax, kLookDimStep},  // percent
    {MenuItem::ClockLookToShow, I18N(L"Look to show"), 0, 1, 1},
    {MenuItem::ClockLookDim, I18N(L"Hidden opacity"), 0, kLookDimMax, kLookDimStep},
    // The panel's place, degrees (the launcher's kMenuYawRange, kMenuPitchRange, kMenuWidthRange).
    {MenuItem::MenuYaw, I18N(L"Horizontal"), -kMenuYawMax, kMenuYawMax, 1},
    {MenuItem::MenuPitch, I18N(L"Vertical"), -kMenuPitchMax, kMenuPitchMax, 1},
    {MenuItem::MenuWidth, I18N(L"Size"), kMenuWidthMin, kMenuWidthMax, 1},
    // The page switch.
    {MenuItem::Page, I18N(L"Page"), 0, 1, 1},
    {MenuItem::OwnFgAutomatic, I18N(L"Mode"), 0, 1, 1},
    {MenuItem::OwnFgPacing, I18N(L"Frame pacing"), 0, 1, 1},
    {MenuItem::OwnFgBelow, I18N(L"Use 2x below"), kFramegenAutoBelow.min, kFramegenAutoBelow.max, kFramegenAutoBelow.step},
    {MenuItem::OwnFgHeadroom, I18N(L"Headroom before full rate"), kFramegenAutoHeadroom.min, kFramegenAutoHeadroom.max,
     kFramegenAutoHeadroom.step},
    // The View & helmet section's crop: shares of each eye's view removed at each side (fov_crop.h's kCropMax).
    spec_of(MenuItem::Crop, I18N(L"Crop the view"), kCropEnabled),
    spec_of(MenuItem::CropTop, I18N(L"Top"), kCropTop),
    spec_of(MenuItem::CropBottom, I18N(L"Bottom"), kCropBottom),
    spec_of(MenuItem::CropOuter, I18N(L"Outer side (temple)"), kCropOuter),
    spec_of(MenuItem::CropInner, I18N(L"Inner side (nose)"), kCropInner),
    {MenuItem::Helmet, I18N(L"Show a helmet"), 0, 1, 1},
    {MenuItem::HelmetRim, I18N(L"Rim"), 0, kHelmetRimMax, 1},
    {MenuItem::HelmetCorners, I18N(L"Corners"), 0, kHelmetCornersMax, 10},
    {MenuItem::HelmetLight, I18N(L"Lighting"), 0, kHelmetLightMax, kHelmetLightStep},
    {MenuItem::HelmetDebug, I18N(L"Show helmet light"), 0, 1, 1},
    {MenuItem::Visor, I18N(L"Visor"), 0, 2, 1},
    {MenuItem::HelmetSize, I18N(L"Size"), kHelmetSizeMin, kHelmetSizeMax, 5},
    {MenuItem::HelmetHeight, I18N(L"Height"), -kHelmetHeightMax, kHelmetHeightMax, 1},
    {MenuItem::HelmetDepth, I18N(L"Depth"), 0, kHelmetDepthMax, 1},
    {MenuItem::HelmetDetail, I18N(L"Detail"), 0, 1, 1},
    {MenuItem::Optimize, I18N(L"Auto-fit to headset rate"), 0, 0, 1},
    {MenuItem::Profile, I18N(L"Profile"), 0, 0, 1},
    {MenuItem::HotkeyFooter, I18N(L"Show the hotkeys under the menu"), 0, 1, 1},
    spec_of(MenuItem::CpuIsolateMain, I18N(L"Give the main thread a core of its own"), kCpuIsolateMain),
    spec_of(MenuItem::Turbo, I18N(L"Turbo mode"), kTurbo),
    // The DLSS page (Sim-QVFR's own; engine/dlss_settings.h's choices).
    {MenuItem::DlssOn, I18N(L"Use DLSS"), 0, 1, 1},
    {MenuItem::DlssUpscaler, I18N(L"Upscaler"), 0, 1, 1},
    {MenuItem::DlssFsrVersion, I18N(L"FSR version"), 0, 1, 1},
    {MenuItem::DlssFocusMode, I18N(L"Focus views"), 0, 0, 1},
    {MenuItem::DlssFocusPreset, I18N(L"Focus preset"), 0, 0, 1},
    {MenuItem::DlssEyePreset, I18N(L"Periphery preset"), 0, 0, 1},
    {MenuItem::DlssSharpening, I18N(L"Texture sharpening"), 0, 0, 1},
    {MenuItem::DlssLightGlow, I18N(L"Light glow"), 0, 0, 1},
    // The DLSS-NR page (engine/nr_settings.h's ranges).
    {MenuItem::NrOn, I18N(L"Use DLSS-NR"), 0, 1, 1},
    {MenuItem::NrIntensity, I18N(L"Intensity"), 0, 100, 5},
    {MenuItem::NrStyle, I18N(L"Style"), 0, 2, 1},
    {MenuItem::NrPreset, I18N(L"Preset"), 0, 2, 1},
    {MenuItem::NrLocalTone, I18N(L"Local tone"), 0, 200, 10},
    {MenuItem::NrLocalStructure, I18N(L"Local structure"), 0, 200, 10},
    {MenuItem::NrAutoMask, I18N(L"Auto mask"), 0, 1, 1},
    {MenuItem::NrOrder, I18N(L"Runs"), 0, 1, 1},
    {MenuItem::NrFocusScale, I18N(L"Focus working size"), kNrScaleMin, 100, 5},
    {MenuItem::NrEdgeBlend, I18N(L"Edge blend"), 0, kNrEdgeMax, 2},
    {MenuItem::NrPeriphery, I18N(L"Periphery too"), 0, 1, 1},
    {MenuItem::NrPeripheryScale, I18N(L"Periphery working size"), kNrScaleMin, 100, 5},
    {MenuItem::NrPeripheryCoverage, I18N(L"Periphery covered"), kNrCoverageMin, 100, 10},
    {MenuItem::NrLimit, I18N(L"Working size limit"), kNrLimitMin, kNrLimitMax, 1},  // tenths of a megapixel a view
    // The sections: the launcher's card names (HeadDlss: "FSR" while FSR runs the views, menu_lines).
    {MenuItem::HeadResolution, I18N(L"Resolution"), 0, 0, 0},
    {MenuItem::HeadFoveation, I18N(L"Foveation"), 0, 0, 0},
    {MenuItem::HeadView, I18N(L"View & helmet"), 0, 0, 0},
    {MenuItem::HeadDlss, L"DLSS", 0, 0, 0},
    {MenuItem::HeadNr, L"DLSS-NR", 0, 0, 0},
    {MenuItem::HeadOwnFg, I18N(L"Frame generation"), 0, 0, 0},
    {MenuItem::HeadMenu, I18N(L"Headset menu"), 0, 0, 0},
    {MenuItem::HeadOverlay, I18N(L"Performance overlay"), 0, 0, 0},
    {MenuItem::HeadClock, I18N(L"Clock"), 0, 0, 0},
    {MenuItem::HeadVision, I18N(L"Vision"), 0, 0, 0},
    {MenuItem::HeadShowcase, I18N(L"Showcase"), 0, 0, 0},
    {MenuItem::HeadCpu, L"CPU", 0, 0, 0},
    {MenuItem::HeadColor, I18N(L"Colour"), 0, 0, 0},
    {MenuItem::HeadCarLight, I18N(L"Game Lighting Enhancement"), 0, 0, 0},
};

// AMD FSR runs the DLSS page's views: a PC without an NVIDIA RTX card, or the experiment's Upscaler on FSR.
bool fsr_runs(const SettingsMenu& menu) {
    return menu.launch.fsrPc || (menu.launch.fsr && menu.values.dlss.upscaler == 1);
}

// ACE's Four views under the game's MSAA: the focus views take the game's MSAA too, so the Focus views row shows it and
// can't be changed (DLSS modes don't apply there).
bool focus_game_msaa(const SettingsMenu& menu) {
    return menu.launch.apiMultiView && menu.launch.apiDlss &&
           (menu.focusMode.gameAa == MenuFocusMode::GameAa::Msaa || menu.focusMode.off == FocusModeOff::Msaa);
}
// ... the game's FSR handed to the core's focus AA: at Native AA FSR upscales the focus views (the notes and row say FSR
// and Native AA, never DLAA); below it the focus views stop.
bool focus_fsr_native(const SettingsMenu& menu) {
    return menu.launch.apiMultiView && menu.launch.apiDlss && menu.focusMode.gameAa == MenuFocusMode::GameAa::FsrNative;
}
bool focus_fsr_below(const SettingsMenu& menu) {
    return menu.launch.apiMultiView && menu.launch.apiDlss && menu.focusMode.gameAa == MenuFocusMode::GameAa::FsrBelow;
}
// ... the core draws the focus views smaller than asked (no focus textures: at most the eye's own size).
bool focus_core_capped(const SettingsMenu& menu) {
    const MenuFocusMode& f = menu.focusMode;
    return menu.launch.apiMultiView && f.capped && f.askedW > 0 && f.askedH > 0 && f.drawnW > 0 && f.drawnH > 0;
}

const Spec& spec(MenuItem item) {
    for (const Spec& s : kSpecs)
        if (s.item == item)
            return s;
    return kSpecs[0];
}

// The DLSS-NR page's values: a number of NrSettings', or (`flag`) one of its switches. Neither: not its item.
int* nr_number(NrSettings& n, MenuItem item) {
    switch (item) {
    case MenuItem::NrIntensity: return &n.intensity;
    case MenuItem::NrStyle: return &n.style;
    case MenuItem::NrPreset: return &n.preset;
    case MenuItem::NrLocalTone: return &n.localTone;
    case MenuItem::NrLocalStructure: return &n.localStructure;
    case MenuItem::NrFocusScale: return &n.focusScale;
    case MenuItem::NrEdgeBlend: return &n.edgeBlend;
    case MenuItem::NrPeripheryScale: return &n.peripheryScale;
    case MenuItem::NrPeripheryCoverage: return &n.peripheryCoverage;
    case MenuItem::NrLimit: return &n.workingLimit;
    default: return nullptr;
    }
}
bool* nr_flag(NrSettings& n, MenuItem item) {
    switch (item) {
    case MenuItem::NrOn: return &n.on;
    case MenuItem::NrAutoMask: return &n.autoMask;
    case MenuItem::NrOrder: return &n.beforeDlss;
    case MenuItem::NrPeriphery: return &n.periphery;
    default: return nullptr;
    }
}

int* value_of(MenuValues& v, MenuItem item) {
    switch (item) {
    case MenuItem::Periphery: return &v.periphery;
    case MenuItem::Density: return &v.density;
    case MenuItem::ObjectDetail: return &v.objectDetail;
    case MenuItem::Sharpening: return &v.sharpen;
    case MenuItem::TextureMatch: return &v.textureMatch;
    case MenuItem::TextureDetailMips: return &v.textureDetailMips;
    case MenuItem::ColorExposure: return &v.color.exposure;
    case MenuItem::ColorBrightness: return &v.color.brightness;
    case MenuItem::ColorContrast: return &v.color.contrast;
    case MenuItem::ColorSaturation: return &v.color.saturation;
    case MenuItem::CarLightFill: return &v.carLight.fill;
    case MenuItem::CarLightOcclusion: return &v.carLight.occlusion;
    case MenuItem::CarLightHighlights: return &v.carLight.highlights;
    case MenuItem::CarLightGloss: return &v.carLight.gloss;
    case MenuItem::CarLightSmooth: return &v.carLight.smooth;
    case MenuItem::EyeOff: return &v.eyeOff;
    case MenuItem::FocusQuadDistance: return &v.focusQuadStep;
    case MenuItem::FocusLayerEdge: return &v.focusLayerAlpha;
    case MenuItem::Width: return &v.width;
    case MenuItem::Height: return &v.height;
    case MenuItem::Feather: return &v.feather;
    case MenuItem::FocusCorridorWidth: return &v.focusCorridorWidth;
    case MenuItem::FocusCorridorHeight: return &v.focusCorridorHeight;
    case MenuItem::FocusCorridorPreset: return &v.focusCorridorPreset;
    case MenuItem::FocusCorridorSpread: return &v.focusCorridorSpread;
    case MenuItem::FocusCorridorBlend: return &v.focusCorridorBlend;
    case MenuItem::Corners: return &v.corners;
    case MenuItem::FocusOffset: return &v.offset.for_mode(v.eyeTracking);
    case MenuItem::GazeDeadzone: return &v.gazeDeadzone;
    case MenuItem::OwnFgBelow: return &v.fgAutoBelow;
    case MenuItem::OwnFgHeadroom: return &v.fgAutoHeadroom;
    case MenuItem::FocusOffsetX: return &v.offset.for_mode_x(v.eyeTracking);
    case MenuItem::MenuYaw: return &v.placement.yaw;
    case MenuItem::MenuPitch: return &v.placement.pitch;
    case MenuItem::MenuWidth: return &v.placement.width;
    case MenuItem::OverlayYaw: return &v.overlay.yaw;
    case MenuItem::OverlayPitch: return &v.overlay.pitch;
    case MenuItem::OverlayWidth: return &v.overlay.width;
    case MenuItem::LookToShowDim: return &v.overlay.lookDim;
    case MenuItem::ClockLookDim: return &v.clock.lookDim;
    case MenuItem::ClockYaw: return &v.clock.yaw;
    case MenuItem::ClockPitch: return &v.clock.pitch;
    case MenuItem::ClockWidth: return &v.clock.width;
    case MenuItem::CropTop: return &v.cropTop;
    case MenuItem::CropBottom: return &v.cropBottom;
    case MenuItem::CropOuter: return &v.cropOuter;
    case MenuItem::CropInner: return &v.cropInner;
    case MenuItem::HelmetRim: return &v.helmet.rim;
    case MenuItem::HelmetCorners: return &v.helmet.corners;
    case MenuItem::HelmetLight: return &v.helmet.light;
    case MenuItem::HelmetSize: return &v.helmet.size;
    case MenuItem::HelmetHeight: return &v.helmet.height;
    default: return nullptr;
    }
}

// Only a value that differs is written: a step changes one key of the ~50 written (ini_put.h).
bool write(const wchar_t* ini, const wchar_t* section, const wchar_t* key, int value) {
    return ini_put(ini, section, key, value);
}

bool write(const wchar_t* ini, const IniInt& k, int value) { return ini_put(ini, k.section, k.key, value); }

}  // namespace

std::vector<MenuItem> menu_items() {
    std::vector<MenuItem> items = {MenuItem::Periphery, MenuItem::Density};
    items.insert(items.end(), {MenuItem::Width, MenuItem::Height, MenuItem::Feather, MenuItem::Corners,
                               MenuItem::Outline, MenuItem::EyeTracking, MenuItem::FocusOffset, MenuItem::GazeDeadzone});
    return items;
}

namespace {

// The View page: the launcher's View & helmet card, as the game has it.
bool view_section(const SettingsMenu& menu) { return menu.launch.cropPage || menu.launch.helmetPage; }
// The Colour page: a game whose compositor runs (as sharpening).
bool color_section(const SettingsMenu& menu) { return menu.launch.sharpening; }

}  // namespace

std::vector<MenuPage> menu_pages(const SettingsMenu& menu) {
    std::vector<MenuPage> pages = {MenuPage::Picture};
    if (menu.launch.nrPage || menu.launch.ownNr)  // DLSS-NR's own page, after the Picture page's DLSS
        pages.push_back(MenuPage::Nr);
    pages.push_back(MenuPage::Foveation);
    if (color_section(menu))  // after Foveation, at the user's ask
        pages.push_back(MenuPage::Color);
    if (view_section(menu))
        pages.push_back(MenuPage::View);
    pages.push_back(MenuPage::Headset);
    pages.push_back(MenuPage::Game);  // every game and method: the CPU card
    for (const MenuMod& m : menu.mods)  // the mods' own settings, a page each, after Sim-QVFR's
        if (menu_mod_has_page(m))
            pages.push_back(MenuPage::Mod);
    return pages;
}

MenuPage menu_page(const SettingsMenu& menu) {
    const std::vector<MenuPage> pages = menu_pages(menu);
    return pages[std::clamp(menu.page, 0, static_cast<int>(pages.size()) - 1)];
}

namespace {

// A mod's entry the menu shows: a value of its own, or a preset (texts and images are the launcher's card's only).
bool mod_line_kind(const mod_api::ModSetting& s) { return s.has_value() || s.kind == mod_api::ModSetting::Kind::Preset; }

}  // namespace

bool menu_mod_has_page(const MenuMod& mod) {
    return std::any_of(mod.settings.begin(), mod.settings.end(), mod_line_kind);
}

namespace {

// The mod of page `index` (menu_pages' order: the mods' pages last, in menu.mods' order), or -1.
int mod_of_page(const SettingsMenu& menu, int index) {
    const std::vector<MenuPage> pages = menu_pages(menu);
    if (index < 0 || index >= static_cast<int>(pages.size()) || pages[index] != MenuPage::Mod)
        return -1;
    int nth = 0;  // which of the mods' pages
    for (int i = 0; i < index; ++i)
        nth += pages[i] == MenuPage::Mod;
    for (size_t m = 0; m < menu.mods.size(); ++m)
        if (menu_mod_has_page(menu.mods[m]) && nth-- == 0)
            return static_cast<int>(m);
    return -1;
}

// The mod's page: its entries in settings.json's order, each section's heading over its own (a section with nothing
// shown left out), what its show_if hides left out.
void mod_page_items(const MenuMod& m, std::vector<MenuItem>& items) {
    const size_t n = std::min(m.settings.size(), static_cast<size_t>(mod_api::kModSettingsMax));
    int heading = -2;  // the section whose heading is in: -1 the mod's own (entries before any section)
    for (size_t k = 0; k < n; ++k) {
        const mod_api::ModSetting& s = m.settings[k];
        if (!mod_line_kind(s) || !mod_api::mod_setting_shown(m.settings, k, m.values))
            continue;
        if (s.section != heading) {
            heading = s.section;
            items.push_back(menu_mod_head(heading < 0 ? mod_api::kModSettingsMax : heading));
        }
        items.push_back(menu_mod_item(static_cast<int>(k)));
    }
}

// One key on mod entry `k`: a toggle flips; a choice and a preset step through their options (the ends hold; a preset
// from Custom to its first or last, setting what it sets); a slider and a number step by their step, a number with
// more than kModNumberKeySteps steps by a whole multiple of its step, so its range takes at most that many presses.
constexpr long long kModNumberKeySteps = 200;
bool mod_key(MenuMod& m, size_t k, int step) {
    using Kind = mod_api::ModSetting::Kind;
    const mod_api::ModSetting& s = m.settings[k];
    if (!mod_api::mod_setting_enabled(m.settings, k, m.values))
        return false;
    if (s.kind == Kind::Preset) {
        const int count = static_cast<int>(s.options.size());
        const int at = mod_api::mod_preset_selected(s, m.values);
        const int next = at < 0 ? (step > 0 ? 0 : count - 1) : std::clamp(at + step, 0, count - 1);
        if (next == at || count == 0)
            return false;
        for (const auto& [key, value] : s.options[static_cast<size_t>(next)].set)
            m.values[key] = value;
        return true;
    }
    if (!s.has_value())
        return false;
    std::string& value = m.values[s.key];
    if (value.empty())
        value = s.def;
    const std::string before = value;
    if (s.kind == Kind::Toggle) {
        value = value == "1" ? "0" : "1";
    } else if (s.kind == Kind::Choice) {
        int at = 0;
        for (size_t o = 0; o < s.options.size(); ++o)
            if (s.options[o].value == value)
                at = static_cast<int>(o);
        value = s.options[static_cast<size_t>(std::clamp(at + step, 0, static_cast<int>(s.options.size()) - 1))].value;
    } else {
        double v = 0;
        if (!mod_api::mod_slider_value(value, s, v))
            mod_api::mod_slider_value(s.def, s, v);
        const long long count = s.step_count();
        const long long per = s.kind == Kind::Number && count > kModNumberKeySteps
                                  ? (count + kModNumberKeySteps - 1) / kModNumberKeySteps
                                  : 1;
        v = std::clamp(v + static_cast<double>(step * per) * s.step, s.min, s.max);
        value = mod_api::mod_number_text(v, s);
    }
    return value != before;
}

}  // namespace

int menu_page_mod(const SettingsMenu& menu) {
    const int pages = static_cast<int>(menu_pages(menu).size());
    return mod_of_page(menu, std::clamp(menu.page, 0, pages - 1));
}

std::vector<MenuItem> menu_page_items(const SettingsMenu& menu) {
    std::vector<MenuItem> items = {MenuItem::Page};
    const auto add = [&items](std::initializer_list<MenuItem> more) { items.insert(items.end(), more); };
    const MenuLaunch& l = menu.launch;
    const MenuValues& v = menu.values;
    const MenuPage page = menu_page(menu);
    if (page == MenuPage::Mod) {  // a mod's own settings, as its settings.json lists them
        const int mod = menu_page_mod(menu);
        if (mod >= 0)
            mod_page_items(menu.mods[static_cast<size_t>(mod)], items);
    } else if (page == MenuPage::Headset) {  // the launcher's Headset tab: its cards in its order
        add({MenuItem::HeadMenu, MenuItem::MenuYaw, MenuItem::MenuPitch, MenuItem::MenuWidth, MenuItem::HotkeyFooter,
             MenuItem::HeadOverlay, MenuItem::Overlay});
        if (v.overlay.enabled) {  // its style, place and look to show while it shows, as the launcher reveals them
            add({MenuItem::OverlayStyle, MenuItem::OverlayYaw, MenuItem::OverlayPitch, MenuItem::OverlayWidth,
                 MenuItem::LookToShow});
            if (v.overlay.lookToShow)
                add({MenuItem::LookToShowDim});
            if (l.regulator)  // a game with a GPU regulator: its gauges beside the full card
                add({MenuItem::RegulatorGauges});
        }
        add({MenuItem::HeadClock, MenuItem::Clock});
        if (v.clock.enabled) {
            add({MenuItem::ClockYaw, MenuItem::ClockPitch, MenuItem::ClockWidth, MenuItem::ClockLookToShow});
            if (v.clock.lookToShow)
                add({MenuItem::ClockLookDim});
        }
        add({MenuItem::Clock24});  // with the clock off too: the overlay's card shows the time
        if (l.showcase)  // a game with it: Stock or QVFR, and the overlay's A/B table
            add({MenuItem::HeadShowcase, MenuItem::ShowcaseStock, MenuItem::AbTable});
    } else if (page == MenuPage::Nr) {  // DLSS-NR: its switch where the player's DLL is there, its settings while on
        items.push_back(MenuItem::HeadNr);
        if (l.ownNr) {
            items.push_back(MenuItem::NrOn);
            if (v.nr.on) {
                add({MenuItem::NrIntensity, MenuItem::NrStyle, MenuItem::NrPreset, MenuItem::NrLocalTone,
                     MenuItem::NrLocalStructure, MenuItem::NrAutoMask, MenuItem::NrOrder, MenuItem::NrFocusScale,
                     MenuItem::NrLimit, MenuItem::NrEdgeBlend, MenuItem::NrPeriphery});
                if (v.nr.periphery)
                    add({MenuItem::NrPeripheryScale, MenuItem::NrPeripheryCoverage});
            }
        }
    } else if (page == MenuPage::Game) {
        add({MenuItem::HeadCpu, MenuItem::CpuIsolateMain, MenuItem::Turbo});
        if (l.ownFg) {  // Sim-QVFR's frame generation: pacing (where supported) and Automatic's two settings
            add({MenuItem::HeadOwnFg, MenuItem::OwnFgAutomatic});
            if (v.fgOn && l.ownFgInterp)
                items.push_back(MenuItem::OwnFgPacing);
            if (v.fgOn && v.fgAutomatic)
                add({MenuItem::OwnFgBelow, MenuItem::OwnFgHeadroom});
        }
    } else if (page == MenuPage::Color) {  // the launcher's Colour card: the switch, its values while it is on
        add({MenuItem::HeadColor, MenuItem::ColorOn});
        if (v.color.on)
            add({MenuItem::ColorExposure, MenuItem::ColorBrightness, MenuItem::ColorContrast, MenuItem::ColorSaturation});
        if (menu.launch.carLighting) {  // Game Lighting Enhancement: the switch, its values while it is on
            add({MenuItem::HeadCarLight, MenuItem::CarLightOn});
            if (v.carLight.on && !menu.launch.carLightFlowOff)  // its values only while it can run
                add({MenuItem::CarLightQuality, MenuItem::CarLightFill, MenuItem::CarLightOcclusion,
                     MenuItem::CarLightHighlights,
                     MenuItem::CarLightGloss, MenuItem::CarLightSmooth, MenuItem::CarLightShadows,
                     MenuItem::CarLightDetail, MenuItem::CarLightReflections, MenuItem::CarLightHeadlights,
                     MenuItem::CarLightGround, MenuItem::CarLightNightVision});
        }
    } else if (page == MenuPage::View) {  // the launcher's View & helmet card
        items.push_back(MenuItem::HeadView);
        if (l.cropPage) {
            items.push_back(MenuItem::Crop);
            if (v.crop)
                add({MenuItem::CropTop, MenuItem::CropBottom, MenuItem::CropOuter, MenuItem::CropInner});
        }
        if (l.helmetPage) {
            items.push_back(MenuItem::Helmet);
            if (v.helmet.on && l.helmetPieces)
                add({MenuItem::Visor, MenuItem::HelmetSize, MenuItem::HelmetHeight, MenuItem::HelmetDepth,
                     MenuItem::HelmetDetail, MenuItem::HelmetLight, MenuItem::HelmetDebug});
            else if (v.helmet.on)
                add({MenuItem::HelmetRim, MenuItem::HelmetCorners, MenuItem::HelmetLight, MenuItem::HelmetDebug});
        }
    } else if (page == MenuPage::Foveation) {
        // The launcher's Foveation card in its order: mode, size, shape (its corner radius, or the point to adjust and
        // its place: three lines for any number of points), feather, the focus's place, the gaze dead-zone (eye
        // tracked), the outline.
        add({MenuItem::HeadFoveation});
        if (!l.adapterQvfr)  // RF2 has no eye tracking: its focus box keeps the one fixed place
            items.push_back(MenuItem::EyeTracking);
        add({MenuItem::Width, MenuItem::Height});
        if (l.shapePage)
            items.push_back(MenuItem::Shape);
        if (l.shapePage && v.shape.custom)
            add({MenuItem::ShapePoint, MenuItem::ShapePointY, MenuItem::ShapePointX});
        else
            items.push_back(MenuItem::Corners);
        items.push_back(MenuItem::Feather);
        if (!l.runtimeComposes)  // the runtime places the focus area in its own focus region: the offsets do nothing
            add({MenuItem::FocusOffset, MenuItem::FocusOffsetX});
        if (v.eyeTracking && !l.adapterQvfr)
            items.push_back(MenuItem::GazeDeadzone);
        if (l.focusQuads)  // focus_layer=2's test
            items.push_back(MenuItem::FocusQuadDistance);
        if (l.focusLayer)  // focus_layer: its edge mode
            items.push_back(MenuItem::FocusLayerEdge);
        if (l.focusCorridor && !v.eyeTracking) {  // road focus: fixed foveation only
            items.push_back(MenuItem::FocusCorridor);
            if (v.focusCorridor)
                add({MenuItem::FocusCorridorPreset, MenuItem::FocusCorridorWidth, MenuItem::FocusCorridorHeight,
                     MenuItem::FocusCorridorSpread, MenuItem::FocusCorridorBlend, MenuItem::FocusCorridorShow});
        }
        items.push_back(MenuItem::Outline);
    } else {  // Picture: the profile, the Resolution card, the game's upscaler cards, Vision
        if (!menu.profiles.empty())
            items.push_back(MenuItem::Profile);
        add({MenuItem::HeadResolution, MenuItem::Periphery, MenuItem::Density});
        if (l.objectDetail)  // only a game with it (X-Plane)
            items.push_back(MenuItem::ObjectDetail);
        if (l.sharpening)
            items.push_back(MenuItem::Sharpening);
        if (l.textureMatch)
            items.push_back(MenuItem::TextureMatch);
        if (l.textureDetail) {
            items.push_back(MenuItem::TextureDetailOn);
            if (v.textureDetailOn)
                items.push_back(MenuItem::TextureDetailMips);
        }
        if (l.optimize)
            items.push_back(MenuItem::Optimize);
        // ACC's DLSS (four views; its API route), ACE's (its Four views say what the mode does now): the focus views'
        // mode and the two presets, live
        if (l.apiDlss)
            add({MenuItem::HeadDlss, MenuItem::DlssFocusMode, MenuItem::DlssFocusPreset, MenuItem::DlssEyePreset});
        if (l.ownDlss) {
            add({MenuItem::HeadDlss, MenuItem::DlssOn});
            // AMD FSR has no NGX presets: their rows go while it runs the views. The Upscaler row: an RTX PC where the
            // game offers FSR beside DLSS (MenuLaunch::fsr; without an RTX card FSR is the only one).
            const bool fsr = fsr_runs(menu);
            if (v.dlss.on && l.fsr && !l.fsrPc)
                items.push_back(MenuItem::DlssUpscaler);
            if (v.dlss.on && fsr)  // FSR 4 or FSR 3.1, live
                items.push_back(MenuItem::DlssFsrVersion);
            if (v.dlss.on && l.dlssInGameChain && fsr)  // the SCS games: no texture sharpening or light glow
                items.push_back(MenuItem::DlssFocusMode);
            else if (v.dlss.on && l.dlssInGameChain)
                add({MenuItem::DlssFocusMode, MenuItem::DlssFocusPreset, MenuItem::DlssEyePreset});
            else if (v.dlss.on && fsr)
                add({MenuItem::DlssFocusMode, MenuItem::DlssSharpening, MenuItem::DlssLightGlow});
            else if (v.dlss.on)
                add({MenuItem::DlssFocusMode, MenuItem::DlssFocusPreset, MenuItem::DlssEyePreset, MenuItem::DlssSharpening,
                     MenuItem::DlssLightGlow});
        }
        if (l.serviceDlss)  // the upscaler service honours no light glow (one game's own tuning)
            items.erase(std::remove(items.begin(), items.end(), MenuItem::DlssLightGlow), items.end());
        if (l.noTextureSharpening)  // a mod that applies no mip bias (Assetto Corsa): the row would do nothing
            items.erase(std::remove(items.begin(), items.end(), MenuItem::DlssSharpening), items.end());
        if (l.eyeOff)  // a game with it (LMU): the Vision card
            add({MenuItem::HeadVision, MenuItem::EyeOff});
    }
    return items;
}

MenuItem menu_section(const SettingsMenu& menu) {
    const std::vector<MenuItem> items = menu_page_items(menu);
    const int at = std::clamp(menu.selected, 0, static_cast<int>(items.size()) - 1);
    for (int i = at; i >= 0; --i)
        if (menu_item_is_header(items[i]))
            return items[i];
    for (const MenuItem item : items)  // the page switch, the profile: the page's first section
        if (menu_item_is_header(item))
            return item;
    return MenuItem::HeadFoveation;
}

namespace {

std::wstring page_name(const SettingsMenu& menu, MenuPage page, const Words& w, int index) {
    if (page == MenuPage::Mod) {  // the mod's own name, as its mod.json gives it (not translated: the mod's words)
        const int mod = mod_of_page(menu, index);
        return mod >= 0 ? menu.mods[static_cast<size_t>(mod)].name : std::wstring(L"Mod");
    }
    switch (page) {
    case MenuPage::Foveation: return w.t(I18N(L"Foveation"));
    case MenuPage::Color: return w.t(I18N(L"Colour"));
    case MenuPage::View: return w.t(I18N(L"View"));
    case MenuPage::Headset: return w.t(I18N(L"Headset"));
    case MenuPage::Game: return w.t(I18N(L"Perf. Enhancers"));  // (Willie's name for it; the launcher's tab stays Game)
    case MenuPage::Nr: return L"DLSS-NR";  // (NVIDIA's name: not translated)
    default: return w.t(I18N(L"Picture"));
    }
}

}  // namespace

std::vector<std::wstring> menu_tabs(const SettingsMenu& menu) {
    std::vector<std::wstring> tabs;
    const std::vector<MenuPage> pages = menu_pages(menu);
    for (size_t i = 0; i < pages.size(); ++i)
        tabs.push_back(page_name(menu, pages[i], Words{}, static_cast<int>(i)));
    return tabs;
}

std::wstring menu_title(const SettingsMenu& menu) {
    // The launcher's name for the panel; the method where it isn't plain QVFR. The page: the tabs under it.
    return lang::tr(menu.launch.apiPath ? I18N(L"Headset menu \u00b7 QVFR (API path)") : I18N(L"Headset menu"));
}

std::wstring menu_page_name(const SettingsMenu& menu, bool shown) {
    const int pages = static_cast<int>(menu_pages(menu).size());
    return page_name(menu, menu_page(menu), Words{shown}, std::clamp(menu.page, 0, pages - 1));
}

std::wstring menu_subtitle(const SettingsMenu& menu) {
    if (!menu.notice.empty())
        return menu.notice;
    const MenuPage page = menu_page(menu);
    if (page == MenuPage::Mod) {  // the selected entry's help (its section's, for the page switch), as the mod words it
        const int mod = menu_page_mod(menu);
        if (mod < 0)
            return L"";
        const MenuMod& m = menu.mods[static_cast<size_t>(mod)];
        const std::vector<MenuItem> items = menu_page_items(menu);
        const int at = std::clamp(menu.selected, 0, static_cast<int>(items.size()) - 1);
        const int k = menu_mod_entry(items[at]);
        if (k >= 0 && k < static_cast<int>(m.settings.size())) {
            const mod_api::ModSetting& s = m.settings[static_cast<size_t>(k)];
            if (!s.help.empty())
                return s.help;
            if (s.section >= 0)
                return m.settings[static_cast<size_t>(s.section)].help;
        }
        return lang::trf(L"{mod}'s own settings: they change as the mod reads them", {{L"mod", m.name}});
    }
    const MenuItem section = menu_section(menu);
    // The optimizer's detail on the Resolution card (it sets the focus size too, but it is started there).
    if (section == MenuItem::HeadResolution && !menu.optimizeDetail.empty())
        return menu.optimizeDetail;
    // The runtime composing the views (Pimax, Varjo): the focus area shows inside the runtime's own focus region.
    if (page == MenuPage::Foveation && menu.launch.runtimeComposes)
        return lang::tr(L"The runtime composes the views: the focus area shows inside its own focus region");
    if (page == MenuPage::Foveation || section == MenuItem::HeadResolution)
        return L"";
    if (section == MenuItem::HeadDlss && menu.launch.ownDlss && fsr_runs(menu))
        return lang::tr(L"AMD FSR, run by Sim-QVFR (experimental): changes apply at once");
    if (section == MenuItem::HeadDlss && menu.launch.ownDlss)
        return lang::tr(L"NVIDIA DLSS, run by Sim-QVFR through NVIDIA's NGX: changes apply at once");
    if (section == MenuItem::HeadNr)
        return lang::tr(L"NVIDIA DLSS neural rendering, your own nvngx_dlssnr.dll (experimental)");
    return L"";
}

bool menu_key(SettingsMenu& menu, MenuKey key) {
    const int pages = static_cast<int>(menu_pages(menu).size());
    menu.page = std::clamp(menu.page, 0, pages - 1);
    const std::vector<MenuItem> items = menu_page_items(menu);
    const int n = static_cast<int>(items.size());
    menu.selected = std::clamp(menu.selected, 0, n - 1);
    if (key == MenuKey::Up || key == MenuKey::Down) {  // the next line that isn't a section's heading (wrapping)
        for (int tries = 0; tries < n; ++tries) {
            menu.selected = (menu.selected + (key == MenuKey::Down ? 1 : n - 1)) % n;
            if (!menu_item_is_header(items[menu.selected]))
                break;
        }
        return false;
    }
    const MenuItem item = items[menu.selected];
    if (item == MenuItem::Optimize) {  // the layer runs it; no value of the menu's changes
        menu.optimizeRequest = key == MenuKey::Right ? 1 : -1;
        return false;
    }
    if (item == MenuItem::Profile) {  // the next or previous profile; the layer uses it (its values follow from the ini)
        const int count = static_cast<int>(menu.profiles.size());
        menu.profile = menu.profile < 0 ? (key == MenuKey::Right ? 0 : count - 1)
                                        : (menu.profile + (key == MenuKey::Right ? 1 : count - 1)) % count;
        menu.profileChanged = false;
        menu.profileRequest = menu.profile;
        return false;
    }
    if (item == MenuItem::Page) {  // the next or previous page, with the switch still selected
        menu.page = (menu.page + (key == MenuKey::Right ? 1 : pages - 1)) % pages;
        menu.selected = 0;
        menu.scroll = 0;
        return false;
    }
    if (menu_item_is_header(item))  // never selected by the keys; a stale index lands here at most
        return false;
    if (const int k = menu_mod_entry(item); k >= 0) {  // a mod's own setting: its values, written by the layer
        const int mod = menu_page_mod(menu);
        if (mod < 0 || k >= static_cast<int>(menu.mods[static_cast<size_t>(mod)].settings.size()))
            return false;
        if (!mod_key(menu.mods[static_cast<size_t>(mod)], static_cast<size_t>(k), key == MenuKey::Right ? 1 : -1))
            return false;
        menu.modChanged = mod;
        return true;
    }
    const int step = key == MenuKey::Right ? 1 : -1;
    DlssSettings& dl = menu.values.dlss;
    if (bool* flag = nr_flag(menu.values.nr, item)) {
        *flag = !*flag;
        return true;
    }
    if (int* number = nr_number(menu.values.nr, item)) {  // the ends hold
        const Spec& range = spec(item);
        const int before = *number;
        *number = std::clamp(*number + step * range.step, range.min, range.max);
        return *number != before;
    }
    switch (item) {
    case MenuItem::ShapePoint: {  // Whole shape, then each point (wrapping): nothing changes but what the lines move
        const int count = std::clamp(menu.values.shape.count, 1, kFocusPointsMax);
        const int at = std::clamp(menu.shapePoint, kFocusWholeShape, count - 1) + 1;  // 0: the whole shape
        menu.shapePoint = ((at + step) % (count + 1) + count + 1) % (count + 1) - 1;
        return false;
    }
    case MenuItem::ShapePointY:
    case MenuItem::ShapePointX: {  // one percent of the box a step (the box's edges hold)
        FocusShape& sh = menu.values.shape;
        menu.shapePoint = std::clamp(menu.shapePoint, kFocusWholeShape, std::clamp(sh.count, 1, kFocusPointsMax) - 1);
        if (menu.shapePoint == kFocusWholeShape)  // every point together, the shape kept
            return item == MenuItem::ShapePointY ? focus_shape_move(sh, 0, step) : focus_shape_move(sh, step, 0);
        int& at = item == MenuItem::ShapePointY ? sh.points[menu.shapePoint].y : sh.points[menu.shapePoint].x;
        const int before = at;
        at = std::clamp(at + step, -kFocusPointReach, kFocusPointReach);
        return at != before;
    }
    case MenuItem::DlssOn: dl.on = !dl.on; return true;
    case MenuItem::DlssUpscaler: dl.upscaler = dl.upscaler == 1 ? 0 : 1; return true;
    case MenuItem::DlssFsrVersion: dl.fsrVersion = dl.fsrVersion == 3 ? 0 : 3; return true;
    case MenuItem::DlssFocusMode: {  // DLAA, then each smaller render (no wrap)
        if (focus_game_msaa(menu)) return false;  // (the game's MSAA: the row shows it, fixed)
        const int before = dl.focusScale;
        dl.focusScale = dlss_choice_step(kDlssFocusModes, dl.focusScale, step);
        return dl.focusScale != before;
    }
    case MenuItem::DlssFocusPreset: {
        const int before = dl.focusPreset;
        dl.focusPreset = dlss_choice_step(kDlssFocusPresets, dl.focusPreset, step);
        return dl.focusPreset != before;
    }
    case MenuItem::DlssEyePreset: {
        const int before = dl.eyePreset;
        dl.eyePreset = dlss_choice_step(kDlssEyePresets, dl.eyePreset, step);
        return dl.eyePreset != before;
    }
    case MenuItem::DlssSharpening: {  // off, the focus views, the eyes too (no wrap)
        const int before = dl.textureSharpening;
        dl.textureSharpening = dlss_choice_step(kDlssTextureSharpening, dl.textureSharpening, step);
        return dl.textureSharpening != before;
    }
    case MenuItem::DlssLightGlow: {  // off, low, high, bright lights (no wrap); under AMD FSR off and bright lights
        const int before = dl.lightGlow;
        dl.lightGlow = fsr_runs(menu) ? dlss_choice_step(kFsrLightGlow, dl.lightGlow, step)
                                      : dlss_choice_step(kDlssLightGlow, dl.lightGlow, step);
        return dl.lightGlow != before;
    }
    case MenuItem::HelmetDepth: {  // far (0), then 3 cm on: 1 cm a step up close, 5 cm from 20 cm
        int& d = menu.values.helmet.depth;
        const int before = d;
        if (step > 0)
            d = d == 0 ? kHelmetDepthMin : std::min(kHelmetDepthMax, d + (d >= 20 ? 5 : 1));
        else
            d = d <= kHelmetDepthMin ? 0 : d - (d > 20 ? 5 : 1);
        return d != before;
    }
    case MenuItem::CarLightQuality: {  // Low .. High (no wrap): sets the switches; from Custom, the nearest first
        const int before = car_lighting_preset_of(menu.values.carLight);
        const int next = car_lighting_preset_step(menu.values.carLight, step);
        if (next == before)
            return false;
        car_lighting_preset(menu.values.carLight, next);
        return true;
    }
    case MenuItem::Visor: {  // closed, half, open (no wrap)
        const int before = static_cast<int>(menu.values.helmet.visor);
        menu.values.helmet.visor = static_cast<VisorPosition>(std::clamp(before + step, 0, 2));
        return static_cast<int>(menu.values.helmet.visor) != before;
    }
    default: break;
    }
    if (item == MenuItem::FocusCorridor) {  // on: the preset's shape, size and place (the player's kept); off: theirs back
        MenuValues& v = menu.values;
        road_focus_switched(!v.focusCorridor, v.focusCorridorPreset, v.shape, v.width, v.height, v.offset, v.roadSaved,
                            menu.launch.runtimeFocusWidth, menu.launch.runtimeFocusHeight);
        v.focusCorridor = !v.focusCorridor;
        return true;
    }
    if (item == MenuItem::FocusCorridorPreset) {  // the other preset, set at once while Road focus is on
        MenuValues& v = menu.values;
        const int before = v.focusCorridorPreset;
        v.focusCorridorPreset = kFocusCorridorPreset.clamp(before + (key == MenuKey::Right ? 1 : -1));
        if (v.focusCorridorPreset == before)
            return false;
        if (v.focusCorridor)
            road_focus_apply(v.focusCorridorPreset, v.shape, v.width, v.height, v.offset, menu.launch.runtimeFocusWidth,
                             menu.launch.runtimeFocusHeight);
        return true;
    }
    if (item == MenuItem::OwnFgAutomatic) {  // frame generation's mode: Off, Fixed 2x, Automatic (the ends hold)
        MenuValues& mv = menu.values;
        const int was = !mv.fgOn ? 0 : mv.fgAutomatic ? 2 : 1;
        const int now = std::clamp(was + (key == MenuKey::Right ? 1 : -1), 0, 2);
        if (now == was)
            return false;
        mv.fgOn = now > 0;
        if (now > 0)
            mv.fgAutomatic = now == 2;
        return true;
    }
    if (item == MenuItem::OwnFgPacing) {  // Lowest Latency (extrapolate) <-> Picture Perfect (interpolate)
        menu.values.fgInterpolate = !menu.values.fgInterpolate;
        menu.values.fgCopy = false;
        return true;
    }
    if (item == MenuItem::CarLightOn && menu.launch.carLightFlowOff)  // greyed: off while the optical flow runs
        return false;
    if (item == MenuItem::Outline || item == MenuItem::EyeTracking || item == MenuItem::Overlay || item == MenuItem::Clock ||
        item == MenuItem::Clock24 || item == MenuItem::Crop ||
        item == MenuItem::Helmet || item == MenuItem::HelmetDebug || item == MenuItem::HelmetDetail ||
        item == MenuItem::Shape || item == MenuItem::HotkeyFooter || item == MenuItem::CpuIsolateMain ||
        item == MenuItem::Turbo ||
        item == MenuItem::ColorOn || item == MenuItem::CarLightOn || item == MenuItem::CarLightShadows ||
        item == MenuItem::CarLightDetail || item == MenuItem::CarLightReflections ||
        item == MenuItem::CarLightHeadlights || item == MenuItem::CarLightGround || item == MenuItem::CarLightNightVision ||
        item == MenuItem::FocusCorridorShow || item == MenuItem::ShowcaseStock || item == MenuItem::AbTable ||
        item == MenuItem::TextureDetailOn ||
        item == MenuItem::OverlayStyle || item == MenuItem::LookToShow || item == MenuItem::ClockLookToShow ||
        item == MenuItem::RegulatorGauges) {
        bool& flag = item == MenuItem::Outline       ? menu.values.outline
                     : item == MenuItem::OverlayStyle ? menu.values.overlay.compact
                     : item == MenuItem::LookToShow  ? menu.values.overlay.lookToShow
                     : item == MenuItem::RegulatorGauges ? menu.values.overlay.regulatorGauges
                     : item == MenuItem::ClockLookToShow ? menu.values.clock.lookToShow
                     : item == MenuItem::FocusCorridorShow ? menu.values.focusCorridorShow
                     : item == MenuItem::TextureDetailOn ? menu.values.textureDetailOn
                     : item == MenuItem::ShowcaseStock ? menu.values.stock
                     : item == MenuItem::AbTable     ? menu.values.overlay.abTable
                     : item == MenuItem::ColorOn     ? menu.values.color.on
                     : item == MenuItem::CarLightOn  ? menu.values.carLight.on
                     : item == MenuItem::CarLightShadows ? menu.values.carLight.shadows
                     : item == MenuItem::CarLightDetail ? menu.values.carLight.detail
                     : item == MenuItem::CarLightReflections ? menu.values.carLight.reflections
                     : item == MenuItem::CarLightHeadlights ? menu.values.carLight.headlights
                     : item == MenuItem::CarLightGround ? menu.values.carLight.ground
                     : item == MenuItem::CarLightNightVision ? menu.values.carLight.nightVision
                     : item == MenuItem::HotkeyFooter ? menu.values.hotkeyFooter
                     : item == MenuItem::CpuIsolateMain ? menu.values.cpuIsolateMain
                     : item == MenuItem::Turbo       ? menu.values.turbo
                     : item == MenuItem::Shape       ? menu.values.shape.custom
                     : item == MenuItem::EyeTracking ? menu.values.eyeTracking
                     : item == MenuItem::Crop        ? menu.values.crop
                     : item == MenuItem::Helmet      ? menu.values.helmet.on
                     : item == MenuItem::HelmetDebug ? menu.values.helmet.debugLight
                     : item == MenuItem::HelmetDetail ? menu.values.helmet.detail
                     : item == MenuItem::Clock       ? menu.values.clock.enabled
                     : item == MenuItem::Clock24     ? menu.values.clock.hour24
                                                     : menu.values.overlay.enabled;
        flag = !flag;
        if (item == MenuItem::AbTable && flag)  // the table is the overlay's card: on with it
            menu.values.overlay.enabled = true;
        return true;
    }
    const Spec& s = spec(item);
    int* v = value_of(menu.values, item);
    const int before = *v;
    *v = std::clamp(*v + (key == MenuKey::Right ? s.step : -s.step), s.min, s.max);
    return *v != before;
}

MenuValues read_menu_values(const wchar_t* ini) {
    MenuValues v;
    v.width = ini_int(ini, kFocusPercent);
    v.height = ini_int(ini, kFocusHeightPercent, v.width);
    const int eyeScale = ini_raw(ini, kEyeScale, kEyeScale.def);
    const int periphery = ini_raw(ini, kPeripheryScale, 0);
    v.periphery = kPeripheryScale.clamp(periphery ? periphery : eyeScale);
    const int density = ini_raw(ini, kFocusDensity, 0);
    v.density = kFocusDensity.clamp(density ? density : static_cast<int>(std::lround(100.0 * kEyeScale.clamp(eyeScale) / v.width)));
    v.feather = ini_int(ini, kFeatherPercent);
    v.corners = ini_int(ini, kCornerRadiusPercent);
    v.outline = ini_flag(ini, kDebugBorder);
    v.eyeTracking = ini_flag(ini, kGaze);
    v.offset = read_focus_offset(ini);
    v.gazeDeadzone = read_gaze_deadzone(ini);
    v.shape = read_focus_shape(ini);
    v.focusMask = ini_flag(ini, kFocusMask);
    v.focusMaskMargin = ini_int(ini, kFocusMaskMargin);
    v.focusCorridor = ini_flag(ini, kFocusCorridor);
    v.focusCorridorWidth = ini_int(ini, kFocusCorridorWidth);
    v.focusCorridorHeight = ini_int(ini, kFocusCorridorHeight);
    v.focusCorridorPreset = ini_int(ini, kFocusCorridorPreset);
    v.focusCorridorSpread = ini_int(ini, kFocusCorridorSpread);
    v.focusCorridorBlend = ini_int(ini, kFocusCorridorBlend);
    v.focusCorridorShow = ini_flag(ini, kFocusCorridorShow);
    v.roadSaved = read_road_focus_saved(ini);
    v.overlay = read_osd_placement(ini);
    v.clock = read_clock_placement(ini);
    v.placement = read_menu_placement(ini);
    v.hotkeyFooter = ini_flag(ini, kHotkeyFooter);
    v.cpuIsolateMain = ini_flag(ini, kCpuIsolateMain);
    v.turbo = ini_flag(ini, kTurbo);
    v.fgOn = ini_flag(ini, kFramegenOn);
    v.fgAutomatic = ini_flag(ini, kFramegenAutomatic);
    {
        wchar_t modeText[32] = {};
        GetPrivateProfileStringW(kFramegenModeSection, kFramegenModeKey, L"extrapolate", modeText, 32, ini);
        v.fgInterpolate = _wcsicmp(modeText, L"interpolate") == 0;
        v.fgCopy = _wcsicmp(modeText, L"copy") == 0;
    }
    v.fgAutoBelow = ini_int(ini, kFramegenAutoBelow);
    v.fgAutoHeadroom = ini_int(ini, kFramegenAutoHeadroom);
    v.crop = ini_flag(ini, kCropEnabled);
    v.cropTop = ini_int(ini, kCropTop);
    v.cropBottom = ini_int(ini, kCropBottom);
    v.cropOuter = ini_int(ini, kCropOuter);
    v.cropInner = ini_int(ini, kCropInner);
    v.helmet = read_helmet_settings(ini);
    v.objectDetail = ini_int(ini, kObjectDetail);
    v.sharpen = ini_int(ini, kSharpenPercent);
    v.textureMatch = ini_int(ini, kPeripheryTextureMatch);
    v.textureDetailOn = ini_flag(ini, kPeripheryDetailLower);
    v.textureDetailMips = ini_int(ini, kPeripheryDetailMips);
    v.color = read_color_grade(ini);
    v.carLight = read_car_lighting(ini);
    v.eyeOff = ini_int(ini, kEyeOff);
    v.stock = ini_flag(ini, kStock);
    v.focusQuadStep = focus_quad_step(read_focus_quad_distance(ini));
    v.focusLayerAlpha =  // (unset: the runtime picks it at the session's start; shown as 7, Pimax's)
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"focus_layer_alpha", 7, ini)), 0, 8);
    v.dlss = read_dlss_settings(ini);
    v.nr = read_nr_settings(ini);
    return v;
}

bool write_texture_detail(const wchar_t* ini, const MenuValues& v) {
    return write(ini, kPeripheryDetailLower, v.textureDetailOn ? 1 : 0) &&
           write(ini, kPeripheryDetailMips, kPeripheryDetailMips.clamp(v.textureDetailMips));
}

bool write_menu_values(const wchar_t* ini, const MenuValues& v, bool objectDetail, bool focusQuads,
                       bool sharpening, bool eyeOff, bool carLighting, bool focusCorridor, bool textureMatch, bool showcase,
                       bool focusLayer) {
    bool ok = true;
    if (focusLayer)
        ok &= write(ini, L"experiment", L"focus_layer_alpha", std::clamp(v.focusLayerAlpha, 0, 8));
    if (showcase)
        ok &= write(ini, kStock, v.stock ? 1 : 0);
    if (textureMatch)
        ok &= write(ini, kPeripheryTextureMatch, kPeripheryTextureMatch.clamp(v.textureMatch));
    if (focusCorridor) {
        ok &= write(ini, kFocusCorridor, v.focusCorridor ? 1 : 0);
        ok &= write(ini, kFocusCorridorWidth, kFocusCorridorWidth.clamp(v.focusCorridorWidth));
        ok &= write(ini, kFocusCorridorHeight, kFocusCorridorHeight.clamp(v.focusCorridorHeight));
        ok &= write(ini, kFocusCorridorPreset, kFocusCorridorPreset.clamp(v.focusCorridorPreset));
        ok &= write(ini, kFocusCorridorSpread, kFocusCorridorSpread.clamp(v.focusCorridorSpread));
        ok &= write(ini, kFocusCorridorBlend, kFocusCorridorBlend.clamp(v.focusCorridorBlend));
        ok &= write(ini, kFocusCorridorShow, v.focusCorridorShow ? 1 : 0);
        ok &= write_road_focus_saved(ini, v.roadSaved);
    }
    if (carLighting)
        ok &= write_car_lighting(ini, v.carLight);
    if (eyeOff)
        ok &= write(ini, kEyeOff, kEyeOff.clamp(v.eyeOff));
    if (sharpening) {
        ok &= write(ini, kSharpenPercent, kSharpenPercent.clamp(v.sharpen));
        ok &= write_color_grade(ini, v.color);
    }
    if (focusQuads)
        ok &= write(ini, L"experiment", L"focus_quad_distance", focus_quad_metres(v.focusQuadStep));
    if (objectDetail)
        ok &= write(ini, kObjectDetail, kObjectDetail.clamp(v.objectDetail));
    ok &= write(ini, kPeripheryScale, v.periphery);
    ok &= write(ini, kFocusDensity, v.density);
    ok &= write(ini, kCropEnabled, v.crop ? 1 : 0);
    ok &= write(ini, kCropTop, v.cropTop);
    ok &= write(ini, kCropBottom, v.cropBottom);
    ok &= write(ini, kCropOuter, v.cropOuter);
    ok &= write(ini, kCropInner, v.cropInner);
    ok &= write_helmet_settings(ini, v.helmet);
    ok &= write(ini, kFocusPercent, v.width);
    ok &= write(ini, kFocusHeightPercent, v.height);
    ok &= write(ini, kFeatherPercent, v.feather);
    ok &= write(ini, kCornerRadiusPercent, v.corners);
    ok &= write(ini, kDebugBorder, v.outline ? 1 : 0);
    ok &= write(ini, kGaze, v.eyeTracking ? 1 : 0);
    ok &= write_focus_offset(ini, v.offset);
    ok &= write_gaze_deadzone(ini, v.gazeDeadzone);
    ok &= write_focus_shape(ini, v.shape);
    ok &= write_osd_placement(ini, v.overlay);
    ok &= write_clock_placement(ini, v.clock);
    ok &= write(ini, L"menu", L"yaw", v.placement.yaw);
    ok &= write(ini, L"menu", L"pitch", v.placement.pitch);
    ok &= write(ini, L"menu", L"width", v.placement.width);
    ok &= write(ini, kHotkeyFooter, v.hotkeyFooter ? 1 : 0);
    ok &= write(ini, kCpuIsolateMain, v.cpuIsolateMain ? 1 : 0);
    ok &= write(ini, kTurbo, v.turbo ? 1 : 0);
    ok &= write(ini, kFramegenOn, v.fgOn ? 1 : 0);  // (live: framegen_live_on; a launch with it off has no section)
    ok &= write(ini, kFramegenAutomatic, v.fgAutomatic ? 1 : 0);
    if (v.fgInterpolate || v.fgCopy || ini_has(ini, kFramegenModeSection, kFramegenModeKey))
        ok &= ini_put(ini, kFramegenModeSection, kFramegenModeKey,
                      v.fgCopy ? L"copy" : (v.fgInterpolate ? L"interpolate" : L"extrapolate"));
    ok &= write(ini, kFramegenAutoBelow, v.fgAutoBelow);
    ok &= write(ini, kFramegenAutoHeadroom, v.fgAutoHeadroom);
    return ok;
}

// The launch layout from the launch sizes (percent of the native eye), as the layer has it.
Views4Layout launch_layout(const MenuLaunch& l) {
    return views4_layout(l.outer / 100, l.focusWidth / 100, l.focusHeight / 100, l.cropWidth / 100, l.cropHeight / 100);
}

MenuFit menu_fit(const SettingsMenu& menu) {
    const MenuValues& v = menu.values;
    MenuFit f;
    // The focus views' size against the native eye: density times the box (the layer's views4_sizes).
    f.wantFocusWidth = v.density * v.width / 100.0;
    f.wantFocusHeight = v.density * v.height / 100.0;
    f.periphery = v.periphery;
    f.focusWidth = f.wantFocusWidth;
    f.focusHeight = f.wantFocusHeight;
    f.densityX = f.densityY = v.density;
    if (menu.launch.adapterQvfr) {
        // RF2's adapter composes the views: the two-view atlas rule (two_view_atlas.h), in percent of the native eye. The focus
        // view takes its width first; the periphery gets what is left, so a high density shrinks it.
        // The native eye is the target (its size once known; the rule's fixed pixels against a typical eye before).
        const unsigned w = menu.launch.nativeWidth > 0 ? static_cast<unsigned>(menu.launch.nativeWidth) : 2000u;
        const unsigned h = menu.launch.nativeHeight > 0 ? static_cast<unsigned>(menu.launch.nativeHeight) : 2000u;
        const TwoViewAtlas a = fit_two_view_atlas(w, h, v.periphery / 100.0, f.wantFocusWidth / 100, f.wantFocusHeight / 100);
        f.periphery = a.outer * 100;
        f.focusWidth = a.focusW * 100.0 / w;
        f.focusHeight = a.focusH * 100.0 / h;
        f.peripheryCapped = a.outerCapped;
        f.peripheryByRoom = a.outerCapped;  // the focus view's width is the only limit there
        f.focusCapped = a.focusCapped;
        f.densityX = f.focusWidth * 100 / v.width;
        f.densityY = f.focusHeight * 100 / v.height;
        return f;
    }
    if (menu.launch.cornerFit) {  // the corner path's own rule, the one it draws by
        const CornerFit c = corner_fit(v.periphery, v.width, v.height, v.density);
        f.periphery = c.periphery;
        f.peripheryCapped = c.periphery != v.periphery;
        f.peripheryByRoom = c.peripheryByRoom;
        f.peripheryRaised = c.peripheryRaised;
        f.focusCapped = c.densityCapped;
        f.densityX = f.densityY = c.density * 100;
        f.focusWidth = c.density * c.focusX;
        f.focusHeight = c.density * c.focusY;
        return f;
    }
    // The layer's own rule (views4_fit), in percent.
    const Views4Fit fit = views4_fit(launch_layout(menu.launch), v.periphery / 100.0, f.wantFocusWidth / 100,
                                     f.wantFocusHeight / 100, v.crop_width() / 100, v.crop_height() / 100);
    f.periphery = fit.outer * 100;
    f.focusWidth = fit.focus * 100;
    f.focusHeight = fit.focusHeight * 100;
    f.peripheryCapped = fit.outerCapped;
    f.peripheryByRoom = fit.outerByRoom;
    f.focusCapped = fit.focusCapped;
    f.densityX = f.focusWidth * 100 / v.width;
    f.densityY = f.focusHeight * 100 / v.height;
    // ACE's Four views: the focus views aren't in the launch's atlas row (slice 1 or textures of their own, any size the
    // core can make), so they take no room from the periphery, which the launch's rooms bound (live eyes: from the
    // launch size down). What the focus draws is the core's to say (focus_core_capped, for the value it was given).
    if (menu.launch.apiMultiView) {
        constexpr double kSlack = 1e-2;
        const Views4Fit alone = views4_fit(launch_layout(menu.launch), v.periphery / 100.0, 0, 0, v.crop_width() / 100,
                                           v.crop_height() / 100);
        f.periphery = std::min(alone.outer * 100, static_cast<double>(menu.launch.outer));
        f.peripheryCapped = f.periphery < v.periphery - kSlack;
        f.peripheryByRoom = false;
        f.focusCapped = false;
        f.focusWidth = f.wantFocusWidth, f.focusHeight = f.wantFocusHeight;
        f.densityX = f.densityY = v.density;
        const MenuFocusMode& fm = menu.focusMode;
        if (focus_core_capped(menu) && fm.densitySent == v.density) {
            f.focusCoreCapped = true;
            f.focusWidth *= static_cast<double>(fm.drawnW) / fm.askedW;
            f.focusHeight *= static_cast<double>(fm.drawnH) / fm.askedH;
            f.densityX = v.density * static_cast<double>(fm.drawnW) / fm.askedW;
            f.densityY = v.density * static_cast<double>(fm.drawnH) / fm.askedH;
        }
    }
    // The game draws the launch's periphery until its next start, whatever is asked (display only: what is saved and
    // handed stays the asked value).
    if (menu.launch.peripheryNextStart && !f.peripheryCapped &&
        std::lround(v.periphery) != std::lround(menu.launch.outer)) {
        f.periphery = menu.launch.outer;
        f.peripheryCapped = f.peripheryHeld = true;
    }
    // Four views with live eyes: below the launch size live, unless the core holds the launch size now (display only,
    // as above: the asked value is still saved and handed).
    if (menu.launch.peripheryDown && !f.peripheryCapped && menu.peripheryHold != PeripheryHold::None &&
        std::lround(v.periphery) < std::lround(menu.launch.outer)) {
        f.periphery = menu.launch.outer;
        f.peripheryCapped = f.peripheryHeld = true;
    }
    return f;
}

bool menu_over_launch(const SettingsMenu& menu) {
    const MenuFit f = menu_fit(menu);
    return f.peripheryCapped || f.focusCapped;
}

namespace {

// "12° right", "4° down", "0°".
// `plus` and `minus` are whole texts with {degrees} ("{degrees} right"), marked with I18N where they are passed (as
// the launcher's Headset menu pane).
std::wstring degrees(const Words& w, int v, const wchar_t* plus, const wchar_t* minus) {
    return v == 0 ? L"0\u00b0" : w.f(v > 0 ? plus : minus, {{L"degrees", std::to_wstring(v < 0 ? -v : v) + L"\u00b0"}});
}

std::wstring percent(double v) { return std::to_wstring(static_cast<int>(std::lround(v))) + L"%"; }

int px(int native, double percentOfNative) { return static_cast<int>(std::lround(native * percentOfNative / 100)); }

// A size in percent of the native eye, in pixels ("2232x1751"), or empty when the native size is unknown.
std::wstring pixels(const MenuLaunch& l, double width, double height) {
    if (l.nativeWidth <= 0 || l.nativeHeight <= 0)
        return L"";
    return std::to_wstring(px(l.nativeWidth, width)) + L"x" + std::to_wstring(px(l.nativeHeight, height));
}

// ACE's double-wide target for views of these sizes (percent of the native eye; `outer` the
// periphery's density, over `cropWidth` x `cropHeight` percent of the eye): the row of four views, as
// tall as the taller pair.
std::wstring target(const MenuLaunch& l, double outer, double focusWidth, double focusHeight, double cropWidth,
                    double cropHeight) {
    if (l.nativeWidth <= 0 || l.nativeHeight <= 0)
        return L"?";
    const int w = 2 * (px(l.nativeWidth, outer * cropWidth / 100) + px(l.nativeWidth, focusWidth));
    const int h = std::max(px(l.nativeHeight, outer * cropHeight / 100), px(l.nativeHeight, focusHeight));
    wchar_t mpx[16];
    swprintf_s(mpx, L"%.1f", static_cast<double>(w) * h / 1e6);
    return std::to_wstring(w) + L"x" + std::to_wstring(h) + L" (" + mpx + L" MP)";
}

// Four views with live eyes: why the periphery keeps its launch size now, in plain words (null: it doesn't).
const wchar_t* periphery_hold_reason(PeripheryHold h) {
    switch (h) {
        case PeripheryHold::None:
            return nullptr;
        case PeripheryHold::Starting:
            return I18N(L"starting, its focus textures are being made");
        case PeripheryHold::ModPasses:
            return I18N(L"the game's own passes don't draw smaller yet");
        case PeripheryHold::ModMsaa:
            return I18N(L"the game's MSAA works at the launch size");
        case PeripheryHold::ModFsr:
            return I18N(L"the game's FSR works at the launch size");
        case PeripheryHold::Framegen:
            return I18N(L"frame generation works at the launch size");
        case PeripheryHold::Mod:
            return I18N(L"the game's mod keeps it there for now");
        case PeripheryHold::FocusTexturesOff:
            return I18N(L"focus textures are off");
        case PeripheryHold::Pass:
            return I18N(L"a pass of the game can't draw smaller (the log names it); change it again to retry");
        case PeripheryHold::PassStill:
            return I18N(
                L"a pass of the game can't draw smaller (the log names it): held until the game's graphics settings "
                L"change");
        case PeripheryHold::ConstRoom:
            return I18N(L"the game's constants ran out of room (the log says when); change it again to retry");
        case PeripheryHold::NoSet:
            return I18N(L"the focus textures it needs couldn't be made");
        case PeripheryHold::ModDlssMode:
            return I18N(L"the game's DLSS isn't at DLAA (set DLAA in the game)");
        case PeripheryHold::ModNoDlss:
            return I18N(L"the game's DLSS hasn't run yet");
    }
    return nullptr;
}

// ACE's Four views: a Focus views mode below DLAA asked that can't run now (MenuFocusMode says why).
bool focus_mode_held(const SettingsMenu& menu) {
    const FocusModeOff off = menu.focusMode.off;
    return menu.launch.apiMultiView && menu.launch.apiDlss && menu.values.dlss.focusScale < 100 &&
           off != FocusModeOff::None && off != FocusModeOff::Unknown && off != FocusModeOff::Waiting;
}
// ACE's Four views: the mode asked (any, DLAA too) waits for the mod's budget on its DLSS creations.
bool focus_mode_waits(const SettingsMenu& menu) {
    return menu.launch.apiMultiView && menu.launch.apiDlss && menu.focusMode.off == FocusModeOff::Waiting;
}

// ACE's Four views: the focus size asked waits for the mod's budget on its DLSS creations (the size before drawn).
bool focus_size_waits(const SettingsMenu& menu) {
    return focus_mode_waits(menu) && (menu.focusMode.waitWhy & 4) != 0;
}
// ... why, in the words of the page the size is set on: the size alone, or the size and the mode together (+8).
const wchar_t* focus_size_wait_text(const SettingsMenu& menu) {
    const int why = menu.focusMode.waitWhy;
    const bool session = (why & 3) == 2, both = (why & 8) != 0;
    if (both)
        return session ? I18N(
                             L"Waiting: DLSS for the focus views was made many times this session (to spare NVIDIA's "
                             L"driver); your focus size and Focus views mode follow together at the next launch")
                       : I18N(
                             L"Waiting: DLSS for the focus views was made often this minute (to spare NVIDIA's "
                             L"driver); your focus size and Focus views mode follow together within a minute");
    return session ? I18N(
                         L"Waiting: DLSS for the focus views was made many times this session (to spare "
                         L"NVIDIA's driver); your focus size follows at the next launch, or at DLAA")
                   : I18N(
                         L"Waiting: DLSS for the focus views was made often this minute (to spare NVIDIA's "
                         L"driver); your focus size follows within a minute");
}
// ACE's Four views: what the Focus views mode does now; below DLAA when it can't run, why in plain words and what the
// focus views are drawn at instead. The size asked is the output; the drawn size said where it differs.
void focus_mode_notes(const SettingsMenu& menu, std::vector<std::wstring>& notes) {
    const MenuFocusMode& f = menu.focusMode;
    const auto size = [](int w, int h) { return std::to_wstring(w) + L"x" + std::to_wstring(h); };
    const bool sized = f.outW > 0 && f.outH > 0;
    const bool capped = focus_core_capped(menu);
    if (focus_game_msaa(menu)) {  // (no DLSS modes: the game's MSAA on the focus views too)
        notes.push_back(
            lang::tr(L"The game's anti-aliasing is MSAA: the focus views use it too, and DLSS modes don't "
                     L"apply. Lower Focus density to draw fewer pixels."));
        // (multisampled focus textures lift the MSAA cap: a cap that stands is MSAA's only with their off switch,
        // else memory or another reason, said as such; recon: ace/multiview-msaa)
        if (capped && f.capMsaa)
            notes.push_back(
                lang::trf(L"MSAA: the focus views can't be larger than the eye's own size yet. Drawn at {size}.",
                          {{L"size", size(f.drawnW, f.drawnH)}}));  // (as the cap's notice, focus_cap.h)
        else if (capped)
            notes.push_back(
                lang::trf(L"The focus views can't be larger than the eye's own size now (the log says "
                          L"why). Drawn at {size}.",
                          {{L"size", size(f.drawnW, f.drawnH)}}));
        return;
    }
    if (focus_fsr_below(menu)) {  // (the focus views stop: what to set in the game)
        notes.push_back(lang::tr(
            L"Focus views off: the game's FSR isn't at Native AA. Set it to Native AA: the Focus views setting then "
            L"sets the focus views' own performance."));
        return;
    }
    const bool fsr = focus_fsr_native(menu);  // (FSR upscales the focus views: its words, never DLAA)
    if (f.off == FocusModeOff::Waiting) {  // (any mode asked, DLAA too: the one before still runs)
        const bool session = (f.waitWhy & 3) == 2, focusSize = (f.waitWhy & 4) != 0;
        const wchar_t* why =
            focusSize ? focus_size_wait_text(menu)
            : session ? I18N(
                            L"Waiting: DLSS for the focus views was made many times this session (to spare "
                            L"NVIDIA's driver); your mode follows at the next launch")
                      : I18N(
                            L"Waiting: DLSS for the focus views was made often this minute (to spare NVIDIA's "
                            L"driver); your mode follows within a minute");
        notes.push_back(lang::tr(why));
        if (sized && f.drawnW > 0 && f.drawnH > 0)
            notes.push_back(lang::trf(focusSize ? I18N(L"The focus size before still runs: each focus view drawn at "
                                                       L"{drawn}, output {size}")
                                                : I18N(L"The mode before still runs: each focus view drawn at {drawn}, "
                                                       L"output {size}"),
                                      {{L"drawn", size(f.drawnW, f.drawnH)}, {L"size", size(f.outW, f.outH)}}));
        return;
    }
    if (menu.values.dlss.focusScale >= 100) {
        if (capped)  // (never "the size asked" while the core draws them smaller)
            notes.push_back(
                lang::trf(L"The focus views can't be larger than the eye's own size now (the log says "
                          L"why). Drawn at {size}.",
                          {{L"size", size(f.drawnW, f.drawnH)}}));
        else if (sized)
            notes.push_back(fsr ? lang::trf(L"Native AA by FSR: each focus view drawn at the size asked, {size}",
                                            {{L"size", size(f.outW, f.outH)}})
                                : lang::trf(L"DLAA: each focus view drawn at the size asked, {size}",
                                            {{L"size", size(f.outW, f.outH)}}));
        return;
    }
    if (f.off == FocusModeOff::None) {
        if (sized && f.drawnW > 0 && f.drawnH > 0)
            notes.push_back(
                fsr ? lang::trf(L"Each focus view drawn at {drawn}, upscaled by FSR to the size asked, {size}",
                                {{L"drawn", size(f.drawnW, f.drawnH)}, {L"size", size(f.outW, f.outH)}})
                    : lang::trf(L"Each focus view drawn at {drawn}, upscaled by DLSS to the size asked, {size}",
                                {{L"drawn", size(f.drawnW, f.drawnH)}, {L"size", size(f.outW, f.outH)}}));
        return;
    }
    const wchar_t* why = nullptr;
    switch (f.off) {
        case FocusModeOff::ModNotAsked:
            why = I18N(L"The game's mod hasn't taken this mode yet (a moment after a change, or a mod without it)");
            break;
        case FocusModeOff::Refused:
            why = I18N(L"NVIDIA DLSS refused this mode: it stays refused until you pick another mode");
            break;
        case FocusModeOff::KeyOff:
            why = I18N(L"Lower modes are off: [experiment] ace_multiview_focus_upscale=0");
            break;
        case FocusModeOff::TexturesOff:
            why = I18N(L"Lower modes need focus textures, which are off: [experiment] ace_multiview_focus_textures=0");
            break;
        case FocusModeOff::TexturesRefused:
            why = I18N(L"Lower modes need focus textures, which were refused or not made (the log says why)");
            break;
        case FocusModeOff::NoFocusAa:
            why = I18N(
                L"DLSS isn't running on the focus views (ACE's anti-aliasing is FSR, or off): lower modes need it");
            break;
        case FocusModeOff::Settling:
            why = I18N(L"Starting the lower mode: DLSS must run on both focus views first");
            break;
        case FocusModeOff::Backoff:
            why = I18N(L"DLSS on the focus views stopped and came back: waiting before the lower mode again");
            break;
        case FocusModeOff::Capped:
            why = I18N(L"The lower mode stopped too often: DLAA for now, to spare NVIDIA's driver");
            break;
        case FocusModeOff::TooSmall:
            why = I18N(L"The focus views are too small to draw smaller");
            break;
        default:
            return;  // (None, Unknown, Msaa: above)
    }
    if (fsr) {  // (the reasons that name DLSS said for FSR; the views drawn at Native AA meanwhile)
        if (f.off == FocusModeOff::NoFocusAa)
            why = I18N(
                L"FSR isn't running on the focus views yet (the game's FSR dispatches not handed over: the "
                L"log says why)");
        else if (f.off == FocusModeOff::Settling)
            why = I18N(L"Starting the lower mode: FSR must run on both focus views first");
        else if (f.off == FocusModeOff::Backoff)
            why = I18N(L"FSR on the focus views stopped and came back: waiting before the lower mode again");
        else if (f.off == FocusModeOff::Capped)
            why = I18N(L"The lower mode stopped too often: Native AA for now");
        else if (f.off == FocusModeOff::Refused)
            why = I18N(
                L"This mode was refused (its upscaler couldn't be made): it stays refused until you pick another "
                L"mode");
        notes.push_back(lang::tr(why));
        notes.push_back(sized ? lang::trf(L"Drawn at Native AA for now: {size} each", {{L"size", size(f.outW, f.outH)}})
                              : std::wstring(lang::tr(L"Drawn at Native AA for now")));
        return;
    }
    if (f.gameAa == MenuFocusMode::GameAa::Fsr) {  // (no DLAA under the game's FSR: what is drawn instead)
        if (f.off == FocusModeOff::NoFocusAa) {    // (the core's focus AA hasn't run: the focus views drawn plain)
            notes.push_back(
                lang::tr(L"The game's anti-aliasing is FSR: focus modes need its DLSS (DLAA) for now, and "
                         L"the focus views are drawn without anti-aliasing."));
            return;
        }
        notes.push_back(lang::tr(why));
        notes.push_back(lang::tr(L"The game's anti-aliasing is FSR: focus modes need its DLSS (DLAA) for now."));
        return;
    }
    notes.push_back(lang::tr(why));
    notes.push_back(sized ? lang::trf(L"Drawn at DLAA for now: {size} each", {{L"size", size(f.outW, f.outH)}})
                          : std::wstring(lang::tr(L"Drawn at DLAA for now")));
}

}  // namespace

MenuResolution menu_resolution(const SettingsMenu& menu) {
    MenuResolution r;
    const MenuLaunch& l = menu.launch;
    const MenuPage page = menu_page(menu);
    const MenuItem section = menu_section(menu);
    if ((section != MenuItem::HeadResolution && page != MenuPage::Foveation && section != MenuItem::HeadView))
        return r;
    const MenuFit f = menu_fit(menu);
    const MenuValues& v = menu.values;
    r.shown = true;
    r.max = target(l, l.outer, l.focusWidth, l.focusHeight, l.cropWidth, l.cropHeight);
    r.current = target(l, f.periphery, f.focusWidth, f.focusHeight, v.crop_width(), v.crop_height());
    r.capped = f.peripheryCapped || f.focusCapped || f.focusCoreCapped;
    if (r.capped)
        r.asked = target(l, v.periphery, f.wantFocusWidth, f.wantFocusHeight, v.crop_width(), v.crop_height());
    return r;
}

MenuStats menu_stats(const SettingsMenu& menu) {
    MenuStats s;
    const MenuLaunch& l = menu.launch;
    const MenuFit f = menu_fit(menu);
    const double density = f.densityX;  // in effect: the fit's, horizontal
    if (l.nativePpd > 0)
        s.centerPpd = static_cast<int>(std::lround(l.nativePpd * (l.outputCap > 0 ? std::min(density, l.outputCap) : density) / 100));
    if (l.nativePpd > 0)
        s.peripheryPpd = static_cast<int>(std::lround(l.nativePpd * f.periphery / 100));
    // Rendered against both native eyes, in pixels when the native size is known (as the launcher).
    // The focus mask (a game with it, QVFR): the share of the focus views' pixels it skips, at their size in pixels (a
    // nominal 2000-wide native eye while the native size is unknown: only the margin depends on it).
    double masked = 0;
    if (l.focusMask && menu.values.focusMask) {
        const int nw = l.nativeWidth > 0 ? l.nativeWidth : 2000, nh = l.nativeHeight > 0 ? l.nativeHeight : 2000;
        masked = focus_mask_share(focus_area_of(menu.values.shape, menu.values.corners),
                                  static_cast<unsigned>(std::max(px(nw, f.focusWidth), 1)),
                                  static_cast<unsigned>(std::max(px(nh, f.focusHeight), 1)),
                                  static_cast<unsigned>(std::max(menu.values.focusMaskMargin, 0)));
    }
    double rendered, native;
    if (l.nativeWidth > 0 && l.nativeHeight > 0) {
        const auto area = [&](double w, double h) {
            return static_cast<double>(px(l.nativeWidth, w)) * px(l.nativeHeight, h);
        };
        rendered = 2 * (area(f.periphery * menu.values.crop_width() / 100, f.periphery * menu.values.crop_height() / 100) +
                        area(f.focusWidth, f.focusHeight) * (1 - masked));
        native = 2.0 * l.nativeWidth * l.nativeHeight;
        s.renderedPixels = rendered;
        s.nativePixels = native;
    } else {
        rendered = 2 * (f.periphery * f.periphery * menu.values.crop_width() * menu.values.crop_height() / 1e4 +
                        f.focusWidth * f.focusHeight * (1 - masked));
        native = 2 * 100.0 * 100.0;
    }
    s.savedPercent = static_cast<int>(std::lround((1 - rendered / native) * 100));
    return s;
}

std::vector<std::wstring> menu_notes(const SettingsMenu& menu) {
    std::vector<std::wstring> notes;
    const MenuPage page = menu_page(menu);
    if (page == MenuPage::Mod) {  // what turns the selected entry back on, as the launcher's card says it
        const int mod = menu_page_mod(menu);
        if (mod < 0)
            return notes;
        const MenuMod& m = menu.mods[static_cast<size_t>(mod)];
        const std::vector<MenuItem> items = menu_page_items(menu);
        const int k = menu_mod_entry(items[std::clamp(menu.selected, 0, static_cast<int>(items.size()) - 1)]);
        if (k < 0 || k >= static_cast<int>(m.settings.size()) ||
            mod_api::mod_setting_enabled(m.settings, static_cast<size_t>(k), m.values))
            return notes;
        const mod_api::ModSetting& s = m.settings[static_cast<size_t>(k)];
        std::wstring why = mod_api::mod_condition_text(s.enableIf, m.settings);
        if (why.empty() && s.section >= 0)
            why = mod_api::mod_condition_text(m.settings[static_cast<size_t>(s.section)].enableIf, m.settings);
        if (!why.empty())
            notes.push_back(lang::trf(L"Available when {condition}.", {{L"condition", why}}));
        return notes;
    }
    const MenuItem section = menu_section(menu);
    if (section == MenuItem::HeadShowcase) {
        if (menu.values.stock && !menu.launch.stockBlocked.empty())
            notes.push_back(L"Stock can't run: " + menu.launch.stockBlocked);
        notes.push_back(L"Stock: the game's eyes at full resolution, no focus views; each launch starts in QVFR");
        if (menu.values.overlay.abTable)
            notes.push_back(L"The table counts each side from its first 1.5 s on: turn it off and on to start again");
        return notes;
    }
    if (section == MenuItem::HeadCpu)
        return notes;
    if (page == MenuPage::Headset || page == MenuPage::Game)
        return notes;
    // ACE's Four views: a focus size that waits, said where the size is set (the Foveation page, the Resolution card).
    if ((page == MenuPage::Foveation || section == MenuItem::HeadResolution) && focus_size_waits(menu))
        notes.push_back(lang::tr(focus_size_wait_text(menu)));
    if (page == MenuPage::Color && section == MenuItem::HeadCarLight) {
        if (menu.launch.carLightFlowOff) {
            notes.push_back(lang::tr(L"Off while Optical flow is used for DLSS car motion"));
            notes.push_back(lang::tr(L"Choose Tracking for the cars’ motion in the launcher to have it back next launch"));
            return notes;
        }
        if (menu.values.carLight.on && !menu.launch.carLightReady)
            notes.push_back(lang::tr(L"Starts at the next launch (it was off when the game started)"));
        if (menu.values.carLight.on)
            notes.push_back(lang::tr(L"Relights the cars at night: highlights from the floodlights, shading in the creases"));
        return notes;
    }
    if (page == MenuPage::Color) {
        if (menu.values.color.on && menu.colorState == 1)
            notes.push_back(lang::tr(L"Paused: the runtime's periphery couldn't be graded, so the focus area isn't either"));
        else if (menu.values.color.on && menu.colorState == 2)
            notes.push_back(lang::tr(L"Not applied with focus_layer: the runtime shows the game's own periphery"));
        if (menu.values.color.on)
            notes.push_back(lang::tr(L"The whole view, periphery and focus alike; menus show as the game draws them"));
        return notes;
    }
    if (section == MenuItem::HeadDlss && menu.launch.ownDlss && menu.launch.dlssInGameChain) {
        // The SCS games: DLSS in the game's own anti-aliasing chain.
        if (menu.values.dlss.on && !menu.dlssWaiting.empty())
            notes.push_back(menu.dlssWaiting);  // in the player's language already (layer/menu.cpp)
        notes.push_back(lang::tr(L"Needs the game's anti-aliasing on TAA: the launcher sets it before each launch"));
        if (menu.values.dlss.on && menu.values.dlss.focusScale < 100)
            notes.push_back(lang::tr(fsr_runs(menu)
                                         ? I18N(L"Focus view drawn smaller and upscaled by FSR: less GPU, a little softer")
                                         : I18N(L"Focus view drawn smaller and upscaled by DLSS: less GPU, a little softer")));
        notes.push_back(lang::tr(fsr_runs(menu) ? I18N(L"Each change rebuilds FSR: a short stutter")
                                                : I18N(L"Each change rebuilds DLSS: a short stutter")));
        return notes;
    }
    if (section == MenuItem::HeadDlss && menu.launch.ownDlss && fsr_runs(menu)) {
        if (menu.values.dlss.on && menu.values.dlss.textureSharpening != 0 && !menu.launch.sharpeningReady)
            notes.push_back(lang::tr(L"Texture sharpening was off at launch: it starts at the next launch"));
        notes.push_back(lang::tr(menu.launch.noTextureSharpening  // (no such row to except)
                                     ? I18N(L"Each change rebuilds FSR: a short stutter")
                                     : I18N(L"Each change rebuilds FSR: a short stutter (not texture sharpening)")));
        return notes;
    }
    if (section == MenuItem::HeadDlss && menu.launch.ownDlss) {
        if (menu.values.dlss.on)
            notes.push_back(lang::tr(menu.values.dlss.eyePreset == 6
                                         ? I18N(L"Periphery F: cheaper, more aliasing; suits eye tracking")
                                         : I18N(L"Periphery K: steadier; F is cheaper and suits eye tracking")));
        if (menu.values.dlss.on && menu.values.dlss.textureSharpening != 0 && !menu.launch.sharpeningReady)
            notes.push_back(lang::tr(L"Texture sharpening was off at launch: it starts at the next launch"));
        notes.push_back(lang::tr(menu.launch.noTextureSharpening
                                     ? I18N(L"Each change rebuilds DLSS: a short stutter")
                                     : I18N(L"Each change rebuilds DLSS: a short stutter (not texture sharpening)")));
        return notes;
    }
    if (section == MenuItem::HeadNr) {
        const NrSettings& n = menu.values.nr;
        if (!menu.launch.ownNr) {  // the page without its DLL: what it needs (the DLL's folder applies at the next launch)
            notes.push_back(lang::tr(L"Needs your own nvngx_dlssnr.dll: choose it in the launcher's DLSS-NR card"));
            notes.push_back(lang::tr(L"Then restart the game: its settings show here"));
            return notes;
        }
        if (n.on && !menu.values.dlss.on)
            notes.push_back(lang::tr(L"Runs with DLSS on (Use DLSS, on the Picture page): it takes DLSS's depth and motion"));
        if (n.on)
            notes.push_back(lang::tr(L"Each view: 2 ms of GPU at least, about 2 ms and 130 MB a megapixel worked on"));
        if (n.on)
            notes.push_back(lang::tr(L"Preset, working sizes, coverage and order rebuild it: a short stutter"));
        return notes;
    }
    if (section == MenuItem::HeadDlss && menu.launch.apiDlss && !menu.launch.ownDlss && menu.launch.apiMultiView) {
        focus_mode_notes(menu, notes);  // what the Focus views mode does now, and why not when it can't
        notes.push_back(
            lang::tr(L"A preset applies a moment after you pick it: DLSS for the focus views is made again"));
        return notes;
    }
    if (section == MenuItem::HeadDlss && menu.launch.apiDlss && !menu.launch.ownDlss) {  // ACC's DLSS (four views)
        notes.push_back(lang::tr(L"A preset change restarts DLSS for a moment (a short stutter)"));
        return notes;
    }
    if (section == MenuItem::HeadVision ||
        (section == MenuItem::HeadDlss && !menu.launch.ownDlss))
        return notes;
    if (section == MenuItem::HeadFoveation) {
        // On the shape's lines: what Custom shape does (the resolution's notes stay with the Resolution section).
        const std::vector<MenuItem> items = menu_page_items(menu);
        const MenuItem at = items[std::clamp(menu.selected, 0, static_cast<int>(items.size()) - 1)];
        const bool shapeLine = at == MenuItem::Shape || at == MenuItem::ShapePoint || at == MenuItem::ShapePointY ||
                               at == MenuItem::ShapePointX;
        if (shapeLine) {
            const bool masks = menu.launch.focusMask && menu.values.focusMask;
            notes.push_back(lang::tr(
                !menu.values.shape.custom
                    ? I18N(L"Custom shape outlines the focus area with up to 10 points, e.g. your windscreen's shape")
                : at == MenuItem::ShapePoint
                    ? I18N(L"Add or remove points in the launcher: click the focus area to add, right-click a point to remove")
                : masks ? I18N(L"What's outside the shape isn't rendered: the shape saves pixels too")
                        : I18N(L"The focus views still render the whole box: the shape picks what stays sharp")));
            return notes;
        }
    }
    if (section == MenuItem::HeadView) {
        // The FOV follows at once; the views' pixels only without DLSS (and up to the launch size). A game that takes its
        // projection once per start: the whole crop at its next start.
        if (menu.launch.cropNextStart) {
            if (menu.launch.cropPage) {
                // A tighter crop shows now as a mask over what the game renders; it renders the smaller view (the
                // pixel saving) from its next race, and a side with less crop than at the race's start waits for it too.
                // With the helmet on nothing is masked live (layer/views4_d3d11.cpp): the whole crop at the next race.
                const MenuValues& v = menu.values;
                const bool looser = v.crop ? v.cropTop < menu.launch.cropLaunchTop || v.cropBottom < menu.launch.cropLaunchBottom ||
                                                 v.cropOuter < menu.launch.cropLaunchOuter ||
                                                 v.cropInner < menu.launch.cropLaunchInner
                                           : menu.launch.cropLaunchTop > 0 || menu.launch.cropLaunchBottom > 0 ||
                                                 menu.launch.cropLaunchOuter > 0 || menu.launch.cropLaunchInner > 0;
                if (v.helmet.on) {
                    notes.push_back(lang::tr(L"The crop applies at the next launch in this game"));
                } else {
                    notes.push_back(lang::tr(L"Shown now; the game renders the smaller view from the next race"));
                    if (looser)
                        notes.push_back(lang::tr(L"Less crop than at this race's start applies at the next race"));
                }
            }
            return notes;
        }
        if (menu.launch.dlssHeld)
            notes.push_back(lang::tr(L"DLSS is on: the view crops now, its pixel savings apply at the next launch"));
        if (menu.values.crop_width() > menu.launch.cropWidth + 0.5 || menu.values.crop_height() > menu.launch.cropHeight + 0.5)
            notes.push_back(lang::tr(L"Less crop than at launch: the periphery is softer until the next launch"));
        return notes;
    }
    if (!menu.dlssState.empty())  // in the player's language already (layer/menu.cpp)
        notes.push_back(menu.dlssState);
    if (menu.launch.dlssHeld)
        notes.push_back(lang::tr(L"DLSS is on: resolution changes apply at the next launch"));
    else if (menu.launch.apiPath && !menu.launch.apiMultiView) {  // (Four views: the next-launch note below)
        // The API path's periphery is live from its launch value down to a quarter of it (the game's eye targets are
        // made once, at launch); above, at the next launch.
        const double top = menu.launch.outer, floor = menu.launch.outer / 4;
        if (menu.values.periphery > top + 0.5)
            notes.push_back(lang::trf(L"Periphery above its launch value ({percent}) applies at the next launch",
                                      {{L"percent", percent(top)}}));
        else if (menu.values.periphery < floor - 0.5)
            notes.push_back(
                lang::trf(L"Periphery stays at {percent} (a quarter of its launch value) until the next launch",
                          {{L"percent", percent(floor)}}));
        else
            notes.push_back(
                lang::trf(L"Periphery applies now up to its launch value ({percent}); focus density and mode too",
                          {{L"percent", percent(top)}}));
    } else if (!menu.launch.liveResolution)
        notes.push_back(lang::tr(L"Resolution changes apply at the next launch in this game"));
    else if (menu.launch.peripheryDown) {  // Four views with live eyes: from the launch size down, or held and why
        const wchar_t* why = periphery_hold_reason(menu.peripheryHold);
        if (why && std::lround(menu.values.periphery) < std::lround(menu.launch.outer))
            notes.push_back(lang::trf(L"Periphery stays at its launch size ({percent}) now: {reason}",
                                      {{L"percent", percent(menu.launch.outer)}, {L"reason", lang::tr(why)}}));
        else if (std::lround(menu.values.periphery) <= std::lround(menu.launch.outer))
            notes.push_back(
                lang::trf(L"Periphery applies now up to its launch size ({percent}); above it needs a "
                          L"relaunch",
                          {{L"percent", percent(menu.launch.outer)}}));
    } else if (menu.launch.peripheryNextStart)
        notes.push_back(lang::tr(L"Periphery resolution applies at the next launch in this game; focus density and size "
                                 L"apply now"));
    const MenuFit f = menu_fit(menu);
    const MenuLaunch& l = menu.launch;
    const bool known = l.nativeWidth > 0 && l.nativeHeight > 0;
    if (f.focusCapped)
        notes.push_back(
            known ? lang::trf(L"Focus area needs {needed} px, {fits} fits: lower Focus density, width or height",
                              {{L"needed", pixels(l, f.wantFocusWidth, f.wantFocusHeight)},
                               {L"fits", pixels(l, f.focusWidth, f.focusHeight)}})
                  : std::wstring(
                        lang::tr(L"Focus area is too large for this launch: lower Focus density, width or height")));
    // The periphery's views at a density, over the FOV crop's share of the eye.
    const auto periphery = [&](double density) {
        return pixels(l, density * menu.values.crop_width() / 100, density * menu.values.crop_height() / 100);
    };
    if (f.peripheryHeld) {
        // (the Resolution section's note above says it applies at the next launch)
    } else if (f.peripheryCapped && f.peripheryByRoom)
        notes.push_back(
            known ? lang::trf(L"Periphery needs {needed} px, the focus area leaves {left}: lower Focus density or "
                              L"size to make room",
                              {{L"needed", periphery(menu.values.periphery)}, {L"left", periphery(f.periphery)}})
                  : std::wstring(lang::tr(L"Periphery needs more room: lower Focus density or size to make room")));
    else if (f.peripheryCapped && f.peripheryRaised)
        notes.push_back(lang::trf(L"Periphery below {percent} isn't used in this game: {percent} now",
                                  {{L"percent", percent(f.periphery)}}));
    else if (f.peripheryCapped)
        notes.push_back(lang::trf(L"Periphery above {percent} does not fit this launch: relaunch to use it",
                                  {{L"percent", percent(f.periphery)}}));
    return notes;
}

std::vector<MenuLine> menu_lines(const SettingsMenu& menu, bool shown) {
    std::vector<MenuLine> lines;
    const std::vector<MenuItem> items = menu_page_items(menu);
    MenuValues v = menu.values;
    const MenuFit fit = menu_fit(menu);
    const Words w{shown};  // the panel's language, or English for the log (layer/menu.cpp)
    const auto on_off = [&w](bool on) { return std::wstring(w.t(on ? I18N(L"On") : I18N(L"Off"))); };
    const int mod = menu_page_mod(menu);
    for (size_t i = 0; i < items.size(); ++i) {
        MenuLine line;
        if (mod >= 0 && (menu_mod_heading(items[i]) || menu_mod_entry(items[i]) >= 0)) {
            // A mod's line: its label and value as the launcher's card shows them (the mod's own words).
            const MenuMod& m = menu.mods[static_cast<size_t>(mod)];
            line.selected = static_cast<int>(i) == menu.selected;
            if (menu_mod_heading(items[i])) {
                const int k = static_cast<int>(items[i]) - kMenuModHead0;
                line.header = true;
                line.selected = false;
                line.label = k < static_cast<int>(m.settings.size()) ? m.settings[static_cast<size_t>(k)].label : m.name;
                lines.push_back(line);
                continue;
            }
            const size_t k = static_cast<size_t>(menu_mod_entry(items[i]));
            if (k >= m.settings.size()) {
                lines.push_back(line);
                continue;
            }
            const mod_api::ModSetting& s = m.settings[k];
            line.label = s.label;
            if (s.kind == mod_api::ModSetting::Kind::Preset) {
                const int at = mod_api::mod_preset_selected(s, m.values);
                line.value = at >= 0 ? s.options[static_cast<size_t>(at)].label : std::wstring(w.t(I18N(L"Custom")));
            } else {
                const auto it = m.values.find(s.key);
                const std::string value = it != m.values.end() && !it->second.empty() ? it->second : s.def;
                line.value = s.kind == mod_api::ModSetting::Kind::Toggle ? on_off(value == "1")
                                                                         : mod_api::mod_value_text(s, value);
            }
            line.disabled = !mod_api::mod_setting_enabled(m.settings, k, m.values);
            lines.push_back(line);
            continue;
        }
        line.label = items[i] == MenuItem::DlssOn && fsr_runs(menu)        ? w.t(I18N(L"Use FSR"))
                     : items[i] == MenuItem::HeadDlss && fsr_runs(menu)    ? L"FSR"
                     : items[i] == MenuItem::FocusOffset && !v.eyeTracking ? w.t(I18N(L"Vertical position"))
                     : items[i] == MenuItem::FocusOffsetX && !v.eyeTracking ? w.t(I18N(L"Horizontal position"))
                                                                            : w.t(spec(items[i]).label);
        line.selected = static_cast<int>(i) == menu.selected;
        line.header = menu_item_is_header(items[i]);
        if (line.header) {
            line.selected = false;
            lines.push_back(line);
            continue;
        }
        if (items[i] == MenuItem::Page) {
            const int pages = static_cast<int>(menu_pages(menu).size());
            line.value = w.f(I18N(L"{page}  {number} of {count}"),
                             {{L"page", page_name(menu, menu_page(menu), w, std::clamp(menu.page, 0, pages - 1))},
                              {L"number", std::to_wstring(std::clamp(menu.page, 0, pages - 1) + 1)},
                              {L"count", std::to_wstring(pages)}});
        } else if (items[i] == MenuItem::Optimize)
            line.value = std::wstring(menu.optimizeStatus.empty() ? w.t(I18N(L"Right: start · Left: undo"))
                                                                  : w.t(menu.optimizeStatus.c_str()));  // optimizer.cpp's
        else if (items[i] == MenuItem::Profile) {
            const bool known = menu.profile >= 0 && menu.profile < static_cast<int>(menu.profiles.size());
            // A preset's name in the player's language (profiles.cpp marks them); a saved one's as written.
            const std::wstring name = known ? std::wstring(w.t(menu.profiles[menu.profile].c_str())) : std::wstring();
            line.value = !known                ? std::wstring(w.t(I18N(L"Your own")))
                         : menu.profileChanged ? w.f(I18N(L"{profile} (changed)"), {{L"profile", name}})
                                               : name;
        }
        else if (items[i] == MenuItem::NrStyle)
            line.value = w.t(dlss_choice_name(kNrStyles, v.nr.style));
        else if (items[i] == MenuItem::NrPreset)
            line.value = w.t(dlss_choice_name(kNrPresets, v.nr.preset));
        else if (items[i] == MenuItem::NrOrder)
            line.value = w.t(v.nr.beforeDlss ? I18N(L"Before DLSS") : I18N(L"After DLSS"));
        else if (items[i] == MenuItem::NrLimit)
            line.value = w.f(I18N(L"{megapixels} MP a view"),
                             {{L"megapixels", std::to_wstring(v.nr.workingLimit / 10) + L"." +
                                                  std::to_wstring(v.nr.workingLimit % 10)}});
        else if (const bool* flag = nr_flag(v.nr, items[i]))
            line.value = on_off(*flag);
        else if (const int* number = nr_number(v.nr, items[i]))
            line.value = std::to_wstring(*number) + L"%";
        else if (items[i] == MenuItem::DlssOn)
            line.value = on_off(v.dlss.on);
        else if (items[i] == MenuItem::DlssUpscaler)
            line.value = v.dlss.upscaler == 1 ? L"AMD FSR" : L"NVIDIA DLSS";
        else if (items[i] == MenuItem::DlssFsrVersion)
            line.value = dlss_choice_name(kFsrVersions, v.dlss.fsrVersion);
        else if (items[i] == MenuItem::DlssFocusMode && focus_game_msaa(menu)) {  // (fixed: the note says why)
            line.value = w.t(I18N(L"MSAA (the game's)"));
            line.disabled = true;
        } else if (items[i] == MenuItem::DlssFocusMode &&
                   (fsr_runs(menu) || focus_fsr_native(menu) || focus_fsr_below(menu)) && v.dlss.focusScale >= 100)
            line.value = w.t(I18N(L"Native AA"));
        else if (items[i] == MenuItem::DlssFocusMode) {
            line.value = std::wstring(w.t(dlss_choice_name(kDlssFocusModes, v.dlss.focusScale))) +
                         (v.dlss.focusScale < 100 ? L" (" + std::to_wstring(v.dlss.focusScale) + L"%)" : L"");
            if (focus_mode_held(menu)) {  // ACE's Four views: a lower mode that can't run now (the note says why)
                line.capped = true;
                line.value += L"  " + std::wstring(w.t(focus_fsr_below(menu)    ? I18N(L"(off now)")
                                                       : focus_fsr_native(menu) ? I18N(L"(Native AA now)")
                                                                                : I18N(L"(DLAA now)")));
            } else if (focus_mode_waits(menu)) {  // (the mod's budget: the mode before still runs)
                line.capped = true;
                line.value += L"  " + std::wstring(w.t(I18N(L"(waits)")));
            }
        } else if (items[i] == MenuItem::DlssFocusPreset)
            line.value = v.dlss.focusPreset ? w.t(dlss_choice_name(kDlssFocusPresets, v.dlss.focusPreset))
                         : menu.launch.apiDlss ? w.t(I18N(L"The game's own"))
                         : v.dlss.focusScale == 50 ? w.t(I18N(L"Default (M)"))
                                                   : w.t(I18N(L"Default (K)"));
        else if (items[i] == MenuItem::DlssEyePreset)
            line.value = w.t(dlss_choice_name(kDlssEyePresets, v.dlss.eyePreset));
        else if (items[i] == MenuItem::DlssSharpening)
            line.value = w.t(dlss_choice_name(kDlssTextureSharpening, v.dlss.textureSharpening));
        else if (items[i] == MenuItem::DlssLightGlow)  // under AMD FSR Low and High read as Off (they don't run there)
            line.value = w.t(fsr_runs(menu) ? dlss_choice_name(kFsrLightGlow, v.dlss.lightGlow)
                                            : dlss_choice_name(kDlssLightGlow, v.dlss.lightGlow));
        else if (items[i] == MenuItem::Outline)
            line.value = on_off(v.outline);
        else if (items[i] == MenuItem::FocusCorridor)
            line.value = on_off(v.focusCorridor);
        else if (items[i] == MenuItem::FocusCorridorWidth)
            line.value = std::to_wstring(v.focusCorridorWidth) + L" m";
        else if (items[i] == MenuItem::FocusCorridorPreset)
            line.value = w.t(v.focusCorridorPreset == 1 ? I18N(L"Preset B") : I18N(L"Preset A"));
        else if (items[i] == MenuItem::FocusCorridorSpread)
            line.value = std::to_wstring(v.focusCorridorSpread) + L"\u00b0";
        else if (items[i] == MenuItem::FocusCorridorBlend)
            line.value = std::to_wstring(v.focusCorridorBlend / 10) + L"." + std::to_wstring(v.focusCorridorBlend % 10) +
                         L" m";
        else if (items[i] == MenuItem::FocusCorridorShow)
            line.value = on_off(v.focusCorridorShow);
        else if (items[i] == MenuItem::TextureDetailOn)
            line.value = on_off(v.textureDetailOn);
        else if (items[i] == MenuItem::TextureDetailMips) {
            wchar_t levels[16];
            std::swprintf(levels, 16, L"%.2f", v.textureDetailMips / 100.0);
            line.value = w.f(I18N(L"{levels} mip levels"), {{L"levels", levels}});
        }
        else if (items[i] == MenuItem::FocusCorridorHeight)
            line.value = std::to_wstring(v.focusCorridorHeight / 10) + L"." + std::to_wstring(v.focusCorridorHeight % 10) +
                         L" m";
        else if (items[i] == MenuItem::Shape)
            line.value = w.t(v.shape.custom ? I18N(L"Custom shape") : I18N(L"Rectangle"));
        else if (items[i] == MenuItem::ShapePoint)  // "Whole shape", "Point 2 of 5"
            line.value = menu.shapePoint <= kFocusWholeShape
                             ? std::wstring(w.t(I18N(L"Whole shape")))
                             : w.f(I18N(L"Point {n} of {count}"),
                                   {{L"n", std::to_wstring(std::clamp(menu.shapePoint, 0, std::max(v.shape.count, 1) - 1) + 1)},
                                    {L"count", std::to_wstring(v.shape.count)}});
        else if (items[i] == MenuItem::ShapePointY || items[i] == MenuItem::ShapePointX) {
            // The picked point's place, or the whole shape's middle.
            const FocusPoint p =
                menu.shapePoint <= kFocusWholeShape
                    ? focus_shape_centre(v.shape)
                    : v.shape.points[std::clamp(menu.shapePoint, 0, std::clamp(v.shape.count, 1, kFocusPointsMax) - 1)];
            line.value = std::to_wstring(items[i] == MenuItem::ShapePointY ? p.y : p.x);
        }
        else if (items[i] == MenuItem::EyeTracking)
            line.value = w.t(v.eyeTracking ? I18N(L"Eye tracked") : I18N(L"Fixed"));
        else if (items[i] == MenuItem::Overlay)
            line.value = on_off(v.overlay.enabled);
        else if (items[i] == MenuItem::ShowcaseStock)
            line.value = w.t(v.stock ? I18N(L"Stock") : I18N(L"QVFR"));
        else if (items[i] == MenuItem::AbTable)
            line.value = on_off(v.overlay.abTable);
        else if (items[i] == MenuItem::OverlayStyle)
            line.value = w.t(v.overlay.compact ? I18N(L"Compact") : I18N(L"Full"));
        else if (items[i] == MenuItem::LookToShow || items[i] == MenuItem::ClockLookToShow) {
            // The cards are head-locked: with the focus fixed (no eye gaze) nothing reveals them, so they stay visible.
            const bool on = items[i] == MenuItem::LookToShow ? v.overlay.lookToShow : v.clock.lookToShow;
            line.value = on && !v.eyeTracking ? std::wstring(w.t(I18N(L"On (needs eye tracking; cards stay visible)")))
                                              : on_off(on);
            line.capped = on && !v.eyeTracking;
        }
        else if (items[i] == MenuItem::LookToShowDim)
            line.value = std::to_wstring(v.overlay.lookDim) + L"%";
        else if (items[i] == MenuItem::RegulatorGauges)  // shown only in the full style
            line.value = v.overlay.compact && v.overlay.regulatorGauges
                             ? std::wstring(w.t(I18N(L"On (shows with the full style)")))
                             : on_off(v.overlay.regulatorGauges);
        else if (items[i] == MenuItem::ClockLookDim)
            line.value = std::to_wstring(v.clock.lookDim) + L"%";
        else if (items[i] == MenuItem::Clock)
            line.value = on_off(v.clock.enabled);
        else if (items[i] == MenuItem::Clock24)
            line.value = on_off(v.clock.hour24);
        else if (items[i] == MenuItem::HotkeyFooter)
            line.value = on_off(v.hotkeyFooter);
        else if (items[i] == MenuItem::CpuIsolateMain)
            line.value = on_off(v.cpuIsolateMain);
        else if (items[i] == MenuItem::Turbo)
            line.value = on_off(v.turbo);
        else if (items[i] == MenuItem::OwnFgAutomatic)
            line.value = w.t(!v.fgOn ? I18N(L"Off") : v.fgAutomatic ? I18N(L"Automatic") : I18N(L"Fixed 2x"));
        else if (items[i] == MenuItem::OwnFgPacing)
            line.value = w.t(v.fgInterpolate ? I18N(L"Picture Perfect") : I18N(L"Lowest Latency"));
        else if (items[i] == MenuItem::OwnFgBelow)  // fps at the headset's refresh, the share beside it
            line.value = menu.launch.refreshHz > 0
                             ? w.f(I18N(L"{fps} fps ({percent}%)"),
                                   {{L"fps", std::to_wstring(static_cast<int>(std::lround(menu.launch.refreshHz *
                                                                                         v.fgAutoBelow / 100.0)))},
                                    {L"percent", std::to_wstring(v.fgAutoBelow)}})
                             : w.f(I18N(L"{percent}% of the refresh"), {{L"percent", std::to_wstring(v.fgAutoBelow)}});
        else if (items[i] == MenuItem::OwnFgHeadroom)
            line.value = std::to_wstring(v.fgAutoHeadroom) + L"%";
        else if (items[i] == MenuItem::ColorOn)
            line.value = on_off(v.color.on);
        else if (items[i] == MenuItem::CarLightOn)
            line.value = menu.launch.carLightFlowOff ? w.t(I18N(L"Off (optical flow)")) : on_off(v.carLight.on);
        else if (items[i] == MenuItem::CarLightQuality) {
            static const wchar_t* const kNames[kCarLightPresets] = {I18N(L"Low"), I18N(L"Medium"), I18N(L"High")};
            const int p = car_lighting_preset_of(v.carLight);
            line.value = w.t(p < 0 ? I18N(L"Custom") : kNames[p]);
        } else if (items[i] == MenuItem::CarLightShadows)
            line.value = on_off(v.carLight.shadows);
        else if (items[i] == MenuItem::CarLightDetail)
            line.value = on_off(v.carLight.detail);
        else if (items[i] == MenuItem::CarLightReflections)
            line.value = on_off(v.carLight.reflections);
        else if (items[i] == MenuItem::CarLightHeadlights)
            line.value = on_off(v.carLight.headlights);
        else if (items[i] == MenuItem::CarLightGround)
            line.value = on_off(v.carLight.ground);
        else if (items[i] == MenuItem::CarLightNightVision)
            line.value = on_off(v.carLight.nightVision);
        else if (items[i] == MenuItem::CarLightFill || items[i] == MenuItem::CarLightOcclusion ||
                 items[i] == MenuItem::CarLightHighlights || items[i] == MenuItem::CarLightGloss)
            line.value = std::to_wstring(*value_of(v, items[i])) + L"%";
        else if (items[i] == MenuItem::CarLightSmooth)
            line.value = v.carLight.smooth ? std::to_wstring(v.carLight.smooth) + L" cm" : on_off(false);
        else if (items[i] == MenuItem::ColorExposure)
            line.value = color_exposure_text(v.color.exposure);
        else if (items[i] == MenuItem::ColorBrightness || items[i] == MenuItem::ColorContrast ||
                 items[i] == MenuItem::ColorSaturation)
            line.value = color_percent_text(*value_of(v, items[i]));
        else if (items[i] == MenuItem::Crop)
            line.value = on_off(v.crop);
        else if (items[i] == MenuItem::Helmet)
            line.value = on_off(v.helmet.on);
        else if (items[i] == MenuItem::HelmetDebug)
            line.value = on_off(v.helmet.debugLight);
        else if (items[i] == MenuItem::Visor)
            line.value = w.t(kVisorPositionNames[static_cast<int>(v.helmet.visor)]);
        else if (items[i] == MenuItem::HelmetSize)
            line.value = std::to_wstring(v.helmet.size) + L"°";
        else if (items[i] == MenuItem::HelmetHeight)
            line.value = degrees(w, v.helmet.height, I18N(L"{degrees} up"), I18N(L"{degrees} down"));
        else if (items[i] == MenuItem::FocusOffset)
            line.value = degrees(w, v.offset.for_mode(v.eyeTracking), I18N(L"{degrees} up"), I18N(L"{degrees} down"));
        else if (items[i] == MenuItem::FocusOffsetX)
            line.value = degrees(w, v.offset.for_mode_x(v.eyeTracking), I18N(L"{degrees} right"), I18N(L"{degrees} left"));
        else if (items[i] == MenuItem::GazeDeadzone)
            line.value = !v.eyeTracking        ? std::wstring(w.t(I18N(L"Eye tracking off")))
                         : v.gazeDeadzone == 0 ? std::wstring(w.t(I18N(L"Off (follows every sample)")))
                                               : gaze_deadzone_text(v.gazeDeadzone) + L"°";
        else if (items[i] == MenuItem::FocusQuadDistance)
            line.value = std::to_wstring(focus_quad_metres(v.focusQuadStep)) + L" m";
        else if (items[i] == MenuItem::FocusLayerEdge) {
            // [experiment] focus_layer_alpha's modes, numbered as in the log ("focus_layer_alpha=N")
            static const wchar_t* const kEdgeModes[9] = {
                I18N(L"Unpremultiplied"),       I18N(L"Premultiplied, linear"), I18N(L"Premultiplied, sRGB"),
                I18N(L"Test: periphery copy"),  I18N(L"Test: hidden"),          I18N(L"Test: half, linear"),
                I18N(L"Test: half, sRGB"),      I18N(L"Focus alone, feather in alpha"),
                I18N(L"Focus alone, linear")};
            const int mode = std::clamp(v.focusLayerAlpha, 0, 8);
            line.value = std::to_wstring(mode) + L" " + w.t(kEdgeModes[mode]);
        } else if ((items[i] == MenuItem::Sharpening && v.sharpen == 0) ||
                 (items[i] == MenuItem::TextureMatch && v.textureMatch == 0))
            line.value = w.t(I18N(L"Off"));
        else if (items[i] == MenuItem::EyeOff)
            line.value = w.t(v.eyeOff == 1   ? I18N(L"Left (right eye only)")
                             : v.eyeOff == 2 ? I18N(L"Right (left eye only)")
                                             : I18N(L"None"));
        else if (items[i] == MenuItem::HelmetDetail)
            line.value = w.t(kHelmetDetailNames[v.helmet.detail ? 1 : 0]);
        else if (items[i] == MenuItem::HelmetDepth)
            line.value = v.helmet.depth ? std::to_wstring(v.helmet.depth) + L" cm" : std::wstring(w.t(I18N(L"Far")));
        else if (items[i] == MenuItem::OverlayYaw)
            line.value = degrees(w, v.overlay.yaw, I18N(L"{degrees} right"), I18N(L"{degrees} left"));
        else if (items[i] == MenuItem::OverlayPitch)
            line.value = degrees(w, v.overlay.pitch, I18N(L"{degrees} up"), I18N(L"{degrees} down"));
        else if (items[i] == MenuItem::OverlayWidth)
            line.value = std::to_wstring(v.overlay.width) + L"°";
        else if (items[i] == MenuItem::ClockYaw)
            line.value = degrees(w, v.clock.yaw, I18N(L"{degrees} right"), I18N(L"{degrees} left"));
        else if (items[i] == MenuItem::ClockPitch)
            line.value = degrees(w, v.clock.pitch, I18N(L"{degrees} up"), I18N(L"{degrees} down"));
        else if (items[i] == MenuItem::ClockWidth)
            line.value = std::to_wstring(v.clock.width) + L"°";
        else if (items[i] == MenuItem::MenuYaw)
            line.value = degrees(w, v.placement.yaw, I18N(L"{degrees} right"), I18N(L"{degrees} left"));
        else if (items[i] == MenuItem::MenuPitch)
            line.value = degrees(w, v.placement.pitch, I18N(L"{degrees} up"), I18N(L"{degrees} down"));
        else if (items[i] == MenuItem::MenuWidth)
            line.value = std::to_wstring(v.placement.width) + L"°";
        else
            line.value = std::to_wstring(*value_of(v, items[i])) + L"%";
        // What is in effect when the asked value does not fit the launch size.
        if (items[i] == MenuItem::Periphery && fit.peripheryCapped && fit.peripheryHeld && menu.launch.peripheryDown) {
            line.capped = true;  // (the Resolution section's note says why)
            line.value += L"  " + std::wstring(w.t(I18N(L"(launch size now)")));
        } else if (items[i] == MenuItem::Periphery && fit.peripheryCapped) {
            line.capped = true;
            line.value += L"  " + w.f(I18N(L"({percent} now)"), {{L"percent", percent(fit.periphery)}});
        } else if (items[i] == MenuItem::Density && fit.focusCapped) {
            line.capped = true;
            line.value += L"  " + (std::lround(fit.densityX) == std::lround(fit.densityY)
                                       ? w.f(I18N(L"({percent} now)"), {{L"percent", percent(fit.densityX)}})
                                       : w.f(I18N(L"({width} x {height} now)"),
                                             {{L"width", percent(fit.densityX)}, {L"height", percent(fit.densityY)}}));
        } else if (items[i] == MenuItem::Density && focus_core_capped(menu) &&
                   menu.focusMode.densitySent == v.density) {  // (the core's cap, for the value it was given)
            const MenuFocusMode& fm = menu.focusMode;
            const double asked = fm.densitySent;
            const double nowX = asked * fm.drawnW / fm.askedW, nowY = asked * fm.drawnH / fm.askedH;
            line.capped = true;
            line.value += L"  " + (std::lround(nowX) == std::lround(nowY)
                                       ? w.f(I18N(L"({percent} now)"), {{L"percent", percent(nowX)}})
                                       : w.f(I18N(L"({width} x {height} now)"),
                                             {{L"width", percent(nowX)}, {L"height", percent(nowY)}}));
        } else if ((items[i] == MenuItem::Width || items[i] == MenuItem::Height || items[i] == MenuItem::Density) &&
                   focus_size_waits(
                       menu)) {  // (ACE's Four views: the size before still drawn; the page's note says why)
            line.capped = true;
            line.value += L"  " + std::wstring(w.t(I18N(L"(waits)")));
        }
        lines.push_back(line);
    }
    return lines;
}

MenuPlacement read_menu_placement(const wchar_t* ini) {
    const auto read = [ini](const wchar_t* key, int fallback) { return ini_signed(ini, L"menu", key, fallback); };
    MenuPlacement p;
    p.yaw = std::clamp(read(L"yaw", p.yaw), -kMenuYawMax, kMenuYawMax);
    p.pitch = std::clamp(read(L"pitch", p.pitch), -kMenuPitchMax, kMenuPitchMax);
    p.width = std::clamp(read(L"width", p.width), kMenuWidthMin, kMenuWidthMax);
    return p;
}

MenuPose menu_pose(const MenuPlacement& p, float aspect) {
    constexpr double kRad = 3.14159265358979 / 180;
    const double yaw = p.yaw * kRad, pitch = p.pitch * kRad;
    MenuPose pose;
    pose.position[0] = static_cast<float>(kMenuDistance * std::sin(yaw) * std::cos(pitch));
    pose.position[1] = static_cast<float>(kMenuDistance * std::sin(pitch));
    pose.position[2] = static_cast<float>(-kMenuDistance * std::cos(yaw) * std::cos(pitch));
    // Turn about Y by -yaw, then about X by pitch: the quad's +Z (its front) points back at the eye.
    const double hy = -yaw / 2, hp = pitch / 2;
    pose.orientation[0] = static_cast<float>(std::cos(hy) * std::sin(hp));
    pose.orientation[1] = static_cast<float>(std::sin(hy) * std::cos(hp));
    pose.orientation[2] = static_cast<float>(-std::sin(hy) * std::sin(hp));
    pose.orientation[3] = static_cast<float>(std::cos(hy) * std::cos(hp));
    pose.width = static_cast<float>(2 * kMenuDistance * std::tan(p.width * kRad / 2));
    pose.height = pose.width * aspect;
    return pose;
}

}  // namespace simqvfr
