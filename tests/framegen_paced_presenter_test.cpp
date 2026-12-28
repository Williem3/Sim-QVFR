// Offline check of the paced frame generator as a whole (layer/framegen_paced/) through the calls the layer makes to the
// runtime (hooks.h wrap_dispatch): both devices WARP, against a fake runtime with swapchains, in real time
// (framegen_paced_fake.h). The "game" draws a pattern that moves by a known number of pixels per frame into the composed
// output, both eyes side by side or a slice each, and hands its views' vectors over as a game's mod does; every frame the
// runtime takes is read back, so the test knows which frame of the game it shows and how far it was moved on. Also: the
// sessions the engine refuses, which go to the runtime as they are with experiment.framegen left on.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_picture_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "framegen_paced_fake.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#include "games/identity_adapter.h"
#include "layer/framegen_paced/engine.h"
#include "layer/framegen_paced/hooks.h"
#include "layer/framegen_paced/warp.h"
#include "layer/layer.h"
#include "log.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace simqvfr::layer;
namespace fg = simqvfr::layer::framegen_paced;

void check(bool ok, const std::string& what) {
    check(ok, what.c_str());
}

ComPtr<ID3D11Device> gameDevice;
ComPtr<ID3D11DeviceContext> gameContext;

constexpr UINT kW = 128, kH = 96;                       // the eye
constexpr UINT kOuterW = 64, kOuterH = 48;              // the outer view's render
constexpr UINT kFx = 32, kFy = 24, kFw = 64, kFh = 48;  // the focus window, rendered pixel for pixel
constexpr float kStep = 8;                              // pixels per frame of the game; the right eye the other way
constexpr float kNear = 0.015f, kMetres = 50;
constexpr XrFovf kFov{-0.9f, 0.8f, 0.7f, -0.7f};

ComPtr<ID3D11Texture2D> make_texture(UINT w, UINT h, DXGI_FORMAT format, const std::vector<uint32_t>& texels) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{texels.data(), w * 4, 0};
    ComPtr<ID3D11Texture2D> t;
    gameDevice->CreateTexture2D(&d, &init, &t);
    return t;
}

using Image = std::vector<uint8_t>;  // the red channel
// A triangle wave along x, moved right by `shift`.
float wave(float x, float shift) {
    const float p = x - shift, t = p - 32 * std::floor(p / 32);
    return 255 * std::fabs(t / 16 - 1);
}
// How far the image moved on from the pattern at `shift`, as a share of `step` from 0 to 1 (-1: it is not the pattern).
// `least`: the search's first step in 40ths (below -4: also for a frame moved back, Picture Perfect).
float moved_on(const Image& px, float shift, float step, int least = -4) {
    float best = 1e9f, at = -1;
    for (int k = least; k <= 44; ++k) {
        const float s = k / 40.0f;
        float sum = 0;
        for (UINT y = 8; y < kH - 8; y += 4)
            for (UINT x = 24; x < kW - 24; ++x) sum += std::fabs(px[y * kW + x] - wave(x + 0.5f, shift + s * step));
        if (sum < best) best = sum, at = s;
    }
    return best / ((kH - 16) / 4 * (kW - 48)) < 8 ? at : -9;
}

constexpr int64_t kFakePeriod = 20'000'000;  // 50 Hz: WARP draws on the CPU

float step_of(int e) {
    return e ? -kStep : kStep;
}

// The game's mod: the views' vectors and depth, the same in every frame.
class FakeMod : public simqvfr::games::IdentityAdapter {
  public:
    FakeMod() : IdentityAdapter(nullptr) {}
    bool vectors = true, fresh = true;
    bool half = false;       // textures at half the render each way, the vectors still in its pixels
    bool focusFresh = true;  // false: the focus views' are an earlier frame's
    std::atomic<int> asked{0};

    void make() {
        const auto half = [](float f) {  // a power of two, exact in 16 bits
            int e = 0;
            std::frexp(std::fabs(f), &e);
            return (uint32_t)((f < 0 ? 0x8000 : 0) | (e + 14) << 10);
        };
        for (int i = 0; i < 8; ++i) {
            const int v = i % 4, by = i < 4 ? 1 : 2;
            const UINT w = (v < 2 ? kOuterW : kFw) / by, h = (v < 2 ? kOuterH : kFh) / by;
            const float x = -step_of(v & 1) * (v < 2 ? (float)kOuterW / kW : 1.0f);  // its pixels, to the frame before
            const float z = kNear / kMetres;
            uint32_t depth;
            std::memcpy(&depth, &z, 4);
            const auto m = make_texture(w, h, DXGI_FORMAT_R16G16_FLOAT, std::vector<uint32_t>((size_t)w * h, half(x)));
            const auto d = make_texture(w, h, DXGI_FORMAT_R32_FLOAT, std::vector<uint32_t>((size_t)w * h, depth));
            gameDevice->CreateShaderResourceView(m.Get(), nullptr, &motion_[i]);
            gameDevice->CreateShaderResourceView(d.Get(), nullptr, &depth_[i]);
        }
    }
    void release() {
        for (int i = 0; i < 8; ++i) motion_[i].Reset(), depth_[i].Reset();
    }
    bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
        ++asked;
        if (!vectors) return false;
        const int by = half ? 2 : 1;
        out.motion = motion_[view + (half ? 4 : 0)].Get();
        out.depth = depth_[view + (half ? 4 : 0)].Get();
        out.viewWidth = view < 2 ? kOuterW : kFw;
        out.viewHeight = view < 2 ? kOuterH : kFh;
        out.width = out.viewWidth / by;
        out.height = out.viewHeight / by;
        out.depthTerms[1] = kNear;
        out.fresh = fresh && (view < 2 || focusFresh);
        out.headRemoved = true;  // as Le Mans Ultimate's and Assetto Corsa's are
        out.jitter[0] = 0.3f / (float)by;
        out.jitter[1] = -0.2f / (float)by;
        return true;
    }

  private:
    ComPtr<ID3D11ShaderResourceView> motion_[8], depth_[8];  // the second four at half the size
};
FakeMod* mod = nullptr;

