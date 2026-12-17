// Assetto Corsa's mod 0.9.18, the resolve watch (src/games/ac/mod_resolve_logic.h, mod_resolve_draw.h): the keys, the
// classification of an eye's frame, the device calls' differences, the gaps and the periods, the work shares, the diff
// measure's statistics and its gate with its control; on WARP a synthetic game: a 4x scene of a catch fence (thin wires,
// partly covered pixels) against a sky of linear value 40, resolved by a tone-weighted resolve draw in most frames and by
// ResolveSubresource (a box average) in every 10th, then tone-mapped into an 8-bit final. The watch names the 10th
// frames, the diff measure (the mod's GPU pass, checked against the CPU reference) makes them stand apart from the
// ordinary frames; phase j (the game's resolve draw recorded and replayed in the ResolveSubresource's place, its constant
// buffer from the snapshot) makes their final equal the ordinary frames'; phase k (every resolve draw followed by W0's
// own box average, mod_asked_copy.cpp) makes every frame's final the box's; the control (the trial off) leaves them apart.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_asked_copy.h"
#include "games/ac/mod_resolve_draw.h"
#include "games/ac/mod_resolve_logic.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace acmod;

namespace {

bool has(const std::string& s, const char* part) {
    return s.find(part) != std::string::npos;
}

// ---- The pure parts ----

void keys() {
    const ResolveSettings off = resolve_settings(-1, -1), w = resolve_settings(1, -1), c = resolve_settings(0, 1);
    check(!off.watch && !off.capture && w.watch && !w.capture && c.watch && c.capture,
          "resolve keys: off by default; ac_resolve_watch 1 the watch; ac_resolve_capture 1 runs the watch too");
    check(resolve_watched(kResolveByRs, 100) && resolve_watched(0, 100) && !resolve_watched(kResolveByDraw, 100) &&
              !resolve_watched(kResolveByRs | kResolveByDraw, 100) && !resolve_watched(0, 0),
          "resolve watch: an eye-frame watched when its scene was drawn and the resolve draw didn't run");
    check(std::string(resolve_by_name(0)) == "neither" && std::string(resolve_by_name(1)) == "ResolveSubresource" &&
              std::string(resolve_by_name(2)) == "the resolve draw" && std::string(resolve_by_name(3)) == "both",
          "resolve watch: the kinds' names");
}

void calls() {
    ResolveCall map;
    map.kind = ResolveCallKind::Map;
    map.res = 1;
    map.w = 256;
    map.type = 4;
    map.bind = 4;
    ResolveCall clear;
    clear.kind = ResolveCallKind::ClearState;
    const std::vector<ResolveCall> before = {map, clear}, now = {map, map, map};
    const std::string d = resolve_calls_diff(now, before);
    std::printf("calls diff: %s\n", d.c_str());
    check(has(d, "+Map WRITE_DISCARD of a buffer of 256 bytes (bind 0x4) x2") && has(d, "-ClearState") &&
              has(resolve_calls_diff(before, before), "none (as the frame before: 2 calls)"),
          "resolve watch: the calls that differ from the frame before, counted both ways");
    ResolveEyeRec r;
    r.reset(5);
    r.call(map);
    r.scene_draw();  // (a scene draw: the window starts again)
    r.call(clear);
    r.frozen = true;  // (the resolve)
    r.call(map);
    check(r.calls.size() == 1 && r.calls[0].kind == ResolveCallKind::ClearState && r.sceneDraws == 1,
          "resolve watch: the window runs from the eye's last scene draw to its resolve");
}

void session() {
    ResolveSession s;
    const auto ev = [](uint64_t f, int e, double t, uint32_t work) {
        ResolveEvent x;
        x.frame = f, x.eye = e, x.s = t, x.work = work, x.by = kResolveByRs;
        return x;
    };
    s.events = {ev(600, 0, 10, kResolveWorkSummary), ev(600, 1, 10, kResolveWorkSummary),
                ev(1200, 0, 20, kResolveWorkSummary), ev(1800, 0, 30, kResolveWorkSummary)};
    s.frames = 4000;
    s.workFrames[0] = 7;
    const ResolveGaps g = resolve_gaps(s.events);
    check(g.frames == 3 && g.both == 1 && g.medianFrames == 600 && g.shortestFrames == 600 &&
              close_to(g.medianS, 10, 1e-9),
          "resolve session: distinct frames, both eyes once, the gaps' median and shortest");
    bool up = false;
    const std::string p = resolve_period_text(s.events, {600, "W0's summary"}, up);
    bool up2 = true;
    const std::string q = resolve_period_text(s.events, {7, "a period of nothing"}, up2);
    std::printf("%s\n%s\n", p.c_str(), q.c_str());
    check(up && !up2, "resolve session: frames on one residue of a period LINE UP; scattered ones don't");
    bool workUp = false;
    const std::string w = resolve_work_shares(s, workUp);
    std::printf("%s\n", w.c_str());
    check(workUp && has(w, "W0's summary 4 of 4 watched"),
          "resolve session: work present in the watched frames far "
          "above its base rate LINES UP");
}

void stats() {
    // 100 pixels: 90 unchanged, 10 brighter by 0.2 (51/255).
    std::vector<uint8_t> a(100, 100), b(100, 100), c(100, 100);
    for (int i = 0; i < 10; ++i) b[static_cast<size_t>(i)] = 151;
    const ResolveDiff d = resolve_diff_ref(a, b, c);
    check(d.ok && d.n == 100 && close_to(d.bright, 0.10, 1e-9) && close_to(d.mean, 0.02, 0.002) &&
              close_to(d.p99, 0.2, 0.002),
          "resolve diff (CPU): 10 of 100 pixels brighter by 0.2: mean 0.02, 99th percentile 0.2, brighter share 10%");
    const ResolveDiff flat = resolve_diff_ref(a, a, a);
    std::vector<ResolveDiff> ordinary(20, flat);
    check(resolve_stands_apart(d, ordinary) && !resolve_stands_apart(flat, ordinary),
          "resolve diff: a flash stands apart from still frames; a still frame doesn't");
    const std::vector<uint64_t> measured = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                            16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30};
    const std::vector<uint64_t> around = resolve_ordinary_around(10, measured, {10, 20});
    bool clean = around.size() == static_cast<size_t>(kResolveOrdinary);
    for (uint64_t f : around) clean = clean && f != 9 && f != 10 && f != 11 && f != 19 && f != 20 && f != 21;
    check(clean, "resolve diff: the ordinary frames leave out the watched frames and their neighbours");
    bool pass = false, fails = false;
    const std::string gate = resolve_gate_line(4, 4, 4, 1, pass);
    const std::string control = resolve_gate_control_line(4, 0, 1, fails);
    std::printf("%s\n%s\n", gate.c_str(), control.c_str());
    check(pass && fails && has(control, "FAIL as it must"),
          "resolve gate: PASS when the watched frames stand apart; "
          "its control FAILS as it must");
}

