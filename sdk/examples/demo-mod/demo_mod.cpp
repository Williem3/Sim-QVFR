// The SDK's demo mod: QVFR at a fixed size for the demo game (examples/demo-game), the ladder's third rung (AGENTS.md
// section 4) on a game whose every line is open. Copy it as the start of a mod for a D3D11 game that renders each eye
// in a pass of its own.
//
// How it works, at the API level only (AGENTS.md section 2: no game code or memory touched):
//   1. The mod asks for QVFR in eye columns (qvfr_eye_columns): Sim-QVFR offers the game a taller eye image, the two
//      outer (periphery) views side by side along its top, the two focus views under them.
//   2. Through the core's D3D11 context hooks it filters the game's RSSetViewports: an eye pass's viewport (the eye's
//      half of the target) becomes that eye's outer view's rect, so the game draws its eye there, at the periphery's
//      size.
//   3. Every draw of an eye pass is drawn a second time into the focus view's rect, with a "zoomed" viewport: as large
//      as the eye's view would be at the focus view's density, placed so the focus box's part of the eye lands on the
//      focus rect, and a scissor to that rect. Same shaders, same constants, same camera: only the viewport differs,
//      so nothing of the game needs reading.
//   4. The mod records no frames (qvfr_take_frame false): Sim-QVFR then composes each eye with a focus box of the
//      configured size in the middle of the eye's field of view, which is exactly the part step 3 draws.
// What it recognises the game by (its fingerprint): the pass pattern (one viewport per eye pass, each eye's half of
// the target) and, when kKnownBuilds lists any, the exe's SHA-256. Never an address.
#include <windows.h>
#include <bcrypt.h>
#include <d3d11_1.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "mod.hpp"

namespace {

// The builds this mod was made for, by the exe's SHA-256 (lowercase hex). Empty: any build that passes the pass check.
// A real mod lists the game's builds it has checked, and runs on others only by its pass check.
constexpr const char* kKnownBuilds[] = {""};

// ---- Settings (settings.json): one toggle, one choice, one slider ----
struct Settings {
    bool qvfr = true;               // "qvfr": QVFR on
    bool drawFocus = true;          // "focus_views": "drawn" or "marked" (drawn), or "empty" (left blank: shows the seam)
    bool markFocus = true;          // ... "marked": a magenta frame round each focus view, to see it in the headset
    double logEvery = 10;           // "log_every": seconds between the mod's counts in the log (0: never)
};
constexpr int kMarkPixels = 6;      // the frame's width

class DemoMod final : public sqvfr::Mod {
public:
    explicit DemoMod(const SqvfrHost* host) : host_(host) {
        s_.qvfr = sqvfr::setting_on(host, "qvfr", true);
        const std::string focusViews = sqvfr::setting_choice(host, "focus_views", "marked");
        s_.drawFocus = focusViews != "empty";
        s_.markFocus = focusViews == "marked";
        s_.logEvery = sqvfr::setting_float(host, "log_every", 10);
    }

    // ---- What the mod tells the core ----
    int32_t has_qvfr() override { return s_.qvfr ? 1 : 0; }
    int32_t qvfr_eye_columns() override { return 1; }    // outer views over focus views, as step 1 says
    // Who composes the four views into the two eyes: not the D3D12 compositor (qvfr_composable, for D3D12 games), but
    // Sim-QVFR's D3D11 one. Both answers are needed for a D3D11 game: with qvfr_composable left at its default (yes)
    // nothing composes a D3D11 game, and the headset shows the views uncomposed.
    int32_t qvfr_composable() override { return 0; }
    int32_t qvfr_compose_d3d11() override { return 1; }
    int32_t observes_d3d11() override { return 1; }      // d3d11_session: the game's device
    int32_t wants_gaze() override { return 0; }          // a fixed box (eye tracking is a later rung)
    int32_t qvfr_live_resolution() override { return 0; }

