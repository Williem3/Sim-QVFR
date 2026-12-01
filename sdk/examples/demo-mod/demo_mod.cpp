// The SDK's demo mod: QVFR at a fixed size for the demo game (examples/demo-game), the ladder's third rung (AGENTS.md
// section 4) on a game whose every line is open. Copy it as the start of a mod for a D3D11 game that renders each eye
// in a pass of its own.
//
// How it works, at the API level only (AGENTS.md section 2: no game code or memory touched):
//   1. The mod asks for QVFR in eye columns (qvfr_eye_columns): Sim-QVFR offers the game a taller eye image, the two
//      outer (periphery) views side by side along its top, the two focus views under them.
//   2. Through the core's D3D11 context hooks it filters the game's RSSetViewports: an eye pass's viewport (the eye's
//      half of the target) becomes that eye's outer view's rect, so the game draws its eye there, at the periphery's
//      size. Where each view goes, the core says (host->view_rect): the mod does none of the layout's maths.
//   3. Every draw of an eye pass is drawn a second time into the focus view's rect, with a "zoomed" viewport: as large
//      as the eye's view would be at the focus view's density, placed so the focus box's part of the eye lands on the
//      focus rect, and a scissor to that rect. Same shaders, same constants, same camera: only the viewport differs,
//      so nothing of the game needs reading.
//   4. The mod records no frames (qvfr_take_frame false): Sim-QVFR then composes each eye with a focus box of the
//      configured size in the middle of the eye's field of view, which is exactly the part step 3 draws.
// What it recognises the game by (its fingerprint): the pass pattern (one viewport per eye pass, each eye's half of
// the target) and, when kKnownBuilds lists any, the exe's SHA-256. Never an address.
//
// What carries over to a real game, and what doesn't (AGENTS.md section 2, "What the demo covers"): the demo game
// draws each eye in one forward pass with no post-processing and no shadow passes, so a viewport the eye's size is
// always an eye pass. A real game has other passes that size: tell its scene pass by what it binds (targets,
// formats, depth). Drawing every draw twice (step 3) doubles the game's draw calls; multi-view (multi_view_shaders_*,
// nvapi_*) draws both views in one. A game that sets its own scissor rects needs the scissors observer too.
#include <windows.h>
#include <bcrypt.h>
#include <d3d11_1.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "mod.hpp"
#include "mod_status.hpp"