size_t logStart = 0;  // the log may hold an earlier run
int in_log(const std::string& text) {
    const std::string log = read_text(simqvfr::log_file()).substr(logStart);
    int n = 0;
    for (size_t at = 0; (at = log.find(text, at)) != std::string::npos; at += text.size()) ++n;
    return n;
}

// The runtime as the layer's `next` has it, with the engine in its place.
Dispatch runtime;
XrResult XRAPI_CALL fake_begin_session(XrSession, const XrSessionBeginInfo*) {
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_end_session(XrSession) {
    fakeXr->frames.end_session();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_destroy_session(XrSession) {
    fakeXr->destroy_session();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_proc(XrInstance, const char* name, PFN_xrVoidFunction* f) {
    *f = std::strcmp(name, "xrWaitSwapchainImage") ? nullptr : reinterpret_cast<PFN_xrVoidFunction>(&fake_wait_image);
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
Dispatch fake_dispatch() {
    Dispatch d;
    d.GetInstanceProcAddr = fake_proc;
    d.CreateSession = fake_create_session;
    d.DestroySession = fake_destroy_session;
    d.BeginSession = fake_begin_session;
    d.EndSession = fake_end_session;
    d.WaitFrame = fake_wait;
    d.BeginFrame = fake_begin;
    d.EndFrame = fake_end;
    d.CreateSwapchain = fake_create_swapchain;
    d.DestroySwapchain = fake_destroy_swapchain;
    d.EnumerateSwapchainImages = fake_images;
    d.AcquireSwapchainImage = fake_acquire;
    d.WaitSwapchainImage = fake_wait_image;
    d.ReleaseSwapchainImage = fake_release;
    d.LocateViews = fake_locate_views;
    d.DestroySpace = fake_destroy_space;
    return d;
}

enum class Mode { Off, TwoX, Automatic, Copy, PicturePerfect };
bool betweenExpected = false;  // Picture Perfect: generated frames are moved back, not on
void set_mode(Mode m) {
    LiveSettings l;
    l.fgOn = m != Mode::Off;
    l.fgAutomatic = m == Mode::Automatic;
    l.fgMode = m == Mode::Copy ? 0 : m == Mode::PicturePerfect ? 2 : 1;
    betweenExpected = m == Mode::PicturePerfect;
    fg::live(l);
}

// ---------------------------------------------------------------- the game and the layer above the engine

constexpr float kPoseStep = 1e-4f;  // metres the head rises per frame of the game: the pose tells the frame
constexpr float kPoseBase = 1;

// What the game does in a frame.
struct Does {
    bool image = true;       // the layer composes its eyes (not a menu's)
    bool vectors = true;     // its mod has them
    bool cut = false;        // the camera jumps
    bool turnedFov = false;  // a field of view the warp refuses
    int workMs = 12;
};

struct Game {
    XrSession session = XR_NULL_HANDLE;
    bool slices = false;         // a slice per eye, not side by side
    bool waitElsewhere = false;  // xrWaitFrame on another thread, once the frame before is begun
    XrSwapchain chain = XR_NULL_HANDLE, quadChain = XR_NULL_HANDLE, depthChain = XR_NULL_HANDLE;
    std::vector<ComPtr<ID3D11Texture2D>> images, quadImages, depthImages;
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    int number = 0, errors = 0;
    float headX = 0;
    XrResult lastWait = XR_SUCCESS, lastEnd = XR_SUCCESS;
    std::vector<int64_t> starts;  // when xrWaitFrame returned

    Game() {
        projection.viewCount = 2;
        projection.views = views;
        projection.space = (XrSpace)(uintptr_t)0x61;
        quad.space = (XrSpace)(uintptr_t)0x62;
        quad.size = {1, 1};
    }
    void start_session() {
        XrGraphicsBindingD3D11KHR b{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        b.device = gameDevice.Get();
        XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
        ci.next = &b;
        errors += XR_FAILED(runtime.CreateSession(XR_NULL_HANDLE, &ci, &session));
        const XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        errors += XR_FAILED(runtime.BeginSession(session, &bi));
        make_chains();
    }
    void end_session() {
        runtime.EndSession(session);
        destroy_chains();
        errors += !fg::has_session();
        runtime.DestroySession(session);
        errors += fg::has_session();
    }
    XrSwapchain make_chain(UINT w, UINT h, UINT count, int64_t format, std::vector<ComPtr<ID3D11Texture2D>>& to) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = format == DXGI_FORMAT_D32_FLOAT ? XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                                        : XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format = format;
        ci.sampleCount = ci.faceCount = ci.mipCount = 1;
        ci.arraySize = count;
        ci.width = w;
        ci.height = h;
        XrSwapchain made = XR_NULL_HANDLE;
        errors += XR_FAILED(runtime.CreateSwapchain(session, &ci, &made));
        uint32_t n = 0;
        errors += XR_FAILED(runtime.EnumerateSwapchainImages(made, 0, &n, nullptr));
        std::vector<XrSwapchainImageD3D11KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        errors += XR_FAILED(
            runtime.EnumerateSwapchainImages(made, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data())));
        to.clear();
        for (auto& i : im) to.push_back(i.texture);
        return made;
    }
    void make_chains() {
        chain = make_chain(slices ? kW : 2 * kW, kH, slices ? 2 : 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, images);
        quadChain = make_chain(32, 32, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, quadImages);
        depthChain = make_chain(kW, kH, 1, DXGI_FORMAT_D32_FLOAT, depthImages);
        v4d3d11.outChain = chain;
        acquire(quadChain, quadImages);  // drawn once and shown in every frame
        errors += XR_FAILED(runtime.ReleaseSwapchainImage(quadChain, nullptr));
    }
    void destroy_chains() {
        for (XrSwapchain* c : {&chain, &quadChain, &depthChain}) {
            errors += XR_FAILED(runtime.DestroySwapchain(*c));
            *c = XR_NULL_HANDLE;
        }
        images.clear();
        quadImages.clear();
        depthImages.clear();
        v4d3d11.outChain = XR_NULL_HANDLE;
    }
    ID3D11Texture2D* acquire(XrSwapchain c, const std::vector<ComPtr<ID3D11Texture2D>>& from) {
        uint32_t i = 0;
        errors += XR_FAILED(runtime.AcquireSwapchainImage(c, nullptr, &i));
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        errors += runtime.WaitSwapchainImage(c, &wi) != XR_SUCCESS;
        ComPtr<ID3D11Device> dev;
        from[i]->GetDevice(&dev);
        errors += dev != gameDevice;  // everything above draws with the game's device
        return from[i].Get();
    }

    static float step(int e) { return step_of(e); }
    static float shift(int e, int n) { return step(e) * (float)n; }

    void render(const Does& d) {
        ID3D11Texture2D* to = acquire(chain, images);
        for (int e = 0; e < 2; ++e) {
            std::vector<uint32_t> px((size_t)kW * kH);
            for (UINT y = 0; y < kH; ++y)
                for (UINT x = 0; x < kW; ++x) {
                    const uint32_t v = (uint32_t)std::lround(wave(x + 0.5f, shift(e, number)));
                    px[(size_t)y * kW + x] = 0xFF000000u | v << 16 | v << 8 | v;
                }
            const UINT left = slices ? 0 : e * kW;
            const D3D11_BOX box{left, 0, 0, left + kW, kH, 1};
            gameContext->UpdateSubresource(to, slices ? e : 0, &box, px.data(), kW * 4, 0);
        }
        errors += XR_FAILED(runtime.ReleaseSwapchainImage(chain, nullptr));
        mod->vectors = d.vectors;
        mod->fresh = !d.cut;
        v4d3d11.fgComposedFrame = d.image ? endFrames : endFrames + 1;
    }
    XrFrameState wait() {
        XrFrameState st{XR_TYPE_FRAME_STATE};
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        lastWait = runtime.WaitFrame(session, &wi, &st);
        starts.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
        return st;
    }
    XrFrameState next{};  // waited for ahead
    std::thread ahead;
    void frame(const Does& d = {}) {
        if (ahead.joinable()) ahead.join();
        const XrFrameState st = waitElsewhere && next.type ? next : wait();
        next = {};
        if (XR_FAILED(lastWait)) return;
        errors += XR_FAILED(runtime.BeginFrame(session, nullptr));
        if (waitElsewhere) ahead = std::thread([this] { next = wait(); });
        ++number;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(d.workMs);
        render(d);
        hold_until(until);
        for (int e = 0; e < 2; ++e) {
            XrCompositionLayerProjectionView& v = views[e];
            v.pose = {{0, 0, 0, 1}, {headX, kPoseBase + kPoseStep * (float)number, 0}};
            v.fov = kFov;
            if (d.turnedFov) std::swap(v.fov.angleLeft, v.fov.angleRight);
            v.subImage.swapchain = chain;
            v.subImage.imageRect = {{slices ? 0 : e * (int32_t)kW, 0}, {(int32_t)kW, (int32_t)kH}};
            v.subImage.imageArrayIndex = slices ? e : 0;
        }
        quad.subImage.swapchain = quadChain;
        quad.subImage.imageRect.extent = {32, 32};
        const XrCompositionLayerBaseHeader* layers[] = {
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection),
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime = st.predictedDisplayTime;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 2;
        info.layers = layers;
        lastEnd = runtime.EndFrame(session, &info);
        for (auto& v : views) v.subImage.swapchain = XR_NULL_HANDLE;  // the caller's structures are its own again
    }
    void run(int n, const Does& d = {}) {
        for (int i = 0; i < n; ++i) frame(d);
    }
};

// The frames shown from `from` on: which frame of the game, how far it was moved on.
struct Seen {
    int shown = 0, asIs = 0, moved = 0, repeated = 0, skipped = 0, wrong = 0;
    int backwards = 0;  // a frame of the game shown after a later one
    int between = 0;  // moved back to about the middle of the step before (Picture Perfect)
    float least = 9, most = -9;  // the moved ones, as shares of the game's step
    int astray = 0;      // the moved ones not about the middle of a step: a late frame's (a busy machine gives a few)
    int placed = 0;      // the moved ones drawn from where the eyes are then; as they are: from the game's place
    float roughest = 0;  // how far the motion strays from an even one, in steps of the game
};
Seen look(size_t from, float perSlot) {
    std::lock_guard lock(fakeXr->m);
    Seen s;
    int last = -1;
    float lastAt = -1, lastPlace = 0;
    XrTime lastTime = 0;
    for (size_t i = from; i < fakeXr->shown.size(); ++i) {
        const FakeXr::Frame& f = fakeXr->shown[i];
        if (f.layers != 2 || f.eye[0].size() != kW * kH || f.eye[1].size() != kW * kH ||
            !std::isfinite(f.pose[0].position.y) || f.pose[0].position.y != f.pose[1].position.y) {
            ++s.wrong;
            continue;
        }
        const int n = (int)std::lround((f.pose[0].position.y - kPoseBase) / kPoseStep);
        float at[2];
        for (int e = 0; e < 2; ++e)
            at[e] = moved_on(f.eye[e], Game::shift(e, n), Game::step(e), betweenExpected ? -44 : -4);
        const bool back = at[0] < -0.03f;
        s.wrong += at[0] < -8 || (back && !betweenExpected) || std::fabs(at[0] - at[1]) > 0.06f;
        ++s.shown;
        const float expected = at[0] < 0.03f ? 0 : kFakeHeadMps * (float)kFakePeriod / 1e9f;
        s.placed += std::fabs(std::remainder(f.pose[0].position.x - expected, 2.0f)) < 2e-5f &&
                    f.pose[0].position.x == f.pose[1].position.x;
        const bool same = n == last && std::fabs(at[0] - lastAt) < 0.03f;
        if (same) {
            ++s.repeated;
        } else if (back) {
            ++s.between;
            s.astray += at[0] < -0.7f || at[0] > -0.3f;
        } else if (at[0] < 0.03f) {
            ++s.asIs;
        } else {
            ++s.moved;
            s.least = std::min(s.least, at[0]);
            s.most = std::max(s.most, at[0]);
            s.astray += at[0] < 0.3f || at[0] > 0.7f;
        }
        if (last >= 0 && n > last + 1) s.skipped += n - last - 1;
        s.backwards += last >= 0 && n < last;
        const float place = (float)n + at[0];
        if (last >= 0) {
            const float slots = std::round((float)(f.time - lastTime) / (float)kFakePeriod);
            s.roughest = std::max(s.roughest, std::fabs(place - lastPlace - perSlot * slots));
        }
        last = n;
        lastAt = at[0];
        lastPlace = place;
        lastTime = f.time;
    }
    return s;
}

// The average time between the game's frames since its `from`th, in refreshes.
double interval_of(const Game& game, size_t from) {
    return (double)(game.starts.back() - game.starts[from]) / (double)(game.starts.size() - 1 - from) /
           (double)kFakePeriod;
}

// ---------------------------------------------------------------- the checks

struct Run {
    FakeXr& rt = *fakeXr;
    Game game;

    bool clean() {
        std::lock_guard lock(rt.m);
        const bool ok =
            rt.frames.violations == 0 && rt.frames.discarded == 0 && rt.chainErrors == 0 && game.errors == 0;
        if (!ok)
            printf("     order %d, discarded %d, swapchains %d, refused calls %d\n", rt.frames.violations,
                   rt.frames.discarded, rt.chainErrors, game.errors);
        return ok;
    }
    void trace(const char* what, const Seen& s) {
        printf(
            "     %s: %d refreshes: %d frames of the game, %d moved on by %.2f to %.2f of a step, %d repeated, %d of "
            "the game's not seen, %d wrong; off an even motion by %.2f at most\n",
            what, s.shown, s.asIs, s.moved, s.moved ? s.least : 0, s.moved ? s.most : 0, s.repeated, s.skipped, s.wrong,
            s.roughest);
    }
    Seen see(const char* what, int frames, float perSlot, const Does& d = {}) {
        const size_t at = rt.shown_count();
        const size_t start = game.starts.size();
        game.run(frames, d);
        const Seen s = look(at, perSlot);
        interval = interval_of(game, start);
        trace(what, s);
        return s;
    }
    double interval = 0;

    void refusals() {
        printf(" the sessions it can't run\n");
        XrGraphicsBindingD3D12KHR b12{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
        XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
        ci.next = &b12;
        XrSession s = XR_NULL_HANDLE;
        experiment.framegen = false;  // as a session of its own before it left it
        const XrResult r = runtime.CreateSession(XR_NULL_HANDLE, &ci, &s);
        check(
            r == XR_ERROR_GRAPHICS_DEVICE_INVALID && experiment.framegen && !fg::owns(s) &&
                in_log("engine paced can't run this session (the game is Direct3D 12") == 1,
            "Direct3D 12: the runtime gets the call as it is, core's generator has the session, one reason in the log");
        XrGraphicsBindingD3D11KHR b11{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        b11.device = gameDevice.Get();
        ci.next = &b11;
        const auto refused = [&](const char* why) {
            experiment.framegen = false;
            const bool ok = XR_SUCCEEDED(runtime.CreateSession(XR_NULL_HANDLE, &ci, &s)) && rt.dev == gameDevice &&
                            experiment.framegen && !fg::owns(s) && !fg::has_session() && in_log(why) == 1;
            runtime.DestroySession(s);
            return ok;
        };
        experiment.turbo = true;
        check(refused("(turbo mode is on)"), "turbo: the session on the game's own device");
        experiment.turbo = false;
        experiment.vectorXrLoaded = true;
        check(refused("(VectorXR is loaded)"), "VectorXR: the same");
        experiment.vectorXrLoaded = false;
        experiment.views4ComposeD3D11 = false;
        check(refused("(not QVFR composed by the layer"), "a game the layer does not compose: the same");
        experiment.views4ComposeD3D11 = true;
    }

    void two_x() {
        game.start_session();
        const FakeXr::Chain* c = rt.of(game.chain);
        check(
            rt.dev && rt.dev != gameDevice && fg::owns(game.session) && !experiment.framegen &&
                game.images.size() == 2 && c && c->images.size() == 3 && c->images[0] != game.images[0],
            "the runtime got a device of the engine's, the layer two stand-ins on the game's; core's generator is off");
        D3D11_TEXTURE2D_DESC d{};
        game.depthImages[0]->GetDesc(&d);
        check((d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0, "a depth swapchain: images of the game's own");
        game.run(20);
        check(fg::has_session() && std::fabs(fg::refresh_hz() - 1e9 / kFakePeriod) < 0.5,
              "the headset menu's section: the engine's session, at the headset's refresh");
        Seen s = see("2x", 60, 0.5f);
        check(clean() && s.wrong == 0 && fg::frames_per_game_frame() == 2 && interval > 1.9 && interval < 2.15,
              "2x: the game at half the refresh, the runtime's and the swapchains' order kept");
        check(s.asIs + s.moved >= s.shown - 4 && s.asIs >= 50 && s.moved >= 50 && s.astray <= 2 && s.skipped <= 1,
              "... every refresh something new: a frame of the game, then that one moved on to about the middle of its "
              "step");
        check(s.placed >= s.shown - 4,
              "... the moved ones from where the eyes are then, the game's from its own place");
        double real = 0, total = 0, gpu = 0, refresh = 0;
        fg::osd(real, total, gpu, refresh);
        game.run(30);
        const bool told = fg::osd(real, total, gpu, refresh);
        check(told && total / real > 1.8 && total / real < 2.2 && gpu > 0 && close_to(refresh, 20, 0.01),
              "the overlay's numbers: " + std::to_string((int)std::lround(real)) + " -> " +
                  std::to_string((int)std::lround(total)) + " fps");
    }

    void heavy() {
        game.run(10, {.workMs = 30});
        Seen s = see("a frame of 1.5 refreshes", 60, 0.5f, {.workMs = 30});
        check(clean() && s.wrong == 0 && interval < 2.15 && s.asIs + s.moved >= s.shown - 4 && s.asIs >= 45 &&
                  s.roughest < 0.6f,
              "a heavy game: still both in turn, at half the refresh");
        game.run(10, {.workMs = 46});
        s = see("a frame of 2.3 refreshes", 40, 0.42f, {.workMs = 46});
        check(clean() && s.wrong == 0 && s.repeated <= s.shown / 20 && s.asIs >= 20,
              "one slower than half the refresh: still no refresh repeated");
        game.run(20);
    }

    void jumps() {
        const size_t at = rt.shown_count();
        game.run(2);
        game.frame({.cut = true});
        game.run(2);
        game.headX += 2;
        game.run(6);
        const Seen s = look(at, 0.5f);
        trace("two jumps", s);
        check(clean() && s.wrong == 0 && s.repeated >= 1 && s.repeated <= 4 && s.moved >= 6,
              "a camera jump and a moved tracking space: those frames shown again, not moved");
        {
            std::lock_guard lock(rt.m);
            rt.timeouts = 2;
        }
        game.run(10);
        check(clean() && rt.timeouts == 0, "a swapchain image that times out twice: waited for again");
    }

    void own_rate() {
        game.run(40, {.image = false, .workMs = 5});
        const Seen s = see("a menu", 40, 1, {.image = false, .workMs = 5});
        check(clean() && s.wrong == 0 && s.moved == 0 && s.asIs >= 36 && interval < 1.1 &&
                  fg::frames_per_game_frame() == 1,
              "no composed eyes (a menu): the game at its own rate");
        game.run(20);
        check(clean() && fg::frames_per_game_frame() == 2, "composed again: 2x again");
        game.run(50, {.vectors = false, .workMs = 5});
        check(clean() && fg::frames_per_game_frame() == 1, "no motion vectors: the game at its own rate");
        check(in_log("framegen paced: waiting for composed eyes") >= 1 &&
                  in_log("framegen paced: waiting for the game's motion vectors") >= 1,
              "... each with its reason in the log");
        game.run(10);
    }

    void made_again() {
        const int destroyed = rt.destroyed;
        game.destroy_chains();
        const bool kept = rt.destroyed == destroyed + 1;  // the depth one, in no frame, may go at once
        game.make_chains();
        const XrSpace old = game.projection.space, unknown = (XrSpace)(uintptr_t)0x99;
        game.projection.space = (XrSpace)(uintptr_t)0x63;
        runtime.DestroySpace(old);
        const bool later = rt.goneSpaces.empty();
        runtime.DestroySpace(unknown);
        const size_t at = rt.shown_count();
        game.run(20);
        const Seen s = look(at, 0.5f);
        std::lock_guard lock(rt.m);
        check((kept || rt.destroyed == destroyed + 3) && rt.destroyed == destroyed + 3 && rt.leftRefs == 0 &&
                  s.wrong == 0,
              "swapchains destroyed: the last frame is shown until the next one, then they go, their images free");
        check(later && rt.goneSpaces.size() == 2 && rt.goneSpaces[0] == unknown && rt.goneSpaces[1] == old,
              "... a space of that frame too; one that no frame uses goes at once");
    }

    void picture_perfect() {
        set_mode(Mode::PicturePerfect);
        game.run(12);
        Seen s = see("picture perfect", 60, 0.5f);
        check(clean() && s.wrong == 0 && fg::frames_per_game_frame() == 2 && interval > 1.9 && interval < 2.15 &&
                  in_log("framegen paced: picture perfect (framegen_mode=interpolate)") == 1,
              "framegen_mode=interpolate, live: still 2x, the order kept, one line in the log");
        check(s.asIs + s.between + s.moved >= s.shown - 4 && s.asIs >= 50 && s.between >= 50 && s.moved <= 4 &&
                  s.astray <= 2 && s.skipped <= 1 && s.roughest < 0.6f,
              "... every refresh something new: a frame moved back to about the middle of the step before it (" +
                  std::to_string(s.between) + "), then that frame as it is (" + std::to_string(s.asIs) + ")");
        set_mode(Mode::TwoX);
        game.run(12);
        s = see("back to lowest latency", 40, 0.5f);
        check(clean() && s.wrong == 0 && s.moved >= 32 && in_log("framegen paced: lowest latency") == 1,
              "... and off again live: the frames moved on as before");
    }

    void modes() {
        set_mode(Mode::Copy);
        game.run(5);
        mod->asked = 0;
        Seen s = see("copy", 20, 0.5f);
        check(clean() && s.wrong == 0 && s.moved == 0 && s.repeated >= 17 && s.asIs >= 17 && mod->asked == 0,
              "framegen_mode=copy: every frame of the game twice, no inputs");
        set_mode(Mode::TwoX);
        game.run(10);
        const bool had = fg::picture_bytes() > 0;
        set_mode(Mode::Off);
        game.run(10, {.workMs = 5});
        s = see("turned off", 40, 1, {.workMs = 5});
        check(had && clean() && s.wrong == 0 && s.moved == 0 && s.asIs >= 36 && fg::picture_bytes() == 0 &&
                  fg::warp::stats().bytes == 0,
              "turned off while running: the game at its own rate, nothing generated, the textures released");
        set_mode(Mode::Automatic);
        game.run(20, {.workMs = 5});
        check(clean() && fg::frames_per_game_frame() == 2, "automatic: starts at 2x");
        const ULONGLONG t0 = GetTickCount64();
        while (fg::frames_per_game_frame() == 2 && GetTickCount64() - t0 < 12000) game.frame({.workMs = 5});
        const double held = (double)(GetTickCount64() - t0) / 1000;
        game.run(10, {.workMs = 5});
        s = see("automatic, a light game", 50, 1, {.workMs = 5});
        check(clean() && s.moved == 0 && held > 3.5 && held < 10,
              "... a light game: the full rate after " + std::to_string(held).substr(0, 4) + " s, nothing generated");
        game.run(40, {.workMs = 30});
        check(clean() && fg::frames_per_game_frame() == 2, "... a heavy one: 2x at once");
        set_mode(Mode::TwoX);
    }

    void next_session(bool slices, bool waitElsewhere) {
        game.end_session();
        if (game.ahead.joinable()) game.ahead.join();
        game.next = {};
        check(clean() && fg::warp::stats().bytes == 0 && rt.leftRefs == 0 && !fg::owns(game.session),
              "the session's end: no wait left in the runtime, the textures released, the swapchains free");
        game.slices = slices;
        game.waitElsewhere = waitElsewhere;
        printf(" a session with %s%s\n", slices ? "a slice per eye" : "the eyes side by side",
               waitElsewhere ? ", its xrWaitFrame on another thread" : "");
        game.start_session();
        game.run(20);
        const Seen s = see("2x", 60, 0.5f);
        check(clean() && s.wrong == 0 && s.asIs >= 50 && s.moved >= 50 && s.astray <= 2 && s.repeated <= 4 &&
                  interval > 1.9 && interval < 2.15,
              "2x again: both eyes as they should be in every refresh");
    }

    void inputs() {
        printf(" the inputs as the two games hand them over\n");
        mod->half = true;
        game.run(6);
        Seen s = see("vectors at half size", 30, 0.5f);
        check(clean() && s.wrong == 0 && s.moved >= 25 && s.astray <= 2,
              "textures at half the render, the vectors in its pixels: moved on as far as before");
        mod->half = false;
        mod->focusFresh = false;
        game.run(6);
        s = see("the focus views' vectors an earlier frame's", 30, 0.5f);
        check(clean() && s.wrong == 0 && s.moved >= 25 && s.astray <= 2,
              "stale focus vectors: the outer view's in their place");
        mod->focusFresh = true;
        game.run(6);
    }

    // The headset's refresh lowered while the game runs (50 Hz to 33 Hz, as 120 to 80 Hz): after the change has lasted,
    // the game at half the new refresh again (pace.h keeps the shortest period it saw: it would count each refresh as
    // two, the game at the full refresh, nothing generated).
    double game_refreshes_a_frame(int frames, int64_t period) {
        const size_t start = game.starts.size();
        game.run(frames);
        if (game.starts.size() < start + 2) return 0;
        return (double)(game.starts.back() - game.starts[start]) / (double)(game.starts.size() - 1 - start) /
               (double)period;
    }
    // The cadence alone can be right even if every generated image is a repeat.
    static bool generated(const Seen& s, bool picturePerfect, int minimum) {
        return s.wrong == 0 && s.backwards == 0 && s.skipped == 0 && s.asIs >= minimum &&
               (picturePerfect ? s.between >= minimum && s.moved <= 2 : s.moved >= minimum && !s.between) &&
               s.astray <= 2;
    }
    // Frames of the game until the engine restarted its pace (`restarts` more than now), at most `ms`.
    bool run_to_restart(uint64_t restarts, int ms) {
        const ULONGLONG t0 = GetTickCount64();
        while (fg::refresh_restarts_for_tests() <= restarts && GetTickCount64() - t0 < (ULONGLONG)ms) game.frame();
        return fg::refresh_restarts_for_tests() > restarts;
    }
    // The headset's refresh lowered from 50 to 33 Hz: back to 2x at the new refresh, the game's frames in their order.
    // `holdOne`: one frame of the game held in its xrEndFrame, between taking its slots and handing it over, until the
    // presenter has restarted the pace (that frame must get the shift too). `shiftOff`: the engine without it.
    struct Lowered {
        double perFrame = 0;
        int said = 0;
        bool restarted = false, held = false;
        Seen transition, after;
        bool valid() const {
            return transition.shown > 0 && transition.wrong == 0 && after.shown > 0 && after.wrong == 0;
        }
        bool recovered(bool picturePerfect = false) const {
            return valid() && restarted && said == 1 && perFrame > 1.8 && perFrame < 2.2 && !transition.skipped &&
                   !transition.backwards && generated(after, picturePerfect, 24);
        }
    };
    Lowered lower_once(bool holdOne, bool watchOff = false) {
        Lowered out;
        const int64_t lower = kFakePeriod * 3 / 2;
        fg::refresh_watch_off_for_tests(watchOff);
        game.run(20);
        const int lines = in_log("framegen paced: the headset's refresh changed");
        const uint64_t restarts = fg::refresh_restarts_for_tests();
        const size_t at = rt.shown_count();
        rt.frames.set_period(lower);
        if (holdOne) {
            game.run(50);  // (about 1.5 s of the 2 s the change must last)
            std::atomic<bool> armed{true}, held{false};
            fg::set_end_frame_hold_for_tests([&] {
                if (!armed.exchange(false)) return;
                const ULONGLONG t0 = GetTickCount64();
                while (fg::refresh_restarts_for_tests() <= restarts && GetTickCount64() - t0 < 4000) Sleep(1);
                held = fg::refresh_restarts_for_tests() > restarts;
            });
            game.run(3);
            fg::set_end_frame_hold_for_tests(nullptr);
            out.held = held;
        }
        out.restarted = run_to_restart(restarts, 4000);
        game.run(20);
        const size_t settled = rt.shown_count();
        out.perFrame = game_refreshes_a_frame(30, lower);
        out.after = look(settled, 0.5f);
        out.transition = look(at, 0.5f);
        out.said = in_log("framegen paced: the headset's refresh changed") - lines;
        rt.frames.set_period(kFakePeriod);
        game.run(30);
        fg::refresh_watch_off_for_tests(false);
        return out;
    }
    std::string text(const Lowered& l) {
        const Seen& s = l.transition;
        return std::to_string(l.perFrame).substr(0, 4) + " refreshes a frame, " + std::to_string(s.shown) +
               " refreshes, game frames lost " + std::to_string(s.skipped) + ", backwards " +
               std::to_string(s.backwards) + ", wrong " + std::to_string(s.wrong) + ", change lines " +
               std::to_string(l.said) + ", after: original " + std::to_string(l.after.asIs) + ", moved " +
               std::to_string(l.after.moved) + ", interpolated " + std::to_string(l.after.between) + ", astray " +
               std::to_string(l.after.astray);
    }

    void refresh_lowered() {
        printf(" the headset's refresh lowered while the game runs\n");
        set_mode(Mode::TwoX);
        const Lowered a = lower_once(false);
        check(clean() && a.recovered(),
              "50 to 33 Hz, 2x: the game at half the new refresh again, its frames in order: " + text(a));
        const Lowered off = lower_once(false, true);
        check(clean() && off.valid() && !off.restarted && off.said == 0 && off.perFrame > 0.8 && off.perFrame < 1.3 &&
                  off.after.asIs >= 24 && off.after.moved <= 2,
              "control, the watch off (the engine before): " + text(off) + " (no steady generation, FAIL as it must)");

        // A frame taken before the restart and handed over after it.
        const Lowered h = lower_once(true);
        check(clean() && h.held && h.recovered(), "a frame held in its xrEndFrame across the restart: " + text(h));
        fg::set_end_frame_shift_off_for_tests(true);
        const Lowered hc = lower_once(true);
        fg::set_end_frame_shift_off_for_tests(false);
        check(clean() && hc.valid() && hc.held && hc.restarted && hc.transition.skipped > 0,
              "control, that frame left with the old pace's slots: " + text(hc) + " (FAIL as it must)");

        // Picture Perfect and Automatic across a restart.
        set_mode(Mode::PicturePerfect);
        game.run(20);
        const Lowered pp = lower_once(false);
        set_mode(Mode::TwoX);
        check(clean() && pp.recovered(true), "Picture Perfect: " + text(pp));
        set_mode(Mode::Automatic);  // a light game: at the full rate first, then the change
        const ULONGLONG t0 = GetTickCount64();
        while (fg::frames_per_game_frame() == 2 && GetTickCount64() - t0 < 12000) game.frame({.workMs = 5});
        const int fullBefore = fg::frames_per_game_frame();
        const uint64_t before = fg::refresh_restarts_for_tests();
        rt.frames.set_period(kFakePeriod * 3 / 2);
        const bool restarted = run_to_restart(before, 5000);
        game.run(3, {.workMs = 5});
        const int every = fg::frames_per_game_frame();
        const Seen automatic = see("Automatic after the refresh change", 10, 0.5f, {.workMs = 5});
        rt.frames.set_period(kFakePeriod);
        game.run(30, {.workMs = 5});
        set_mode(Mode::TwoX);
        game.run(20);
        check(clean() && fullBefore == 1 && restarted && every == 2 && generated(automatic, false, 6),
              "Automatic at the full rate before the change (" + std::to_string(fullBefore) +
                  " frames per game frame), after the restart it starts over at 2x (" + std::to_string(every) + ")");
    }

    // A change to twice the period (50 to 25 Hz) only with the runtime's word: its display rate (XR_FB_display_refresh_
    // rate) 25 Hz restarts the pace; the call failing, or 50 Hz, keeps it (once said).
    static XrResult XRAPI_CALL rate_25(XrSession, float* hz) {
        *hz = 25;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL rate_50(XrSession, float* hz) {
        *hz = 50;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL rate_fails(XrSession, float*) { return XR_ERROR_RUNTIME_FAILURE; }
    void refresh_halved() {
        printf(" the headset's refresh halved: the runtime's display rate\n");
        set_mode(Mode::TwoX);
        const auto halved = [&](PFN_xrGetDisplayRefreshRateFB rate) {
            fg::set_display_rate(rate);
            game.run(20);
            const uint64_t before = fg::refresh_restarts_for_tests();
            rt.frames.set_period(2 * kFakePeriod);
            const bool restarted = run_to_restart(before, 4500);
            rt.frames.set_period(kFakePeriod);
            game.run(40);
            return restarted;
        };
        const int kept = in_log("framegen paced: the runtime's period");
        const bool fails = halved(rate_fails), at50 = halved(rate_50), at25 = halved(rate_25);
        fg::set_display_rate(nullptr);
        const int keptSaid = in_log("framegen paced: the runtime's period") - kept;
        check(clean() && !fails && !at50 && at25 && keptSaid == 1,
              "50 to 25 Hz: kept with the runtime's call failing (" + std::to_string(!fails) + ") and saying 50 Hz (" +
                  std::to_string(!at50) + "), said once (" + std::to_string(keptSaid) +
                  "); a fresh pace with it saying 25 Hz (" + std::to_string(at25) + ")");
    }

    void errors() {
        printf(" errors\n");
        {
            std::lock_guard lock(rt.m);
            rt.failEnds = 1;
        }
        bool told = false;
        for (int i = 0; i < 10; ++i) {
            game.frame();
            told |= game.lastEnd == XR_ERROR_LAYER_INVALID;
        }
        check(told && XR_SUCCEEDED(game.lastEnd) && clean(),
              "a frame the runtime refuses: the game is told, the next ones go on");
        {
            std::lock_guard lock(rt.m);
            rt.failWaits = 1;
        }
        game.run(5);
        check(game.lastWait == XR_ERROR_SESSION_LOST, "a lost session: the game's xrWaitFrame says so");
        game.end_session();
        game.lastWait = XR_SUCCESS;

        game.start_session();
        game.run(20);
        const int before = in_log("framegen paced: ERROR");
        const size_t at = rt.shown_count();
        game.run(20, {.turnedFov = true});
        const Seen s = look(at + 6, 0.5f);
        check(clean() && s.wrong == 0 && fg::block_now() == fg::Block::Broken && fg::frames_per_game_frame() == 1 &&
                  in_log("framegen paced: ERROR") == before + 1,
              "generated frames that cannot be drawn: shown as they are, one ERROR, off until the restart");
        game.run(5);

        // A runtime that never returns a wait must not hang the session's end.
        rt.frames.hang = true;
        Sleep(60);
        const ULONGLONG from = GetTickCount64();
        fg::session_ending(game.session);
        const ULONGLONG ms = GetTickCount64() - from;
        check(ms < 4000 && in_log("framegen paced: ERROR: the runtime did not give a frame call back") == 1,
              "the session's end with a wait that does not come back: goes on after " + std::to_string(ms) + " ms");
        rt.frames.release();
        Sleep(100);
        game.destroy_chains();
        fg::session_gone();
        fg::session_released();
        check(!fg::owns(game.session), "... and the session is given up");
    }
};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &gameDevice,
                                 nullptr, &gameContext))) {
        check(false, "a WARP device");
        return test_result();
    }
    mod = new FakeMod;
    mod->make();
    game = mod;
    fakeXr = new FakeXr(kFakePeriod);  // left to the wait that never came back
    experiment.framegen = experiment.views4 = experiment.views4ComposeD3D11 = experiment.cpuSettings = true;
    const float tan[4] = {std::tan(kFov.angleLeft), std::tan(kFov.angleRight), std::tan(kFov.angleUp),
                          std::tan(kFov.angleDown)};
    for (int e = 0; e < 2; ++e) {
        std::memcpy(v4d3d11.fgOuterTan[e], tan, sizeof(tan));
        const float x = (tan[1] - tan[0]) / kW, y = (tan[2] - tan[3]) / kH;
        const float focus[4] = {tan[0] + x * kFx, tan[0] + x * (kFx + kFw), tan[2] - y * kFy, tan[2] - y * (kFy + kFh)};
        std::memcpy(v4d3d11.fgFocusTan[e], focus, sizeof(focus));
        for (int k = 0; k < 9; ++k) v4d3d11.fgRotation[e][k] = k % 4 ? 0.0f : 1.0f;
    }
    v4d3d11.fgFeather = 0.1f;
    logStart = read_text(simqvfr::log_file()).size();
    runtime = fake_dispatch();
    LiveSettings on;
    on.fgMode = 1;
    fg::wrap_dispatch(runtime, on);
    PFN_xrVoidFunction waitImage = nullptr;
    runtime.GetInstanceProcAddr(XR_NULL_HANDLE, "xrWaitSwapchainImage", &waitImage);
    check(waitImage == reinterpret_cast<PFN_xrVoidFunction>(runtime.WaitSwapchainImage),
          "the game's own xrWaitSwapchainImage is the engine's too");

    Run run;
    run.refusals();
    printf(" the whole on WARP devices, in real time (50 Hz)\n");
    run.two_x();
    run.heavy();
    run.jumps();
    run.own_rate();
    run.made_again();
    run.picture_perfect();
    run.modes();
    run.next_session(true, false);
    run.next_session(true, true);
    run.next_session(false, false);
    run.inputs();
    run.refresh_lowered();
    run.refresh_halved();
    run.errors();
    mod->release();
    gameContext->ClearState();
    gameContext->Flush();
    gameContext.Reset();
    return test_result();
}