// ---- WARP: the synthetic game ----

const char kGame[] = R"(
cbuffer Frame : register(b0) { float4 sky; };   // the sky's colour this frame (it breathes a little)
cbuffer Weight : register(b1) { float4 k; };    // the resolve's tone weight (1: weighted; 0: a plain average)
float4 VsFull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
// The scene, per sample: wires every 8 px (column 0 half covered, column 1 fully), a rail every 16 rows (a quarter).
float4 Scene(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    uint x = (uint)p.x, y = (uint)p.y;
    bool wire = (x % 8 == 0 && s < 2) || (x % 8 == 1) || (y % 16 == 0 && s == 0);
    return wire ? float4(0.20, 0.18, 0.15, 1) : float4(sky.rgb, 1);
}
// The game's resolve: the samples weighted by 1 / (1 + k * luma), as a tone-weighted resolve does.
Texture2DMS<float4> ms : register(t0);
float4 Resolve(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    float3 sum = 0;
    float wsum = 0;
    for (uint i = 0; i < 4; ++i) {
        float3 c = ms.Load(int2(p.xy), i).rgb;
        float w = 1.0 / (1.0 + k.x * dot(c, float3(0.2126, 0.7152, 0.0722)));
        sum += c * w;
        wsum += w;
    }
    return float4(sum / wsum, 1);
}
// The post: x / (1 + x) into 8 bits.
Texture2D<float4> hdr : register(t0);
float4 Post(float4 p : SV_Position) : SV_Target {
    float3 c = hdr.Load(int3(p.xy, 0)).rgb;
    return float4(c / (1 + c), 1);
}
struct PosUv { float4 pos : SV_Position; float4 uv : TEXCOORD0; };
PosUv VsPosUv(uint id : SV_VertexID) {
    PosUv o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = float4(uv, 0, 0);
    return o;
}
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kGame, sizeof(kGame) - 1, "ac_resolve_game", nullptr, nullptr, entry, profile, 0, 0, &code,
                          &errors))) {
        if (errors) std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    return std::vector<uint8_t>(p, p + code->GetBufferSize());
}