namespace {

// The builds this mod was made for, by the exe's SHA-256 (lowercase hex). Empty: any build that passes the pass check.
// A real mod lists the game's builds it has checked, and runs on others only by its pass check.
constexpr const char* kKnownBuilds[] = {""};

// ---- Settings (settings.json: every type the Mod settings card has; the "look" preset sets focus_views and
// frame_width, so it needs no code) ----
struct Settings {
    bool qvfr = true;               // "qvfr": QVFR on
    bool drawFocus = true;          // "focus_views": "drawn" or "marked" (drawn), or "empty" (left blank: shows the seam)
    bool markFocus = true;          // ... "marked": a magenta frame round each focus view, to see it in the headset
    int markPixels = 6;             // "frame_width": the frame's width (a number, shown only while "marked")
    double logEvery = 10;           // "log_every": seconds between the mod's counts in the log (0: never)
};

// The card's live line ("text" with "status": true, key "counts"): mod_status.hpp writes status.json beside the DLL.
sqvfr::Status status;

class DemoMod final : public sqvfr::Mod {
public:
    explicit DemoMod(const SqvfrHost* host) : host_(host) {
        s_.qvfr = sqvfr::setting_on(host, "qvfr", true);
        const std::string focusViews = sqvfr::setting_choice(host, "focus_views", "marked");
        s_.drawFocus = focusViews != "empty";
        s_.markFocus = focusViews == "marked";
        s_.logEvery = sqvfr::setting_float(host, "log_every", 10);
        s_.markPixels = static_cast<int>(sqvfr::setting_int(host, "frame_width", 6));
        if (s_.markPixels < 1 || s_.markPixels > 32)
            s_.markPixels = 6;
        status.set("counts", s_.qvfr ? "Starting: waiting for the game's first eye pass" : "QVFR off (the Quad views switch)");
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
        focusX_ = start.focusFraction;
        focusY_ = start.focusFractionY > 0 ? start.focusFractionY : start.focusFraction;
        log("demo mod: QVFR at a fixed size, focus box %.0f%% x %.0f%% of the eye", 100 * focusX_.load(),
            100 * focusY_.load());
        return true;
    }
    // Called at the end of xrEndFrame, and qvfr_note_views at xrLocateViews: in many games another thread than the one
    // drawing (the observers below). So what they hand over is atomic (AGENTS.md section 6, "Threads").
    void qvfr_set_live(double focusFraction, double focusFractionY, double, bool) override {
        focusX_ = focusFraction;  // the box's size, changed live (the headset menu)
        focusY_ = focusFractionY > 0 ? focusFractionY : focusFraction;
    }
    void views_offered(uint32_t width, uint32_t height) override {
        eyeW_ = static_cast<int>(width);  // the eye image Sim-QVFR offered (eye columns: taller than the headset's)
        eyeH_ = static_cast<int>(height);
        // The game draws both eyes into one target twice that wide: where the four views go in it, from the core.
        bool all = true;
        for (int v = 0; v < 4; ++v)
            all = sqvfr::view_rect(host_, v, 2 * width, height, rects_[v]) && all;
        log("demo mod: Sim-QVFR offers each eye %d x %d; outer view %d x %d at (%d, %d), focus view %d x %d at (%d, %d)%s",
            eyeW_, eyeH_, rects_[0].width, rects_[0].height, rects_[0].left, rects_[0].top, rects_[2].width,
            rects_[2].height, rects_[2].left, rects_[2].top, all ? "" : " (the core has no layout: no QVFR)");
        if (!all)
            s_.qvfr = false;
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
        if (now - lastStatus_ >= 1000) {  // the card's line, once a second
            lastStatus_ = now;
            char line[160];
            std::snprintf(line, sizeof line, recognised_ ? "%llu frames, %llu focus draws" : "%llu frames, no eye pass seen yet",
                          frames_, focusDraws_);
            status.set("counts", line);
        }
    }
    void session_destroyed() override {
        if (hooked_)
            host_->d3d11_hooks_uninstall();
        hooked_ = false;
    }

private:
    // RSSetViewports: an eye pass's viewport (one, the eye's half of the target) becomes its outer view's rect. The
    // size check is enough in the demo game only: a real game recognises its scene pass by its bindings.
    static int32_t on_viewports(void*, uint32_t count, const void* in, void* out) {
        DemoMod& m = *self;
        const auto* vp = static_cast<const D3D11_VIEWPORT*>(in);
        m.eye_ = -1;
        if (count != 1 || m.eyeW_ <= 0 || !m.s_.qvfr || std::fabs(vp->Width - m.eyeW_) > 0.5f || std::fabs(vp->Height - m.eyeH_) > 0.5f) {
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
        const SqvfrRect& r = m.rects_[eye];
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
        const SqvfrRect& f = m.rects_[m.eye_ + 2];
        float t[4];  // the eye's left, right, up and down tangents
        for (int i = 0; i < 4; ++i)
            t[i] = m.tan_[m.eye_][i].load(std::memory_order_relaxed);
        const float hw = (t[1] - t[0]) * static_cast<float>(m.focusX_.load()) / 2,
                    hh = (t[2] - t[3]) * static_cast<float>(m.focusY_.load()) / 2;
        const float x0 = (2 * -hw - (t[1] + t[0])) / (t[1] - t[0]), x1 = (2 * hw - (t[1] + t[0])) / (t[1] - t[0]);
        const float y0 = (2 * hh - (t[2] + t[3])) / (t[2] - t[3]), y1 = (2 * -hh - (t[2] + t[3])) / (t[2] - t[3]);
        D3D11_VIEWPORT zoom = m.outer_;
        zoom.Width = f.width * 2 / (x1 - x0);
        zoom.TopLeftX = f.left - (x0 + 1) / 2 * zoom.Width;
        zoom.Height = f.height * 2 / (y0 - y1);
        zoom.TopLeftY = f.top - (1 - y0) / 2 * zoom.Height;
        // "marked": a frame round the focus view, drawn once per eye pass, and the scene kept inside it (the scissor).
        const int inset = m.s_.markFocus ? m.s_.markPixels : 0;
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
    static void mark(ID3D11DeviceContext* c, const SqvfrRect& f) {
        ID3D11DeviceContext1* c1 = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        c->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv && SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1)))) {
            const float magenta[4] = {1, 0, 1, 1};
            const LONG k = self->s_.markPixels;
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
    // Set in instance_created / views_offered, before the session's first draw, and not changed after: plain fields
    // are safe to read in the observers. What changes while the game draws is atomic (focusX_, tan_).
    SqvfrRect rects_[4] = {};  // where the core puts the four views in the game's target (view_rect)
    std::atomic<double> focusX_{0.35}, focusY_{0.35};  // written by qvfr_start / qvfr_set_live, read while drawing
    int eyeW_ = 0, eyeH_ = 0;
    std::atomic<float> tan_[2][4] = {{-1, 1, 1, -1}, {-1, 1, 1, -1}};  // written by qvfr_note_views
    bool hooked_ = false, recognised_ = false;
    int eye_ = -1;              // the eye pass being drawn, -1: none
    bool marked_ = false;       // its focus view framed ("marked")
    int misses_ = 0;            // viewports logged as not an eye pass
    D3D11_VIEWPORT outer_ = {}; // its outer view's viewport
    ID3D11RasterizerState* lastGame_ = nullptr;
    ID3D11RasterizerState* lastScissored_ = nullptr;
    unsigned long long frames_ = 0, focusDraws_ = 0;
    ULONGLONG lastLog_ = 0, lastStatus_ = 0;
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