    bool qvfr_start(const SqvfrQvfrStart& start) override {
        layout_ = *start.layout;
        focusX_ = start.focusFraction;
        focusY_ = start.focusFractionY > 0 ? start.focusFractionY : start.focusFraction;
        log("demo mod: QVFR at a fixed size, focus box %.0f%% x %.0f%% of the eye", 100 * focusX_, 100 * focusY_);
        return true;
    }
    void qvfr_set_live(double focusFraction, double focusFractionY, double, bool) override {
        focusX_ = focusFraction;  // the box's size, changed live (the headset menu)
        focusY_ = focusFractionY > 0 ? focusFractionY : focusFraction;
    }
    void views_offered(uint32_t width, uint32_t height) override {
        eyeW_ = static_cast<int>(width);  // the eye image Sim-QVFR offered (eye columns: taller than the headset's)
        eyeH_ = static_cast<int>(height);
        log("demo mod: Sim-QVFR offers each eye %d x %d; outer view %d x %d at (%d, %d), focus view %d x %d at (%d, %d)",
            eyeW_, eyeH_, view_rect(0).width, view_rect(0).height, view_rect(0).left, view_rect(0).top, view_rect(2).width,
            view_rect(2).height, view_rect(2).left, view_rect(2).top);
    }
    void qvfr_note_views(const SqvfrView* views, uint32_t count) override {
        for (uint32_t e = 0; e < 2 && e < count && views; ++e)  // each eye's FOV, as the game renders with it
            for (int i = 0; i < 4; ++i)
                tan_[e][i] = static_cast<float>(std::tan(views[e].fov[i]));
    }
    void qvfr_target_sizes(int32_t (&render)[2], int32_t (&output)[2]) override {
        render[0] = output[0] = 2 * eyeW_;
        render[1] = output[1] = eyeH_;
    }

    void instance_created(const wchar_t*, const wchar_t*) override {
        const std::string sha = exe_sha256();
        bool known = kKnownBuilds[0][0] == '\0';
        for (const char* b : kKnownBuilds)
            known |= sha == b;
        log("demo mod: game exe %s (%s)", sha.c_str(), known ? "a build this mod knows" : "a build this mod doesn't know");
        if (!known)
            s_.qvfr = false;  // an unknown build: leave the game as it is
    }

    void d3d11_session(void* device) override {
        if (!s_.qvfr || hooked_)
            return;
        auto* d = static_cast<ID3D11Device*>(device);
        ID3D11DeviceContext* context = nullptr;
        d->GetImmediateContext(&context);
        SqvfrD3D11Observers o = sqvfr::sized<SqvfrD3D11Observers>();  // starts with its size (mod_api.h)
        o.viewports = &DemoMod::on_viewports;
        o.draw_replace = &DemoMod::on_draw_replace;
        const uint32_t wanted = (1u << SQVFR_D3D11_RS_SET_VIEWPORTS) | (1u << SQVFR_D3D11_DRAW_INDEXED) |
                                (1u << SQVFR_D3D11_DRAW) | (1u << SQVFR_D3D11_DRAW_INDEXED_INSTANCED) |
                                (1u << SQVFR_D3D11_DRAW_INSTANCED);
        hooked_ = host_->d3d11_hooks_install && host_->d3d11_hooks_install(context, wanted, &o) != 0;
        log("demo mod: D3D11 hooks %s", hooked_ ? "on" : "unavailable: the game runs without QVFR");
        if (context)
            context->Release();
    }

    void frame_end() override {
        if (!hooked_)
            return;
        host_->d3d11_hooks_rescan();  // the game's context functions hooked again if it swapped any
        ++frames_;
        if (!recognised_ && frames_ == 60)
            log("demo mod: no eye pass seen in 60 frames: not the pass pattern this mod knows; nothing drawn");
        const ULONGLONG now = GetTickCount64();
        if (s_.logEvery > 0 && now - lastLog_ >= static_cast<ULONGLONG>(s_.logEvery * 1000)) {
            lastLog_ = now;
            log("demo mod: %llu frames, %llu focus draws so far", frames_, focusDraws_);
        }
    }
    void session_destroyed() override {
        if (hooked_)
            host_->d3d11_hooks_uninstall();
        hooked_ = false;
    }

private:
    // A view's rect in the target, eye columns, the launch layout (Sim-QVFR's views4_rect_eye_columns).
    struct Rect {
        int left = 0, top = 0, width = 0, height = 0;
    };
    Rect view_rect(int view) const {
        const int targetW = 2 * eyeW_, targetH = eyeH_, half = targetW / 2;
        const double outerW = layout_.outer * layout_.cropWidth, outerH = layout_.outer * layout_.cropHeight;
        const double column = outerW > layout_.focus ? outerW : layout_.focus;
        const double share = (view < 2 ? outerW : layout_.focus) / column;
        const int outerRows = static_cast<int>(std::floor(outerH / (outerH + layout_.focusHeight) * targetH + 1e-6));
        Rect r;
        r.width = static_cast<int>(std::floor(share * half + 1e-6));
        r.left = (view & 1) * r.width;
        r.top = view < 2 ? 0 : outerRows;
        r.height = view < 2 ? outerRows : targetH - outerRows;
        return r;
    }

