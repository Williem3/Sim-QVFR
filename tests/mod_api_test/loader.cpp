// mod_api_test: mod DLLs through the core's real loader: the SCS games' (and older cores' tables), the SDK's example,
// Assetto Corsa's with its probe on WARP, a game a mod adds, and a mod's own settings.

#include "common.h"

namespace mod_api_test_impl {

namespace {

// The module an address is in.
HMODULE module_of(const void* address) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &m);
    return m;
}

}  // namespace

// The SCS games' mod DLL (SIM_QVFR_SCS_AS_MOD) through the core's real loader: mods\scs\sim-qvfr-scs.dll beside the
// core (here the test program, in build\<config>), LoadLibraryExW by full path, sqvfr_mod_entry, the tables.
void scs_dll_through_the_loader() {
    const std::wstring folder = simqvfr::mod_api::mods_folder();
    check(folder.size() > 5 && _wcsicmp(folder.c_str() + folder.size() - 5, L"\\mods") == 0, "the mods folder");
    std::string why;
    check(!simqvfr::mod_api::load_mod_dll(L"mods\\scs\\sim-qvfr-scs.dll", &::ats::kGame, why) &&
              why.find("full path") != std::string::npos,
          "a relative path is refused");
    check(!simqvfr::mod_api::load_mod_dll(folder + L"\\none\\sim-qvfr-none.dll", &::ats::kGame, why) &&
              why.find("no mod") != std::string::npos,
          "a missing mod is refused");
#ifdef SIM_QVFR_SCS_AS_MOD
    const std::wstring path = simqvfr::mod_api::mod_dll_path(L"scs", L"sim-qvfr-scs.dll");
    const GameInfo* games[2] = {&::ats::kGame, &::ets2::kGame};
    for (const GameInfo* game : games) {
        auto a = simqvfr::mod_api::load_mod_dll(path, game, why, "scs", true);
        check(a != nullptr, "the SCS mod DLL loads");
        if (!a) {
            std::printf("  why: %s\n", why.c_str());
            continue;
        }
        const SqvfrMod& t = a->table();
        const HMODULE dll = GetModuleHandleW(L"sim-qvfr-scs.dll");
        check(dll != nullptr && module_of(reinterpret_cast<const void*>(t.has_qvfr)) == dll &&
                  module_of(t.self) == dll,
              "the table and its mod are the DLL's");
        check(t.abi == SQVFR_ABI_VERSION && t.size == sizeof(SqvfrMod) && std::strcmp(t.gameId, game->id) == 0,
              "the DLL's table: ABI, size, its game");
        check(a->info() == game && !a->has_qvfr() && !a->own_qvfr(nullptr) && !a->wants_gaze() && !a->shows_overlay() &&
                  !a->observes_d3d11() && a->hang_watch_s() == 30 &&
                  a->qvfr_multi_view() == simqvfr::games::QvfrMultiView::none,
              "the DLL's SCS adapter answers as the built-in one before a launch");
        XrFrameEndInfo fe = {XR_TYPE_FRAME_END_INFO};
        check(a->adjust_frame_end(&fe, nullptr) == &fe, "the DLL passes a frame on when the corner is off");
    }
    // Through the trust check: the package's own path in this unsigned build loads; the same file taken for a
    // third-party mod needs the user's approval of exactly it, and never loads online unsigned.
    {
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring ini = std::wstring(temp) + L"sim-qvfr-mod-loader-test.ini";
        DeleteFileW(ini.c_str());
        simqvfr::mod_api::TrustVerdict verdict;
        using simqvfr::mod_api::ModTrust;
        check(simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, true, false, verdict, why) &&
                  verdict.trust == ModTrust::FirstPartyUnsignedBuild,
              "checked: the package's own mod loads in an unsigned build");
        check(!simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, false, false, verdict, why) &&
                  verdict.trust == ModTrust::Refused,
              "checked: as a third-party mod, not approved: refused");
        simqvfr::mod_api::ModApproval a;
        a.sha256 = simqvfr::sha256_file(path.c_str());
        simqvfr::mod_api::write_mod_approval(ini, L"scs", a);
        check(simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, false, false, verdict, why) &&
                  verdict.trust == ModTrust::Community,
              "checked: approved, it loads as third-party");
        a.online = true;
        simqvfr::mod_api::write_mod_approval(ini, L"scs", a);
        check(!simqvfr::mod_api::load_checked_mod(path, L"scs", ini, &::ats::kGame, false, true, verdict, why) &&
                  verdict.trust == ModTrust::Refused,
              "checked: unsigned, it never loads online");
        DeleteFileW(ini.c_str());
    }
    // The layer's own path for the game goes through the DLL too.
    GameAdapter& layer = simqvfr::games::adapter_for(&::ats::kGame);
    auto* plugin = dynamic_cast<PluginAdapter*>(&layer);
    check(plugin && module_of(plugin->table().self) == GetModuleHandleW(L"sim-qvfr-scs.dll"),
          "adapter_for(ATS) is the DLL's");