struct Game {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    static constexpr UINT W = 192, H = 128;
    ComPtr<ID3D11VertexShader> vsFull, vsPosUv;
    ComPtr<ID3D11PixelShader> scenePs, resolvePs, postPs;
    ComPtr<ID3D11Texture2D> scene, hdr, fin;
    ComPtr<ID3D11RenderTargetView> sceneRtv, hdrRtv, finRtv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, hdrSrv, finSrv;
    ComPtr<ID3D11Buffer> frameCb, weightCb;
    ComPtr<ID3D11RasterizerState> raster;
    bool make() {
        const auto vs = [&](const char* e, ComPtr<ID3D11VertexShader>& out) {
            const std::vector<uint8_t> b = compile(e, "vs_5_0");
            return !b.empty() && SUCCEEDED(d->CreateVertexShader(b.data(), b.size(), nullptr, &out));
        };
        const auto ps = [&](const char* e, ComPtr<ID3D11PixelShader>& out) {
            const std::vector<uint8_t> b = compile(e, "ps_5_0");
            return !b.empty() && SUCCEEDED(d->CreatePixelShader(b.data(), b.size(), nullptr, &out));
        };
        const auto tex = [&](DXGI_FORMAT f, UINT samples, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11RenderTargetView>& r,
                             ComPtr<ID3D11ShaderResourceView>& s) {
            const D3D11_TEXTURE2D_DESC td = {
                W, H, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                0, 0};
            return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t)) &&
                   SUCCEEDED(d->CreateRenderTargetView(t.Get(), nullptr, &r)) &&
                   SUCCEEDED(d->CreateShaderResourceView(t.Get(), nullptr, &s));
        };
        const D3D11_BUFFER_DESC cb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_RASTERIZER_DESC rs = {};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.MultisampleEnable = TRUE;
        return vs("VsFull", vsFull) && vs("VsPosUv", vsPosUv) && ps("Scene", scenePs) && ps("Resolve", resolvePs) &&
               ps("Post", postPs) && tex(DXGI_FORMAT_R16G16B16A16_FLOAT, 4, scene, sceneRtv, sceneSrv) &&
               tex(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, hdr, hdrRtv, hdrSrv) &&
               tex(DXGI_FORMAT_R8G8B8A8_UNORM, 1, fin, finRtv, finSrv) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &frameCb)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &weightCb)) && SUCCEEDED(d->CreateRasterizerState(&rs, &raster));
    }
    void pass(ID3D11RenderTargetView* rtv, ID3D11VertexShader* v, ID3D11PixelShader* p, ID3D11ShaderResourceView* in) {
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        c->RSSetViewports(1, &vp);
        c->RSSetState(raster.Get());
        c->IASetInputLayout(nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->OMSetRenderTargets(1, &rtv, nullptr);
        c->VSSetShader(v, nullptr, 0);
        c->PSSetShader(p, nullptr, 0);
        c->PSSetShaderResources(0, 1, &in);
        ID3D11Buffer* cbs[2] = {frameCb.Get(), weightCb.Get()};
        c->PSSetConstantBuffers(0, 2, cbs);
        c->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
        c->OMSetRenderTargets(0, nullptr, nullptr);
    }
    void scene_of(int frame) {
        const float b = 40.0f + 0.6f * std::sin(0.7f * static_cast<float>(frame));
        const float sky[4] = {0.9f * b, b, 1.1f * b, 1};
        c->UpdateSubresource(frameCb.Get(), 0, nullptr, sky, 0, 0);
        const float k[4] = {1, 0, 0, 0};
        c->UpdateSubresource(weightCb.Get(), 0, nullptr, k, 0, 0);
        pass(sceneRtv.Get(), vsFull.Get(), scenePs.Get(), nullptr);
    }
    void resolve_draw() { pass(hdrRtv.Get(), vsPosUv.Get(), resolvePs.Get(), sceneSrv.Get()); }
    void post() { pass(finRtv.Get(), vsFull.Get(), postPs.Get(), hdrSrv.Get()); }
};