    // RSSetViewports: an eye pass's viewport (one, the eye's half of the target) becomes its outer view's rect.
    static int32_t on_viewports(void*, uint32_t count, const void* in, void* out) {
        DemoMod& m = *self;
        const auto* vp = static_cast<const D3D11_VIEWPORT*>(in);
        m.eye_ = -1;
        if (count != 1 || m.eyeW_ <= 0 || std::fabs(vp->Width - m.eyeW_) > 0.5f || std::fabs(vp->Height - m.eyeH_) > 0.5f) {
            if (m.misses_ < 5) {  // why a viewport isn't an eye pass, the first few times
                ++m.misses_;
                m.log("demo mod: not an eye pass: %u viewport(s), the first %.0f x %.0f at (%.0f, %.0f); an eye pass is one "
                      "viewport of %d x %d",
                      count, count ? vp->Width : 0.f, count ? vp->Height : 0.f, count ? vp->TopLeftX : 0.f,
                      count ? vp->TopLeftY : 0.f, m.eyeW_, m.eyeH_);
            }
            return 0;  // not an eye pass: as the game set it
        }
        const int eye = vp->TopLeftX < m.eyeW_ / 2.f ? 0 : 1;
        m.marked_ = false;  // this pass's focus view not framed yet
        if (!m.recognised_) {
            m.recognised_ = true;
            m.log("demo mod: eye passes recognised (one viewport per eye, each eye's half): QVFR drawing");
        }
        const Rect r = m.view_rect(eye);
        auto* o = static_cast<D3D11_VIEWPORT*>(out);
        *o = {static_cast<float>(r.left), static_cast<float>(r.top), static_cast<float>(r.width), static_cast<float>(r.height),
              vp->MinDepth, vp->MaxDepth};
        m.eye_ = eye;
        m.outer_ = *o;
        return 1;
    }

    // Every draw of an eye pass: the game's draw (into the outer view), then the same draw into the focus view.
    static int32_t on_draw_replace(void* context, int32_t entry, const SqvfrDrawCall* call) {
        DemoMod& m = *self;
        if (m.eye_ < 0)
            return 0;  // not in an eye pass: the game's draw goes on as it is
        auto* c = static_cast<ID3D11DeviceContext*>(context);
        draw(c, entry, *call);
        if (!m.s_.drawFocus)
            return 1;
        // The focus view's rect, and the viewport that puts the focus box's part of the eye on it: the eye's NDC of the
        // box's edges (tangents -hw..hw and -hh..hh about the view's axis), stretched over the rect.
        const Rect f = m.view_rect(m.eye_ + 2);
        const float* t = m.tan_[m.eye_];  // left, right, up, down
        const float hw = (t[1] - t[0]) * static_cast<float>(m.focusX_) / 2, hh = (t[2] - t[3]) * static_cast<float>(m.focusY_) / 2;
        const float x0 = (2 * -hw - (t[1] + t[0])) / (t[1] - t[0]), x1 = (2 * hw - (t[1] + t[0])) / (t[1] - t[0]);
        const float y0 = (2 * hh - (t[2] + t[3])) / (t[2] - t[3]), y1 = (2 * -hh - (t[2] + t[3])) / (t[2] - t[3]);
        D3D11_VIEWPORT zoom = m.outer_;
        zoom.Width = f.width * 2 / (x1 - x0);
        zoom.TopLeftX = f.left - (x0 + 1) / 2 * zoom.Width;
        zoom.Height = f.height * 2 / (y0 - y1);
        zoom.TopLeftY = f.top - (1 - y0) / 2 * zoom.Height;
        // "marked": a frame round the focus view, drawn once per eye pass, and the scene kept inside it (the scissor).
        const int inset = m.s_.markFocus ? kMarkPixels : 0;
        if (m.s_.markFocus && !m.marked_) {
            m.marked_ = true;
            mark(c, f);
        }
        const D3D11_RECT scissor = {f.left + inset, f.top + inset, f.left + f.width - inset, f.top + f.height - inset};
        // The game's rasterizer state, with the scissor on (made once per state the game uses).
        ID3D11RasterizerState* gameState = nullptr;
        c->RSGetState(&gameState);
        ID3D11RasterizerState* scissored = m.scissored(c, gameState);
        c->RSSetViewports(1, &zoom);
        c->RSSetScissorRects(1, &scissor);
        c->RSSetState(scissored);
        draw(c, entry, *call);
        c->RSSetState(gameState);
        c->RSSetViewports(1, &m.outer_);
        if (gameState)
            gameState->Release();
        ++m.focusDraws_;
        return 1;  // drawn in the game's place
    }