#else
    std::printf("mod_api_test: SIM_QVFR_SCS_AS_MOD off, the SCS DLL isn't built (its load not tested)\n");
#endif
}

namespace {

// A first-party mod DLL (the SCS games', its core shim: mod_api/core_shim.cpp) given older cores' host tables, cut at
// each historical end: from Sim-QVFR 2.0.0's (the oldest minSimQvfr of a first-party mod) on it loads, saying so when the
// table is shorter than its own; an older one it refuses with a line naming both sizes. The forwarders' defaults on
// such a table: mod_api_shim_test.
std::vector<std::string> shimLines;
void shim_log(int32_t, const char* message) { shimLines.emplace_back(message ? message : ""); }

}  // namespace

void scs_dll_binds_older_cores() {
#ifdef SIM_QVFR_SCS_AS_MOD
    const HMODULE dll = GetModuleHandleW(L"sim-qvfr-scs.dll");
    check(dll != nullptr, "the SCS mod DLL is loaded (scs_dll_through_the_loader)");
    const auto entry = dll ? reinterpret_cast<SqvfrModEntry>(GetProcAddress(dll, SQVFR_MOD_ENTRY_NAME)) : nullptr;
    if (!entry)
        return;
    constexpr std::uint32_t oldest = offsetof(SqvfrHost, framegen_wanted) + sizeof(SqvfrHost::framegen_wanted);
    check(oldest == 312, "Sim-QVFR 2.0.0's host table: 312 bytes (tests/sdk_abi1_snapshot_v2.0.1)");
    struct Cut {
        const char* name;
        std::uint32_t size;
    };
#define SQVFR_END(field) static_cast<std::uint32_t>(offsetof(SqvfrHost, field) + sizeof(SqvfrHost::field))
    const Cut cuts[] = {
        {"the first table", SQVFR_END(extension)},
        {"2026-11-27", SQVFR_END(qvfr_off_test)},
        {"2026-11-28", SQVFR_END(fixation_metres)},
        {"2.0.0 to 2.0.3", SQVFR_END(framegen_wanted)},
        {"2026-12-06 multi-view", SQVFR_END(view_rect_in_image)},
        {"2026-12-06 compare", SQVFR_END(compare_regions)},
        {"2026-12-06 compare back", SQVFR_END(save_region)},
        {"2.0.4", SQVFR_END(texture_widened)},
        {"2026-12-12 focus mask mesh", SQVFR_END(focus_mask_mesh)},
        {"2026-12-12 vectors", SQVFR_END(vectors_make)},
        {"2026-12-16 upscaler", SQVFR_END(upscale_stop)},
    };
#undef SQVFR_END
    for (const Cut& c : cuts) {
        auto* host = new SqvfrHost(simqvfr::mod_api::host_table());  // the DLL may keep it: for the process
        host->size = c.size;
        host->gameId = ::ats::kGame.id;
        host->modId = "scs";
        host->log = shim_log;
        shimLines.clear();
        const SqvfrMod* table = entry(host);
        const std::string line = shimLines.empty() ? "" : shimLines[0];
        std::printf("  scs DLL, %s's host table (%u bytes): %s; %s\n", c.name, c.size, table ? "loads" : "refused",
                    line.empty() ? "(no line)" : line.c_str());
        const std::string size = std::to_string(c.size);
        if (c.size < oldest) {
            check(!table && shimLines.size() == 1 &&
                      line == "scs: this core's host table is " + size +
                                  " bytes, shorter than Sim-QVFR 2.0.0's 312: the mod refuses this core",
                  "a pre-2.0.0 host table: the mod refuses it, saying why");
        } else if (c.size < sizeof(SqvfrHost)) {
            check(table && shimLines.size() == 1 &&
                      line == "scs: this core's host table is " + size + " bytes, the mod was built for " +
                                  std::to_string(sizeof(SqvfrHost)) + ": entries beyond it answer their defaults",
                  "an older host table from 2.0.0's on: the mod loads, saying so");
        } else {
            check(table && shimLines.empty(), "its own host table: the mod loads, no line");
        }
    }
    // The DLL bound to a table as the loader gives it again, for the tests after this one.
    auto* host = new SqvfrHost(simqvfr::mod_api::host_table());
    host->gameId = ::ats::kGame.id;
    host->modId = "scs";
    simqvfr::mod_api::mark_first_party(host);
    check(entry(host) != nullptr, "the SCS mod DLL bound to the core's own table again");
#else
    std::printf("mod_api_test: SIM_QVFR_SCS_AS_MOD off, the SCS DLL's older cores not tested\n");
#endif
}