std::vector<uint8_t> read_tex(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* t, UINT bpp) {
    D3D11_TEXTURE2D_DESC td = {};
    t->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> s;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &s))) return {};
    c->CopyResource(s.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    std::vector<uint8_t> out(static_cast<size_t>(td.Width) * td.Height * bpp);
    for (UINT y = 0; y < td.Height; ++y)
        std::memcpy(&out[static_cast<size_t>(y) * td.Width * bpp],
                    static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, static_cast<size_t>(td.Width) * bpp);
    c->Unmap(s.Get(), 0);
    return out;
}

// The largest and mean channel difference of two RGBA8 pictures, in 8-bit steps.
void picture_diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int& worst, double& mean) {
    worst = 0;
    mean = 0;
    if (a.size() != b.size() || a.empty()) {
        worst = 255;
        return;
    }
    double sum = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (i % 4 == 3) continue;
        const int dd = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        worst = (std::max)(worst, dd);
        sum += dd;
    }
    mean = sum / (a.size() * 3 / 4);
}

enum class Trial { Off, J, K };

struct Run {
    std::vector<std::vector<uint8_t>> finals;  // each frame's final (RGBA8)
    std::vector<uint64_t> watched;             // the frames the watch named
    std::vector<ResolveDiff> diff;             // the GPU diff measure of each frame with both neighbours (else !ok)
    bool cpuMatches = true;                    // the GPU measure against the CPU reference on the lumas
    uint64_t handled = 0, failed = 0;
};