    // The focus view's frame: its four edges cleared magenta (ID3D11DeviceContext1::ClearView, on the bound target).
    static void mark(ID3D11DeviceContext* c, const Rect& f) {
        ID3D11DeviceContext1* c1 = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        c->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv && SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1)))) {
            const float magenta[4] = {1, 0, 1, 1};
            const LONG k = kMarkPixels;
            const D3D11_RECT edges[4] = {{f.left, f.top, f.left + f.width, f.top + k},
                                         {f.left, f.top + f.height - k, f.left + f.width, f.top + f.height},
                                         {f.left, f.top, f.left + k, f.top + f.height},
                                         {f.left + f.width - k, f.top, f.left + f.width, f.top + f.height}};
            c1->ClearView(rtv, magenta, edges, 4);
            c1->Release();
        }
        if (rtv)
            rtv->Release();
    }

    static void draw(ID3D11DeviceContext* c, int32_t entry, const SqvfrDrawCall& d) {
        switch (entry) {
            case SQVFR_D3D11_DRAW_INDEXED: c->DrawIndexed(d.count, d.start, d.baseVertex); break;
            case SQVFR_D3D11_DRAW: c->Draw(d.count, d.start); break;
            case SQVFR_D3D11_DRAW_INDEXED_INSTANCED:
                c->DrawIndexedInstanced(d.count, d.instances, d.start, d.baseVertex, d.startInstance);
                break;
            case SQVFR_D3D11_DRAW_INSTANCED: c->DrawInstanced(d.count, d.instances, d.start, d.startInstance); break;
            default: break;
        }
    }

    ID3D11RasterizerState* scissored(ID3D11DeviceContext* c, ID3D11RasterizerState* game) {
        if (game == lastGame_ && lastScissored_)
            return lastScissored_;
        D3D11_RASTERIZER_DESC desc = {D3D11_FILL_SOLID, D3D11_CULL_BACK};
        desc.DepthClipEnable = TRUE;
        if (game)
            game->GetDesc(&desc);
        desc.ScissorEnable = TRUE;
        ID3D11Device* device = nullptr;
        c->GetDevice(&device);
        if (lastScissored_)
            lastScissored_->Release();
        lastScissored_ = nullptr;
        device->CreateRasterizerState(&desc, &lastScissored_);
        device->Release();
        lastGame_ = game;
        return lastScissored_;
    }

    std::string exe_sha256() const {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return "?";
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        unsigned char digest[32] = {};
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
            BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            unsigned char buffer[1 << 16];
            DWORD read = 0;
            while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0)
                BCryptHashData(hash, buffer, read, 0);
            BCryptFinishHash(hash, digest, sizeof(digest), 0);
        }
        if (hash)
            BCryptDestroyHash(hash);
        if (alg)
            BCryptCloseAlgorithmProvider(alg, 0);
        CloseHandle(file);
        char hex[65] = {};
        for (int i = 0; i < 32; ++i)
            std::snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        return hex;
    }

    template <class... A> void log(const char* format, A... args) const {
        char line[256];
        std::snprintf(line, sizeof(line), format, args...);
        host_->log(SQVFR_LOG_INFO, line);
    }

public:
    static DemoMod* self;  // the observers are plain functions: they find the mod here

private:
    const SqvfrHost* host_;
    Settings s_;
    SqvfrLayout layout_ = {};
    double focusX_ = 0.35, focusY_ = 0.35;
    int eyeW_ = 0, eyeH_ = 0;
    float tan_[2][4] = {{-1, 1, 1, -1}, {-1, 1, 1, -1}};
    bool hooked_ = false, recognised_ = false;
    int eye_ = -1;              // the eye pass being drawn, -1: none
    bool marked_ = false;       // its focus view framed ("marked")
    int misses_ = 0;            // viewports logged as not an eye pass
    D3D11_VIEWPORT outer_ = {}; // its outer view's viewport
    ID3D11RasterizerState* lastGame_ = nullptr;
    ID3D11RasterizerState* lastScissored_ = nullptr;
    unsigned long long frames_ = 0, focusDraws_ = 0;
    ULONGLONG lastLog_ = 0;
};

DemoMod* DemoMod::self = nullptr;

}  // namespace

extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
    // The core this mod was built for, and the game it adds (mod.json's "games"): anything else, no table.
    if (!host || host->abi != SQVFR_ABI_VERSION || !host->gameId || std::strcmp(host->gameId, "sqvfr-demo") != 0)
        return nullptr;
    static DemoMod mod(host);
    DemoMod::self = &mod;
    static const SqvfrMod table = sqvfr::mod_table(mod, "sqvfr-demo");
    return &table;
}