// The SDK's example mod (sdk/examples/hello), built by sdk/cmake/SqvfrMod.cmake: it loads through the loader under its
// id, answers for the game it is asked for, and leaves the game alone.
void sdk_example_loads() {
    std::string why;
    std::wstring path = SQVFR_HELLO_DLL;
    for (wchar_t& c : path)
        if (c == L'/')
            c = L'\\';
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ats::kGame, why, "hello");
    check(a != nullptr, "the SDK's example mod loads");
    if (a) {
        check(!a->has_qvfr() && std::strcmp(a->table().gameId, "ats") == 0,
              "the example answers for ATS and leaves its rendering alone");
        a->instance_created(L"", L"");
    }
    wchar_t folder[MAX_PATH] = {};
    wcscpy_s(folder, path.c_str());
    *wcsrchr(folder, L'\\') = L'\0';
    check(GetFileAttributesW((std::wstring(folder) + L"\\mod.json").c_str()) != INVALID_FILE_ATTRIBUTES &&
              GetFileAttributesW((std::wstring(folder) + L"\\settings.json").c_str()) != INVALID_FILE_ATTRIBUTES,
          "sqvfr_add_mod puts mod.json and settings.json beside the DLL");
}

namespace {

// Assetto Corsa's probe end to end on a WARP device, through the core's real D3D11 hooks: two sessions (OpenComposite
// makes several), frames shaped as the game's (eye A and eye B into one MSAA target with depth at the offered size, each
// followed by an eye-size non-MSAA pass, the 320-byte camera buffer at VS slot 0 rewritten between the eyes), and what
// the probe writes into the log.
void ac_mod_probe_on_warp(simqvfr::mod_api::PluginAdapter& a) {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device for Assetto Corsa's probe");
        return;
    }
    constexpr UINT kW = 64, kH = 48;
    D3D11_TEXTURE2D_DESC td = {kW, kH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {4, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> scene, depth, finalA, finalB;
    ComPtr<ID3D11RenderTargetView> sceneRtv, finalARtv, finalBRtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    bool made = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &scene)) &&
                SUCCEEDED(device->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv));
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    made = made && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &depth)) &&
           SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv));
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    made = made && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &finalA)) &&
           SUCCEEDED(device->CreateRenderTargetView(finalA.Get(), nullptr, &finalARtv)) &&
           SUCCEEDED(device->CreateTexture2D(&td, nullptr, &finalB)) &&
           SUCCEEDED(device->CreateRenderTargetView(finalB.Get(), nullptr, &finalBRtv));
    D3D11_BUFFER_DESC bd = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> camera, other;
    made = made && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &camera)) &&
           SUCCEEDED(device->CreateBuffer(&bd, nullptr, &other));
    check(made, "the probe's WARP targets and camera buffer");
    if (!made)
        return;
    const auto write_camera = [&](float offAxis) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(context->Map(camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        float f[80] = {};
        f[16] = 0.62f;
        f[18] = offAxis;  // the projection's term at +72
        f[21] = 0.78f;
        f[30] = 1;
        f[48] = offAxis * 0.1f;  // the camera's position (+192): the eyes 5 cm apart
        f[56] = kW;
        f[57] = kH;
        std::memcpy(m.pData, f, sizeof(f));
        context->Unmap(camera.Get(), 0);
    };
    const auto eye = [&](float offAxis, ID3D11RenderTargetView* final) {
        write_camera(offAxis);
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);  // the eye's start (the clear rule)
        ID3D11RenderTargetView* rtv = sceneRtv.Get();
        context->OMSetRenderTargets(1, &rtv, dsv.Get());
        ID3D11Buffer* cb = camera.Get();
        context->VSSetConstantBuffers(0, 1, &cb);
        const D3D11_VIEWPORT vp = {0, 0, kW, kH, 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
        context->DrawInstanced(3, 5, 0, 0);
        context->ResolveSubresource(finalA.Get(), 0, scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
        context->OMSetRenderTargets(1, &final, nullptr);
        context->Draw(3, 0);
    };

    const std::wstring logPath = simqvfr::log_file();
    const auto log_size = [&] {
        std::error_code ec;
        const auto n = std::filesystem::file_size(logPath, ec);
        return ec ? std::uintmax_t{0} : n;
    };
    const std::uintmax_t before = log_size();
    const SqvfrHost& h = simqvfr::mod_api::host_table();
    a.views_offered(kW, kH);
    a.d3d11_session(device.Get());
    check(h.d3d11_hooks_installed() == 1, "Assetto Corsa's probe installs the core's D3D11 hooks at the session's device");
    const auto log_has = [&](const char* s) {
        std::ifstream in(logPath, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(before));
        return std::string(std::istreambuf_iterator<char>(in), {}).find(s) != std::string::npos;
    };
    int frame = 0;
    // The cameras come back a few frames after they were copied, once WARP has done the copies (later on a busy PC).
    for (; frame < 8 || (frame < 300 && (frame % 8 != 0 || !log_has("frame 2: cbCamera is"))); ++frame) {
        if (frame == 1) {  // something at VS slot 13 once
            ID3D11Buffer* cb = other.Get();
            context->VSSetConstantBuffers(13, 1, &cb);
            ID3D11Buffer* none = nullptr;
            context->VSSetConstantBuffers(13, 1, &none);
        }
        eye(-0.25f, finalARtv.Get());
        eye(0.25f, finalBRtv.Get());
        context->Flush();
        a.frame_end();
        if (frame >= 8)
            Sleep(1);
    }
    a.session_destroyed();
    check(h.d3d11_hooks_installed() == 0, "the session's end removes the hooks");
    a.d3d11_session(device.Get());  // OpenComposite's next session
    check(h.d3d11_hooks_installed() == 1, "the next session installs them again (no double install refused)");
    for (; frame < 608; ++frame) {  // on to the first summary (every 600 frames)
        eye(-0.25f, finalARtv.Get());
        eye(0.25f, finalBRtv.Get());
        a.frame_end();
    }
    a.session_destroyed();
    check(h.d3d11_hooks_installed() == 0, "and removes them at its end");

    std::string text;
    {
        std::ifstream in(logPath, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(before));
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    const auto has = [&](const char* s) { return text.find(s) != std::string::npos; };
    check(has("ac probe: session 1: observing") && has("ac probe: session 2: observing") &&
              has("ac probe: session 1 ended: hooks removed") && has("ac probe: session 2 ended: hooks removed") &&
              !has("d3d11_hooks_install refused"),
          "the probe's log: each session observed and ended, no install refused");
    check(has("frame 0 described (1 of 3)") && has("frame 2 described (3 of 3)") && !has("described (4 of 3)") &&
              has("3 frames described; from here one summary line every 600 frames"),
          "the probe's log: the first three frames with eyes described, then summaries");
    check(has("2 eyes by the clear rule (clear rule 2 eyes (2 eye-size MSAA depth clears), final rule 2 eyes)") &&
              has("eye A: clear rule: the eye-size MSAA depth was cleared before pass 0, its first scene group pass 0") &&
              has("eye B: clear rule: the eye-size MSAA depth was cleared before pass 2") &&
              has("clear before pass 0: eye-size MSAA depth 64x48 D32_FLOAT x4"),
          "the probe's log: eye A and eye B by the clear rule, the clears in the outline");
    check(has("1 scene group from pass 0 into 64x48 R16G16B16A16_FLOAT x4") && has("2 scene draws") &&
              has("0 side passes between its groups"),
          "the probe's log: each eye's scene groups, draws and side passes");
    check(has("eye A at its first scene draw: VS constant buffers 0:320 1:- 2:-") && has("nothing at VS slot 13") &&
              has("VS constant-buffer slots never bound (0-13): 1 2 3 4 5 6 7 8 9 10 11 12 13; PS: 0 1 2"),
          "the probe's log: the constant-buffer slots at each eye's start and those never bound");
    check(has("64x48 R16G16B16A16_FLOAT x4") && has("depth 64x48 D32_FLOAT x4") && has("plain 1, instanced 1"),
          "the probe's log: the passes' targets and draws by kind");
    check(has("largest instance count 5") && has("distinct vertex shaders 0"), "the probe's log: the multi-view counts");
    check(has("eye A ended in 64x48 R8G8B8A8_UNORM x1") && has("last drawn at pass 1, 1 pass drew into it") &&
              has("the eyes' final targets are two textures"),
          "the probe's log: the final target each eye ended in");
    check(has("cbCamera") && has("written 2 times (Map/Unmap 2, UpdateSubresource 0)"),
          "the probe's log: cbCamera recognised and its writes counted");
    check(has("projection (+64) [0.62 0 -0.25 0]") && has("off-axis (+72) 0.25") && has("screen (+224) 64 48") &&
              has("position (+192) -0.025 0 0 0") && has("positions 0.0500 m apart") &&
              has("cbCamera is the same buffer object for both eyes; eyes A and B: projections differ only in the "
                  "off-axis term (+72): -0.25 / 0.25"),
          "the probe's log: each eye's camera read back from a GPU copy, the eyes differing only off-axis");
    check(has("VS constant-buffer slot 13"), "the probe's log: a buffer at VS slot 13 noticed");
    check(has("summary frame 600: 2 eyes by the clear rule, scene draws A 2 (1 group), B 2 (1 group); 4 passes 6 draws; "
              "cbCamera writes 2 (Map 2, UpdateSubresource 0); VS slot 13 binds so far 1; ") &&
              !has("summary frame 0"),
          "the probe's log: a summary line every 600 frames after the described ones, in a later session too");
}

}  // namespace

// Assetto Corsa's mod (src/games/ac), Sim-QVFR's own but built with the SDK alone: it loads through the loader under its
// first-party id, answers for AC only, gives it QVFR's W0 (separate views, the D3D11 compositor; tests/ac_w0_warp_test.cpp
// draws it), observes D3D11, runs its log-only probe when ac_probe=1 (off by default), and has its mod.json and
// settings.json beside it. instance_created isn't called here: it would install the multi-view shader service, which
// hooks device creation for the rest of this test's process.
void ac_mod_loads() {
    check(simqvfr::mod_api::first_party_mod(L"ac"), "\"ac\" is one of Sim-QVFR's own mod ids");
    std::string why;
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& c : path)
        if (c == L'/')
            c = L'\\';
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, "Assetto Corsa's mod loads");
    if (a) {
        check(a->has_qvfr() && std::strcmp(a->table().gameId, "ac") == 0 && a->qvfr_separate_views() &&
                  !a->qvfr_composable() && a->qvfr_compose_d3d11(),
              "it answers for Assetto Corsa: QVFR on separate views, composed by the D3D11 compositor");
        check(a->observes_d3d11(), "it asks for the game's D3D11 device");
        // The probe on for its check ([mod_ac] ac_probe=1 in the launch's ini, read at the session's start).
        wchar_t before[MAX_PATH] = {};
        const DWORD had = GetEnvironmentVariableW(L"SIM_QVFR_INI", before, MAX_PATH);
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring probeIni = std::wstring(temp) + L"simqvfr-ac-probe-test.ini";
        DeleteFileW(probeIni.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_probe", L"1", probeIni.c_str());
        SetEnvironmentVariableW(L"SIM_QVFR_INI", probeIni.c_str());
        ac_mod_probe_on_warp(*a);
        SetEnvironmentVariableW(L"SIM_QVFR_INI", had && had < MAX_PATH ? before : nullptr);
        DeleteFileW(probeIni.c_str());
    }
    std::string otherWhy;
    check(!simqvfr::mod_api::load_mod_dll(path, &::ats::kGame, otherWhy, "ac"), "asked for another game, it refuses");
    const std::wstring folder = path.substr(0, path.find_last_of(L'\\'));
    const auto read_text = [](const std::wstring& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string manifest = read_text(folder + L"\\mod.json");
    check(manifest.find("\"id\": \"ac\"") != std::string::npos && manifest.find("\"games\": [{ \"id\": \"ac\", \"features\": { \"upscaler\": true } }]") != std::string::npos &&
              manifest.find("\"dll\": \"sim-qvfr-ac.dll\"") != std::string::npos,
          "its mod.json beside it: id ac, its DLL, the game ac");
    // 0.9.0: the player's page alone (the focus box's switch); the stage switches, the probe and the checks are ini-only.
    const std::string acSettings = read_text(folder + L"\\settings.json");
    check(acSettings.find("\"ac_w3_follow\"") != std::string::npos,
          "its settings.json beside it, with the player's switch (ac_w3_follow)");
    check(acSettings.find("\"ac_probe") == std::string::npos && acSettings.find("\"ac_widen") == std::string::npos &&
              acSettings.find("\"ac_w4\"") == std::string::npos && acSettings.find("\"ac_save\"") == std::string::npos &&
              acSettings.find("\"ac_checks\"") == std::string::npos && acSettings.find("\"ac_cut") == std::string::npos,
          "and no developer switch on it (the stages, the probe, the saves, the checks: ini-only)");
}

// A game a community mod adds (games/game.h mod games): listed after Sim-QVFR's own, found by id and exe, tied to its
// mod; a mod can't take a game Sim-QVFR has, nor give an exe with a folder.
void mod_adds_a_game() {
    namespace games = simqvfr::games;
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring mods = std::wstring(temp) + L"sqvfr-mod-games-test";
    const std::wstring folder = mods + L"\\newgame";
    CreateDirectoryW(mods.c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::string manifest =
        R"({"id":"newgame","dll":"sim-qvfr-newgame.dll","source":"https://github.com/someone/demo","license":"MIT","games":[
        {"id":"spacesim","name":"Space Sim","short":"SPC","exe":"SpaceSim.exe","steamFolder":"Space Sim","steamAppId":"123456",
         "launchArgs":"-openxr","features":{"liveResolution":true,"helmet":true,"carLighting":true,"nativeQuadViews":true},"image":"separateViews",
         "antiCheat":["EasyAntiCheat.exe"],"antiCheatStart":"start_protected_game.exe","accent":"#12ab34","icon":"space.png",
         "launchExe":"SpaceStart.exe","openvr":{"dll":"x64\\openvr_api.dll","provide":"opencomposite"}},
        {"id":"ats"},
        {"id":"lmu2","exe":"Le Mans Ultimate.exe"},
        {"id":"evil","exe":"..\\x.exe"},
        {"id":"eac","exe":"EasyAntiCheat_EOS.exe"},
        {"id":"selfstart","exe":"Self.exe","antiCheat":["EasyAntiCheat.exe"],"antiCheatStart":"self.EXE","launchExe":"SELF.exe",
         "openvr":{"dll":"bin\\openvr_api.dll","provide":"openvr_api.dll","accept":[{"contains":"self_proxy_mode"},
                   {"contains":"short"},"self_proxy_text",{"contains":"tab\there_text"},{"sha256":"00"},
                   {"contains":"second_one"},
                   {"contains":"third_one"},{"contains":"fourth_one"},{"contains":"fifth_one"}]}},
        {"id":"farm","exe":"Farm.exe","steamFolder":"C:\\Windows","steamAppId":"12ab","features":{"upscaler":true},
         "openvr":{"dll":"..\\openvr_api.dll","provide":"..\\x.dll"},"accent":"green","icon":"..\\x.png",
         "antiCheatStart":"start_protected_game.exe"}]})";
    HANDLE f = CreateFileW((folder + L"\\mod.json").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written = 0;
    WriteFile(f, manifest.data(), static_cast<DWORD>(manifest.size()), &written, nullptr);
    CloseHandle(f);
    f = CreateFileW((folder + L"\\space.png").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    WriteFile(f, "png", 3, &written, nullptr);
    CloseHandle(f);

    std::size_t before = 0;
    games::all_games(before);
    check(games::add_mod_games_from(mods) == 3,
          "a mod adds its new games (not one Sim-QVFR has, nor a bad exe, nor an anti-cheat's exe)");
    check(games::add_mod_games_from(mods) == 0, "read again, nothing is added twice");
    std::size_t after = 0;
    const games::GameInfo* const* all = games::all_games(after);
    check(after == before + 3 && std::strcmp(all[before]->id, "spacesim") == 0, "listed after Sim-QVFR's own games");
    check(!games::game_by_id("eac"), "an anti-cheat's exe is never a mod's game");
    const games::GameInfo* self = games::game_by_id("selfstart");
    check(self && !self->antiCheatStart, "a bootstrapper that is the game's own exe is dropped");
    const games::GameInfo* g = games::game_for_exe(L"spacesim.EXE");
    check(g && g == games::game_by_id("spacesim") && std::wcscmp(g->name, L"Space Sim") == 0 &&
              std::wcscmp(g->steamAppId, L"123456") == 0 && g->features.liveResolution && g->features.helmet &&
              !g->features.carLighting && g->qvfrImage == games::QvfrImage::SeparateViews && g->anyBuild &&
              g->antiCheat && std::wcscmp(g->antiCheat[0], L"EasyAntiCheat.exe") == 0 && !g->antiCheat[1],
          "the game's entry as mod.json gives it (a feature of one game's own code isn't offered)");
    check(g && g->antiCheatStart && std::wcscmp(g->antiCheatStart, L"start_protected_game.exe") == 0,
          "its anti-cheat's bootstrapper (antiCheatStart), for Run with anti-cheat");
    const games::ModGame* m = games::mod_game(g);
    check(m && m->modId == L"newgame" && m->dll == L"sim-qvfr-newgame.dll", "the game is tied to its mod");
    check(m && m->hasAccent && m->accent == 0x12ab34 && m->icon == folder + L"\\space.png",
          "its accent and icon as mod.json gives them");
    check(!games::mod_game(&::ats::kGame) && games::game_for_exe(L"amtrucks.exe") == &::ats::kGame,
          "Sim-QVFR's own games stay its own");
    const games::GameInfo* farm = games::game_by_id("farm");
    check(farm && std::wcslen(farm->steamFolder) == 0 && std::wcslen(farm->steamAppId) == 0,
          "an absolute folder or an app id that isn't a number is dropped");
    const games::ModGame* fm = games::mod_game(farm);
    check(fm && !fm->hasAccent && fm->icon.empty(), "an accent that isn't #rrggbb, an icon outside the mod's folder: dropped");
    check(farm && !farm->antiCheatStart, "a bootstrapper without anti-cheat processes to watch is dropped");
    check(farm && farm->features.upscalerService && !farm->features.sideLoadedDlss && g &&
              !g->features.upscalerService && !::lmu::kGame.features.upscalerService &&
              !::ats::kGame.features.upscalerService,
          "features.upscaler: the game uses the upscaler service; a mod.json without it, and Sim-QVFR's own games, "
          "don't");
    check(g && g->launchExe && std::wcscmp(g->launchExe, L"SpaceStart.exe") == 0,
          "launchExe: the program the launcher starts in the exe's place");
    check(self && !self->launchExe && farm && !farm->launchExe && !::ats::kGame.launchExe,
          "launchExe: none, or the exe itself, starts the exe");
    check(g && g->openComposite && std::wcscmp(g->openComposite, L"x64\\openvr_api.dll") == 0 && m &&
              m->openvrDll == L"x64\\openvr_api.dll" && m->openvrProvide.empty(),
          "openvr: the game's openvr_api.dll, OpenComposite to go there (checked as ACC's)");
    const games::ModGame* sm = games::mod_game(self);
    check(sm && sm->openvrDll == L"bin\\openvr_api.dll" && sm->openvrProvide == folder + L"\\openvr_api.dll",
          "openvr: the mod's own file to go there, in its folder");
    const std::vector<std::string> accepted = {"self_proxy_mode", "second_one", "third_one", "fourth_one"};
    check(sm && sm->openvrAccept == accepted && m && m->openvrAccept.empty(),
          "openvr: accept's texts (8 to 64 printable characters, up to 4); a short, non-object or other entry dropped");
    check(farm && !farm->openComposite && fm && fm->openvrDll.empty(), "openvr: a path out of the folders is dropped");

    DeleteFileW((folder + L"\\mod.json").c_str());
    DeleteFileW((folder + L"\\space.png").c_str());
    RemoveDirectoryW(folder.c_str());
    RemoveDirectoryW(mods.c_str());
}

// A mod reads its own settings ([mod_<id>] of the ini SIM_QVFR_INI names) through its copy of the host table, and
// only its own: the section comes from the table's modId, never from the mod.
void mod_reads_its_settings() {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring ini = std::wstring(temp) + L"sqvfr-mod-settings-test.ini";
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"sharp", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"look", L"warm", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"gain", L"0.35", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"bad", L"loud", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"count", L"12", ini.c_str());
    WritePrivateProfileStringW(L"mod_cool", L"neg", L"-2.5", ini.c_str());
    WritePrivateProfileStringW(L"mods", L"cool_sha256", L"abc", ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());

    SqvfrHost host = simqvfr::mod_api::host_table();
    check(host.mod_setting && host.modId && *host.modId == '\0', "the shared host table names no mod");
    host.modId = "cool";
    char out[32] = {};
    check(host.mod_setting(&host, "sharp", out, sizeof(out)) == 1 && std::strcmp(out, "1") == 0, "a mod reads its toggle");
    check(sqvfr::setting_on(&host, "sharp", false) && sqvfr::setting_choice(&host, "look", "cool") == "warm",
          "mod.hpp's helpers read the toggle and the choice");
    check(!sqvfr::setting_on(&host, "missing", false) && sqvfr::setting_choice(&host, "missing", "def") == "def",
          "a setting not set gives the mod's default");
    check(sqvfr::setting_float(&host, "gain", 1.0) == 0.35 && sqvfr::setting_float(&host, "missing", 1.5) == 1.5 &&
              sqvfr::setting_float(&host, "bad", 2.0) == 2.0,
          "mod.hpp's setting_float reads a slider, its default when unset or not a number");
    check(sqvfr::setting_int(&host, "count", 0) == 12 && sqvfr::setting_int(&host, "gain", 7) == 0 &&
              sqvfr::setting_int(&host, "neg", 0) == -3 && sqvfr::setting_int(&host, "bad", 5) == 5 &&
              sqvfr::setting_int(&host, "missing", 9) == 9,
          "mod.hpp's setting_int reads a number, rounded; its default when unset or not a number");
    check(host.mod_setting(&host, "cool_sha256", out, sizeof(out)) == -1, "a mod can't read the approvals");
    check(host.mod_setting(&host, "../x", out, sizeof(out)) == -1, "a key that isn't a setting name is refused");
    check(host.mod_setting(&host, "look", out, 3) == -1, "a buffer too small is refused");
    host.modId = "other";
    check(host.mod_setting(&host, "sharp", out, sizeof(out)) == -1, "another mod doesn't see them");
    host.modId = "";
    check(host.mod_setting(&host, "sharp", out, sizeof(out)) == -1, "a mod loaded without an id has no settings");
    SqvfrHost old = host;
    old.size = static_cast<uint32_t>(offsetof(SqvfrHost, modId));
    old.modId = "cool";
    check(!sqvfr::setting_on(&old, "sharp", false), "an older core without the service: the default");

    SetEnvironmentVariableW(L"SIM_QVFR_INI", nullptr);
    DeleteFileW(ini.c_str());
}

}  // namespace mod_api_test_impl