// `frames` frames of the game; ResolveSubresource in every 10th (frame % 10 == 9); the trial as given.
Run run(ID3D11Device* d, ID3D11DeviceContext* c, Game& g, int frames, Trial trial) {
    Run out;
    ResolveDraw draw;
    AskedCopies box;
    box.set_device(d);
    ResolveGameState state;
    check(draw.tools(d), "the watch's GPU tools on WARP");
    ComPtr<ID3D11Texture2D> luma[3];
    ComPtr<ID3D11RenderTargetView> lumaRtv[3];
    ComPtr<ID3D11ShaderResourceView> lumaSrv[3];
    for (int i = 0; i < 3; ++i) {
        const D3D11_TEXTURE2D_DESC ld = {Game::W,
                                         Game::H,
                                         1,
                                         1,
                                         DXGI_FORMAT_R8_UNORM,
                                         {1, 0},
                                         D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                         0,
                                         0};
        d->CreateTexture2D(&ld, nullptr, &luma[i]);
        d->CreateRenderTargetView(luma[i].Get(), nullptr, &lumaRtv[i]);
        d->CreateShaderResourceView(luma[i].Get(), nullptr, &lumaSrv[i]);
    }
    std::vector<std::vector<uint8_t>> lumas;
    ComPtr<ID3D11RenderTargetView> hdrRtv = g.hdrRtv;
    out.diff.assign(static_cast<size_t>(frames), ResolveDiff());
    for (int f = 0; f < frames; ++f) {
        ResolveEyeRec r;
        r.reset(static_cast<uint64_t>(f));
        g.scene_of(f);
        r.scene_draw();
        const bool rs = f % 10 == 9;
        if (rs) {
            r.by |= kResolveByRs;
            if (trial == Trial::J && state.valid && draw.replay(c, state, hdrRtv.Get(), Game::W, Game::H))
                ++out.handled;
            else {
                out.failed += trial == Trial::J ? 1 : 0;
                c->ResolveSubresource(g.hdr.Get(), 0, g.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
            }
        } else {
            g.resolve_draw();
            // (the record right after the draw, its state still bound, as the mod's draw_after)
            const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(Game::W), static_cast<float>(Game::H), 0, 1};
            c->RSSetViewports(1, &vp);
            ID3D11RenderTargetView* rt = g.hdrRtv.Get();
            c->OMSetRenderTargets(1, &rt, nullptr);
            c->PSSetShader(g.resolvePs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* in = g.sceneSrv.Get();
            c->PSSetShaderResources(0, 1, &in);
            ID3D11Buffer* cbs[2] = {g.frameCb.Get(), g.weightCb.Get()};
            c->PSSetConstantBuffers(0, 2, cbs);
            resolve_record(d, c, g.scene.Get(), static_cast<uint64_t>(f), state);
            ID3D11ShaderResourceView* none = nullptr;
            c->PSSetShaderResources(0, 1, &none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            r.by |= kResolveByDraw;
            if (trial == Trial::K) {
                std::string why;
                if (box.resolve_part(c, g.hdr.Get(), 0, g.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Game::W,
                                     Game::H, why))
                    ++out.handled;
                else
                    ++out.failed;
            }
            // The live weight changed after the record: the replay must use its snapshot (k 1), not this.
            const float k0[4] = {0, 0, 0, 0};
            c->UpdateSubresource(g.weightCb.Get(), 0, nullptr, k0, 0, 0);
        }
        g.post();
        if (resolve_watched(r.by, r.sceneDraws)) out.watched.push_back(static_cast<uint64_t>(f));
        out.finals.push_back(read_tex(d, c, g.fin.Get(), 4));
        draw.luma(c, g.finSrv.Get(), lumaRtv[f % 3].Get(), Game::W, Game::H);
        lumas.push_back(read_tex(d, c, luma[f % 3].Get(), 1));
        if (f >= 2) {
            ID3D11Buffer* st = draw.diff(c, lumaSrv[(f - 2) % 3].Get(), lumaSrv[(f - 1) % 3].Get(),
                                         lumaSrv[f % 3].Get(), Game::W, Game::H);
            std::vector<uint32_t> v;
            if (st && ResolveDraw::read(c, st, kResolveBins + 1, v, true)) {
                const ResolveDiff gpu = resolve_diff_of(v.data(), v[kResolveBins], Game::W * Game::H);
                const ResolveDiff cpu =
                    resolve_diff_ref(lumas[static_cast<size_t>(f - 2)], lumas[static_cast<size_t>(f - 1)],
                                     lumas[static_cast<size_t>(f)]);
                out.diff[static_cast<size_t>(f - 1)] = gpu;
                out.cpuMatches = out.cpuMatches && gpu.ok && cpu.ok && close_to(gpu.mean, cpu.mean, 2e-4) &&
                                 close_to(gpu.p99, cpu.p99, 2.0 / kResolveBins) &&
                                 close_to(gpu.bright, cpu.bright, 1e-3);
            }
            draw.recycle(st);
        }
    }
    state.release();
    return out;
}

// The watched frames' diff lines and the gate (as the mod's resolve_diff_lines), its control.
void judge(const Run& r, const char* name, size_t& apart, size_t& controlApart, size_t& judged) {
    apart = controlApart = judged = 0;
    std::vector<uint64_t> measured;
    for (size_t f = 0; f < r.diff.size(); ++f)
        if (r.diff[f].ok) measured.push_back(f);
    for (uint64_t w : r.watched) {
        if (w >= r.diff.size() || !r.diff[w].ok) continue;
        std::vector<ResolveDiff> ordinary;
        for (uint64_t f : resolve_ordinary_around(w, measured, r.watched)) ordinary.push_back(r.diff[f]);
        const bool a = resolve_stands_apart(r.diff[w], ordinary);
        apart += a ? 1 : 0;
        if (w == r.watched.front())
            std::printf("[%s] %s\n", name, resolve_diff_line(w, 0, kResolveByRs, r.diff[w], ordinary, 1).c_str());
        if (ordinary.size() >= 2) {
            const std::vector<ResolveDiff> rest(ordinary.begin() + 1, ordinary.end());
            ++judged;
            controlApart += resolve_stands_apart(ordinary.front(), rest) ? 1 : 0;
        }
    }
}

void warp() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device");
        return;
    }
    Game g;
    g.d = device.Get();
    g.c = context.Get();
    check(g.make(), "the synthetic game (a 4x fence against a sky of 40, a tone-weighted resolve, a post)");
    const int frames = 40;
    const Run off = run(device.Get(), context.Get(), g, frames, Trial::Off);
    const Run j = run(device.Get(), context.Get(), g, frames, Trial::J);
    const Run k = run(device.Get(), context.Get(), g, frames, Trial::K);

    // The watch names the ResolveSubresource frames.
    const std::vector<uint64_t> want = {9, 19, 29, 39};
    char what[600];
    std::snprintf(what, sizeof(what),
                  "ac_resolve gate offline-watch: frames=%d watched=%zu (%llu %llu %llu %llu) -> %s", frames,
                  off.watched.size(), off.watched.size() > 0 ? static_cast<unsigned long long>(off.watched[0]) : 0ull,
                  off.watched.size() > 1 ? static_cast<unsigned long long>(off.watched[1]) : 0ull,
                  off.watched.size() > 2 ? static_cast<unsigned long long>(off.watched[2]) : 0ull,
                  off.watched.size() > 3 ? static_cast<unsigned long long>(off.watched[3]) : 0ull,
                  off.watched == want ? "PASS" : "CHECK (not the ResolveSubresource frames)");
    std::printf("%s\n", what);
    check(off.watched == want, what);
    check(off.cpuMatches && j.cpuMatches && k.cpuMatches,
          "the diff measure on WARP (luma, histogram) matches the CPU reference on the same lumas");

    // The diff measure: the watched frames stand apart (39 has no frame after it: measured 9, 19, 29).
    size_t apart = 0, controlApart = 0, judged = 0;
    judge(off, "trial off", apart, controlApart, judged);
    std::snprintf(what, sizeof(what),
                  "ac_resolve gate offline-diff: trial off: watched frames measured 3, standing apart %zu -> %s", apart,
                  apart == 3 ? "PASS" : "CHECK");
    std::printf("%s\n", what);
    check(apart == 3, what);
    std::snprintf(what, sizeof(what),
                  "ac_resolve gate offline-diff control: ordinary frames judged %zu, standing apart %zu -> %s", judged,
                  controlApart, judged > 0 && controlApart == 0 ? "FAIL as it must" : "CHECK");
    std::printf("%s\n", what);
    check(judged > 0 && controlApart == 0, what);

    // The control (the trial off): the watched frames' final differs from the ordinary way (the tone-weighted resolve,
    // phase j's frames are that); fence pixels flash bright.
    int worst = 0;
    double mean = 0;
    picture_diff(off.finals[9], j.finals[9], worst, mean);
    std::snprintf(
        what, sizeof(what),
        "ac_resolve gate offline-trial control: the trial off: frame 9 (ResolveSubresource) against the game's "
        "resolve: worst %d, mean %.2f 8-bit steps -> %s",
        worst, mean, worst >= 32 ? "FAIL as it must (the box flashes the fence)" : "CHECK (no flash)");
    std::printf("%s\n", what);
    check(worst >= 32, what);

    // Phase j: the watched frames' final as the ordinary frames' (the same frame drawn the usual way: phase k's frame 8
    // isn't it; frame 9 with the resolve draw is what j makes, so compare j's frame 9 with a render of frame 9 drawn).
    size_t jApart = 0, jc = 0, jj = 0;
    judge(j, "phase j", jApart, jc, jj);
    // The usual-way reference of the watched frames: rerun those frames with the draw (frame f % 10 == 9 drawn).
    int jWorst = 0;
    double jMean = 0;
    {
        // (frame 18 vs 19 differ only by the sky's breathing; the ordinary-frame bound is set by frame 19 drawn: render it)
        g.scene_of(19);
        g.resolve_draw();
        g.post();
        const std::vector<uint8_t> drawn19 = read_tex(device.Get(), context.Get(), g.fin.Get(), 4);
        picture_diff(j.finals[19], drawn19, jWorst, jMean);
    }
    std::snprintf(what, sizeof(what),
                  "ac_resolve gate offline-j: phase j: %llu ResolveSubresource frames done with the game's resolve "
                  "draw (%llu not); frame 19 against the same frame resolved by the draw: worst %d, mean %.3f 8-bit "
                  "steps; watched frames standing apart %zu -> %s",
                  static_cast<unsigned long long>(j.handled), static_cast<unsigned long long>(j.failed), jWorst, jMean,
                  jApart, j.handled == 4 && jWorst <= 1 && jApart == 0 ? "PASS" : "CHECK");
    std::printf("%s\n", what);
    check(j.handled == 4 && j.failed == 0 && jWorst <= 1 && jApart == 0, what);

    // Phase k: every frame's final is the box's (the ResolveSubresource frames' look).
    int kWorst = 0;
    double kMean = 0;
    {
        g.scene_of(18);
        context->ResolveSubresource(g.hdr.Get(), 0, g.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
        g.post();
        const std::vector<uint8_t> box18 = read_tex(device.Get(), context.Get(), g.fin.Get(), 4);
        picture_diff(k.finals[18], box18, kWorst, kMean);
    }
    int kvsDraw = 0;
    double kvsDrawMean = 0;
    picture_diff(k.finals[18], off.finals[18], kvsDraw, kvsDrawMean);
    std::snprintf(
        what, sizeof(what),
        "ac_resolve gate offline-k: phase k: %llu resolve draws followed by the box average (%llu not); frame "
        "18 against its hardware box resolve: worst %d, mean %.3f; against the trial off's (the game's "
        "resolve): worst %d -> %s",
        static_cast<unsigned long long>(k.handled), static_cast<unsigned long long>(k.failed), kWorst, kMean, kvsDraw,
        k.handled == 36 && kWorst <= 1 && kvsDraw >= 32 ? "PASS" : "CHECK");
    std::printf("%s\n", what);
    check(k.handled == 36 && k.failed == 0 && kWorst <= 1 && kvsDraw >= 32, what);

    // The tone-weighted resolve against the box on a fence pixel: the lead's arithmetic (sky 40, wire 0.2).
    const std::vector<uint8_t>& a = off.finals[18];
    const std::vector<uint8_t>& b = off.finals[19];
    const size_t px = (static_cast<size_t>(5) * Game::W + 8) * 4;  // (column 8: a half-covered wire)
    std::printf("a half-covered wire's final green: the game's resolve %u, the box %u (the sky %u)\n", a[px + 1],
                b[px + 1], a[(static_cast<size_t>(5) * Game::W + 4) * 4 + 1]);
    check(b[px + 1] > a[px + 1] + 40, "the box average turns a half-covered wire near the sky's brightness");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    keys();
    calls();
    session();
    stats();
    warp();
    return test_result();
}
