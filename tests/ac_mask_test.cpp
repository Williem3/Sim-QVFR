// Assetto Corsa's mod 0.9.5, the focus mask and phase 7's gate lines (src/games/ac/mod_mask_logic.h, mod_mask_draw.h,
// mod_gate_logic.h): the mask's vertices placed into the room, its scissor never in the eye's part, the "compare not as
// assumed" skip, the shape's map and the check's maths (lost, misplaced, saved, and the control that must fail), W3's
// cells cut to the shape; on WARP the core's own mesh (quad/focus_mask.h, what SqvfrHost::focus_mask_mesh hands a mod)
// drawn into a widened 4x depth with every state the game had put back and the eye's part untouched, then read back as
// the run's check reads it; the gate's lines (backends and its control, refusal, sweep, restart, cost with the stock
// numbers' file).
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_gate_logic.h"
#include "games/ac/mod_mask_draw.h"
#include "games/ac/mod_mask_logic.h"
#include "games/ac/mod_upscale_logic.h"
#include "quad/focus_mask.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace acmod;

namespace {

bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

void placement() {
    const float fv[4] = {1008, 0, 600, 500};  // beside a 1000-wide eye, the gap 8
    float x, y;
    mask_vertex_pixel(-1, 1, fv, x, y);
    bool ok = x == 1008 && y == 0;
    mask_vertex_pixel(1, -1, fv, x, y);
    ok = ok && x == 1608 && y == 500;
    mask_vertex_pixel(0, 0, fv, x, y);
    ok = ok && x == 1308 && y == 250;
    check(ok, "mask: clip space onto the focus viewport (top-left, bottom-right, centre)");
    long r[4];
    check(mask_scissor(fv, 1000, r) && r[0] == 1008 && r[1] == 0 && r[2] == 1608 && r[3] == 500,
          "mask: the scissor is the focus viewport, right of the eye's part");
    const float inEye[4] = {900, 0, 600, 500};
    check(!mask_scissor(inEye, 1000, r), "mask: a viewport reaching into the eye's part is refused");
}

void visible_fold() {
    SqvfrFocusArea a = {};
    a.size = static_cast<uint32_t>(offsetof(SqvfrFocusArea, visible));  // (an older struct: no `visible`)
    a.radius = 0.4f;
    a.points = 0;
    const float shown[4] = {0.1f, 0, 0.85f, 1};
    const SqvfrFocusArea b = mask_area_with_visible(a, shown);
    check(b.size == sizeof(SqvfrFocusArea) && b.radius == 0.4f && b.visible[0] == 0.1f && b.visible[2] == 0.85f &&
              b.visible[3] == 1,
          "mask: qvfr_set_focus_visible's part of the box folded into the area asked for (a whole struct)");
}

void compare_rule() {
    check(mask_at(true, false, 2) == MaskAt::Draw && mask_at(true, false, 4) == MaskAt::Draw,
          "mask: LESS and LESS_EQUAL: drawn (the mask at the nearest depth, 0)");
    check(mask_at(true, false, 5) == MaskAt::Skip && mask_at(true, false, 7) == MaskAt::Skip &&
              mask_at(true, false, 8) == MaskAt::Skip && mask_at(true, false, 3) == MaskAt::Skip,
          "mask: GREATER, GREATER_EQUAL, ALWAYS, EQUAL: the pass left unmasked (a reversed depth would need 1)");
    check(mask_at(false, false, 2) == MaskAt::Later && mask_at(true, true, 2) == MaskAt::Later,
          "mask: a draw without the depth test, or a read-only depth: wait for the next");
}

// A mesh covering the box's left quarter (clip x -1..-0.5), as two triangles.
std::vector<float> left_quarter() { return {-1, 1, -0.5f, 1, -0.5f, -1, -1, 1, -0.5f, -1, -1, -1}; }

void maps_and_judge() {
    const MaskMap m = mask_map(left_quarter());
    check(m.touches(0.0, 0.0, 0.1, 0.1) && m.touches(0.2, 0.5, 0.24, 0.6) && !m.touches(0.3, 0.0, 1.0, 1.0),
          "mask map: the left quarter touched, the rest not (one cell of growth)");
    // The shape: everything but the left quarter (outside = the left quarter); the plan the same. A 64 x 32 view, 8-texel
    // cells: 8 x 4 cells, the left two columns masked.
    MaskCells c;
    c.fw = 64;
    c.fh = 32;
    c.cell = 8;
    c.gw = 8;
    c.gh = 4;
    c.masked.assign(32, 0);
    c.texels.assign(32, 64);
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 2; ++x)
            c.masked[y * 8 + x] = 64;
    const MaskCellGrid grid = mask_cell_grid(left_quarter(), 64, 32, 8);
    MaskJudge j = mask_judge(c, grid, grid);
    check(j.lost == 0 && j.misplaced == 0 && j.control == 8 && close_to(j.saved(), 0.25, 1e-9) && j.inside > 0,
          "mask judge: a mask where planned: saved 25%, nothing lost, nothing misplaced; the control sees 8 cells");
    c.masked[3 * 8 + 6] = 10;  // a masked cell well inside the shape
    j = mask_judge(c, grid, grid);
    check(j.lost == 1 && j.misplaced == 1, "mask judge: a masked cell inside the shape: lost and misplaced");
}

void gate_mask() {
    MaskTally t;
    t.offered = t.on = true;
    t.vertices = 288;
    t.planned = 0.08;
    t.shape = "a box rounded 50%";
    t.passes = 200;
    t.reads = 4;
    t.sum.texels = 1000;
    t.sum.maskedTexels = 80;
    t.sum.control = 12;
    t.comparesPass = 4;
    bool pass = false;
    std::string l = mask_gate(t, pass);
    check(pass && has(l, "ac gate mask: saved=8.0 ") && has(l, " lost=0 ") && has(l, "-> PASS"), l.c_str());
    bool failed = false;
    l = mask_gate_control(t, failed);
    check(failed && has(l, "ac gate mask control: lost=12 ") && has(l, "-> FAIL as it must"), l.c_str());
    MaskTally bad = t;
    bad.sum.lost = 3;
    l = mask_gate(bad, pass);
    check(!pass && has(l, "lost=3") && has(l, "-> CHECK (3 cells inside the shape masked"), l.c_str());
    MaskTally box = t;
    box.vertices = 0;
    box.passes = box.reads = 0;
    box.sum = MaskJudge();
    l = mask_gate(box, pass);
    bool failed2 = true;
    const std::string c2 = mask_gate_control(box, failed2);
    check(!pass && has(l, "nothing to mask") && !failed2 && has(c2, "CHECK (no read"), (l + " / " + c2).c_str());
    MaskTally skipped = t;
    skipped.passes = 0;
    skipped.skipped = 40;
    l = mask_gate(skipped, pass);
    check(!pass && has(l, "depth compare isn't LESS"), l.c_str());
}

void restrict_cells() {
    const MaskMap m = mask_map(left_quarter());
    // A 10 x 4 grid of 4-pixel cells from eye pixel (100, 50); the focus rectangle 100,50 40x16 on the eye.
    std::vector<W3Cell> g(40);
    for (W3Cell& c : g)
        c.av = c.bv = 1;
    const int32_t origin[2] = {100, 50};
    const float f[4] = {100, 50, 40, 16};
    const uint64_t cut = mask_restrict_cells(g.data(), 10, 4, origin, 4, f, m);
    bool leftOut = true, rightIn = true;
    for (uint32_t y = 0; y < 4; ++y) {
        leftOut = leftOut && g[y * 10].bv == 0 && g[y * 10 + 2].bv == 0;  // u 0..0.1, 0.2..0.3 (one cell of growth)
        rightIn = rightIn && g[y * 10 + 5].bv == 1 && g[y * 10 + 9].bv == 1;
    }
    check(cut == 12 && leftOut && rightIn, "W3 while masked: the cells touching the left quarter left out, the rest kept");
    check(mask_restrict_cells(g.data(), 10, 4, origin, 4, f, MaskMap()) == 0, "W3 without a mask: nothing left out");
}

// 0.9.17: a UAV the game bound to the output merger beside its targets (OMSetRenderTargetsAndUnorderedAccessViews) is
// still bound after the mask's draw and its check's read (each puts the game's targets back): before 0.9.17 their
// OMSetRenderTargets dropped it for the rest of the pass.
void warp_uav_kept() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> c;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                                 nullptr, &c))) {
        check(false, "a WARP device (the UAV case)");
        return;
    }
    const UINT W = 128, H = 64;
    D3D11_TEXTURE2D_DESC td = {W,
                               H,
                               1,
                               1,
                               DXGI_FORMAT_R32_TYPELESS,
                               {4, 0},
                               D3D11_USAGE_DEFAULT,
                               D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                               0,
                               0};
    D3D11_TEXTURE2D_DESC cd = {
        W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {4, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    const D3D11_BUFFER_DESC ub = {
        256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16};
    ComPtr<ID3D11Texture2D> depth, colour;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Buffer> buf;
    ComPtr<ID3D11UnorderedAccessView> uav;
    const bool made = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &depth)) &&
                      SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
                      SUCCEEDED(device->CreateShaderResourceView(depth.Get(), &sd, &srv)) &&
                      SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &colour)) &&
                      SUCCEEDED(device->CreateRenderTargetView(colour.Get(), nullptr, &rtv)) &&
                      SUCCEEDED(device->CreateBuffer(&ub, nullptr, &buf)) &&
                      SUCCEEDED(device->CreateUnorderedAccessView(buf.Get(), nullptr, &uav));
    if (!made) {
        check(false, "WARP: the UAV case's targets made");
        return;
    }
    ID3D11UnorderedAccessView* u = uav.Get();
    c->OMSetRenderTargetsAndUnorderedAccessViews(1, rtv.GetAddressOf(), dsv.Get(), 1, 1, &u, nullptr);
    simqvfr::FocusArea area;
    area.radius = 0.5f;
    area.aspect = 1.0f;
    const std::vector<float> mesh = simqvfr::focus_mask_mesh(area, simqvfr::focus_mask_margin(0, 48, 48));
    MaskDraw m;
    const float fv[4] = {72, 0, 48, 48};
    const long r[4] = {72, 0, 120, 48};
    const bool drawn = m.tools(device.Get()) && m.upload(c.Get(), mesh) && m.draw(c.Get(), dsv.Get(), fv, r);
    const auto bound = [&](ComPtr<ID3D11RenderTargetView>& rt, ComPtr<ID3D11UnorderedAccessView>& ua) {
        rt.Reset();
        ua.Reset();
        ID3D11DepthStencilView* d = nullptr;
        c->OMGetRenderTargetsAndUnorderedAccessViews(1, rt.GetAddressOf(), &d, 1, 1, ua.GetAddressOf());
        if (d) d->Release();
    };
    ComPtr<ID3D11RenderTargetView> rt1, rt2;
    ComPtr<ID3D11UnorderedAccessView> ua1, ua2;
    bound(rt1, ua1);
    MaskCells shape;
    ID3D11Texture2D* st = drawn ? m.count(c.Get(), srv.Get(), fv, 8, shape) : nullptr;
    bound(rt2, ua2);
    if (st) st->Release();
    char what[200];
    std::snprintf(what, sizeof(what),
                  "WARP: the game's output-merger UAV kept by the mask's draw (%s) and its check's read "
                  "(%s), its target too",
                  ua1.Get() == uav.Get() ? "kept" : "DROPPED", ua2.Get() == uav.Get() ? "kept" : "DROPPED");
    check(drawn && st && ua1.Get() == uav.Get() && ua2.Get() == uav.Get() && rt1.Get() == rtv.Get() &&
              rt2.Get() == rtv.Get(),
          what);
}

// On WARP: the core's mesh for a rounded box into the room of a widened 4x depth, the game's state put back, the eye's
// part untouched, read back by the check.
void warp_draw() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> c;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &c))) {
        check(false, "a WARP device");
        return;
    }
    const UINT eyeW = 256, eyeH = 192, fw = 160, fh = 128, W = eyeW + 8 + fw;
    D3D11_TEXTURE2D_DESC td = {W, eyeH, 1, 1, DXGI_FORMAT_R32_TYPELESS, {4, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> srv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    D3D11_TEXTURE2D_DESC cd = {W, eyeH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {4, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> colour;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool ok = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &depth)) &&
              SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
              SUCCEEDED(device->CreateShaderResourceView(depth.Get(), &sd, &srv)) &&
              SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &colour)) &&
              SUCCEEDED(device->CreateRenderTargetView(colour.Get(), nullptr, &rtv));
    // The game's state at its first scene draw: its shaders, layout, buffer, viewports, scissors and states.
    static const char kGame[] = "float4 VS(float3 p : POSITION) : SV_Position { return float4(p, 1); }\n"
                                "float4 PS() : SV_Target { return 1; }\n";
    ComPtr<ID3DBlob> vsb, psb;
    ok = ok && SUCCEEDED(D3DCompile(kGame, sizeof(kGame) - 1, "game", nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vsb, nullptr)) &&
         SUCCEEDED(D3DCompile(kGame, sizeof(kGame) - 1, "game", nullptr, nullptr, "PS", "ps_4_0", 0, 0, &psb, nullptr));
    ComPtr<ID3D11VertexShader> gvs;
    ComPtr<ID3D11PixelShader> gps;
    ComPtr<ID3D11InputLayout> glayout;
    ComPtr<ID3D11Buffer> gvb;
    ComPtr<ID3D11RasterizerState> grs;
    ComPtr<ID3D11DepthStencilState> gds;
    ComPtr<ID3D11BlendState> gbs;
    const D3D11_INPUT_ELEMENT_DESC el = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    const D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_BACK;
    rd.FrontCounterClockwise = TRUE;
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    D3D11_BLEND_DESC bld = {};
    bld.RenderTarget[0].RenderTargetWriteMask = 0x7;
    ok = ok && SUCCEEDED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &gvs)) &&
         SUCCEEDED(device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &gps)) &&
         SUCCEEDED(device->CreateInputLayout(&el, 1, vsb->GetBufferPointer(), vsb->GetBufferSize(), &glayout)) &&
         SUCCEEDED(device->CreateBuffer(&bd, nullptr, &gvb)) && SUCCEEDED(device->CreateRasterizerState(&rd, &grs)) &&
         SUCCEEDED(device->CreateDepthStencilState(&dsd, &gds)) && SUCCEEDED(device->CreateBlendState(&bld, &gbs));
    if (!ok) {
        check(false, "WARP: the targets and the game's state made");
        return;
    }
    c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    const UINT stride = 12, offset = 4;
    c->IASetInputLayout(glayout.Get());
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c->IASetVertexBuffers(0, 1, gvb.GetAddressOf(), &stride, &offset);
    c->VSSetShader(gvs.Get(), nullptr, 0);
    c->PSSetShader(gps.Get(), nullptr, 0);
    c->RSSetState(grs.Get());
    const D3D11_VIEWPORT gvp[2] = {{0, 0, static_cast<float>(eyeW), static_cast<float>(eyeH), 0, 1},
                                   {264, 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1}};
    c->RSSetViewports(2, gvp);
    const D3D11_RECT gsc[2] = {{1, 2, 200, 150}, {270, 3, 300, 100}};
    c->RSSetScissorRects(2, gsc);
    c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
    c->OMSetDepthStencilState(gds.Get(), 3);
    const float gf[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    c->OMSetBlendState(gbs.Get(), gf, 0x5u);

    // The core's mesh for a box rounded 50%, its margin 4 texels (what focus_mask_mesh hands the mod), and margin 0.
    simqvfr::FocusArea area;
    area.radius = 0.5f;
    area.aspect = static_cast<float>(fw) / static_cast<float>(fh);
    const std::vector<float> mesh = simqvfr::focus_mask_mesh(area, simqvfr::focus_mask_margin(4, fw, fh));
    const std::vector<float> shape = simqvfr::focus_mask_mesh(area, simqvfr::focus_mask_margin(0, fw, fh));
    MaskDraw m;
    const float fv[4] = {static_cast<float>(eyeW + 8), 0, static_cast<float>(fw), static_cast<float>(fh)};
    long r[4];
    ok = m.tools(device.Get()) && m.upload(c.Get(), mesh) && mask_scissor(fv, eyeW, r) && m.draw(c.Get(), dsv.Get(), fv, r);
    check(ok && m.vertices() == mesh.size() / 2, "WARP: the core's rounded-box mesh drawn into the room");

    // Everything the game had, as it had it.
    ComPtr<ID3D11InputLayout> l2;
    D3D11_PRIMITIVE_TOPOLOGY topo2;
    ComPtr<ID3D11Buffer> vb2;
    UINT st2 = 0, of2 = 0;
    ComPtr<ID3D11VertexShader> vs2;
    ComPtr<ID3D11PixelShader> ps2;
    ComPtr<ID3D11RasterizerState> rs2;
    D3D11_VIEWPORT vp2[16] = {};
    UINT nvp = 16;
    D3D11_RECT sc2[16] = {};
    UINT nsc = 16;
    ComPtr<ID3D11RenderTargetView> rtv2;
    ComPtr<ID3D11DepthStencilView> dsv2;
    ComPtr<ID3D11DepthStencilState> ds2;
    UINT ref2 = 0;
    ComPtr<ID3D11BlendState> bs2;
    float f2[4] = {};
    UINT mask2 = 0;
    c->IAGetInputLayout(&l2);
    c->IAGetPrimitiveTopology(&topo2);
    c->IAGetVertexBuffers(0, 1, &vb2, &st2, &of2);
    c->VSGetShader(&vs2, nullptr, nullptr);
    c->PSGetShader(&ps2, nullptr, nullptr);
    c->RSGetState(&rs2);
    c->RSGetViewports(&nvp, vp2);
    c->RSGetScissorRects(&nsc, sc2);
    c->OMGetRenderTargets(1, &rtv2, &dsv2);
    c->OMGetDepthStencilState(&ds2, &ref2);
    c->OMGetBlendState(&bs2, f2, &mask2);
    check(l2 == glayout && topo2 == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP && vb2 == gvb && st2 == 12 && of2 == 4 &&
              vs2 == gvs && ps2 == gps && rs2 == grs && nvp == 2 && std::memcmp(vp2, gvp, sizeof(gvp)) == 0 &&
              nsc == 2 && std::memcmp(sc2, gsc, sizeof(gsc)) == 0 && rtv2 == rtv && dsv2 == dsv && ds2 == gds &&
              ref2 == 3 && bs2 == gbs && std::memcmp(f2, gf, sizeof(gf)) == 0 && mask2 == 0x5u,
          "WARP: every state the mask changed put back (shaders, layout, buffer, viewports, scissors, targets, states)");

    // The check's read over the focus viewport, and over the eye's part (nothing there).
    MaskCells room, eye;
    ID3D11Texture2D* sRoom = m.count(c.Get(), srv.Get(), fv, 8, room);
    const float eyeRect[4] = {0, 0, static_cast<float>(eyeW + 8), static_cast<float>(eyeH)};
    ID3D11Texture2D* sEye = m.count(c.Get(), srv.Get(), eyeRect, 8, eye);
    ComPtr<ID3D11RenderTargetView> rtv3;
    ComPtr<ID3D11DepthStencilView> dsv3;
    c->OMGetRenderTargets(1, &rtv3, &dsv3);
    check(rtv3 == rtv && dsv3 == dsv, "WARP: the check's read puts the pass's targets back (taken off for the read)");
    ok = sRoom && sEye && MaskDraw::read(c.Get(), sRoom, room, true) && MaskDraw::read(c.Get(), sEye, eye, true);
    uint64_t eyeMasked = 0;
    for (uint32_t v : eye.masked)
        eyeMasked += v;
    const MaskJudge j = mask_judge(room, mask_cell_grid(shape, fw, fh, 8), mask_cell_grid(mesh, fw, fh, 8));
    const double planned = simqvfr::focus_mask_share(area, fw, fh, 4);
    char what[260];
    std::snprintf(what, sizeof(what),
                  "WARP: the read: %.1f%% of the focus view masked (the core planned %.1f%%), %llu of %llu inside cells "
                  "lost, %llu misplaced; the eye's part and the gap %llu texels masked",
                  100 * j.saved(), 100 * planned, static_cast<unsigned long long>(j.lost),
                  static_cast<unsigned long long>(j.inside), static_cast<unsigned long long>(j.misplaced),
                  static_cast<unsigned long long>(eyeMasked));
    check(ok && j.lost == 0 && j.misplaced == 0 && j.inside > 100 && j.saved() > 0 &&
              std::fabs(j.saved() - planned) < 0.03 && eyeMasked == 0 && j.control > 0,
          what);
    m.release();
}

// The texels a triangle list covers at a sample position (dx, dy) inside each texel of a fw x fh view: per 8 x 8 cell,
// how many (a CPU rasterisation at full resolution, edges as D3D's top-left rule would split them aside).
std::vector<uint32_t> cpu_cells(const std::vector<float>& mesh, uint32_t fw, uint32_t fh, uint32_t cell, double dx,
                                double dy) {
    const uint32_t gw = (fw + cell - 1) / cell, gh = (fh + cell - 1) / cell;
    std::vector<uint32_t> out(static_cast<size_t>(gw) * gh, 0);
    for (size_t t = 0; t + 5 < mesh.size(); t += 6) {
        double x[3], y[3];
        for (int k = 0; k < 3; ++k) {
            x[k] = (mesh[t + 2 * k] + 1.0) * 0.5 * fw;
            y[k] = (1.0 - mesh[t + 2 * k + 1]) * 0.5 * fh;
        }
        const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (std::fabs(area) < 1e-9)
            continue;
        const int x0 = std::max(0, static_cast<int>(std::floor(std::min({x[0], x[1], x[2]})))),
                  x1 = std::min(static_cast<int>(fw) - 1, static_cast<int>(std::ceil(std::max({x[0], x[1], x[2]})))),
                  y0 = std::max(0, static_cast<int>(std::floor(std::min({y[0], y[1], y[2]})))),
                  y1 = std::min(static_cast<int>(fh) - 1, static_cast<int>(std::ceil(std::max({y[0], y[1], y[2]}))));
        for (int py = y0; py <= y1; ++py)
            for (int px = x0; px <= x1; ++px) {
                const double sx = px + 0.5 + dx, sy = py + 0.5 + dy;
                double w[3];
                for (int k = 0; k < 3; ++k) {
                    const int a = (k + 1) % 3, b = (k + 2) % 3;
                    w[k] = (x[b] - x[a]) * (sy - y[a]) - (sx - x[a]) * (y[b] - y[a]);
                }
                const bool in = area > 0 ? (w[0] > 0 && w[1] > 0 && w[2] > 0) : (w[0] < 0 && w[1] < 0 && w[2] < 0);
                if (in)
                    ++out[static_cast<size_t>(py / cell) * gw + px / cell];
            }
    }
    return out;
}

// The run's large focus views, on WARP: the core's rounded 50% mesh with a 16-texel margin drawn as the mod draws it,
// read back as the check reads it; each cell's count against a CPU rasterisation at full resolution (the draw), and the
// check's verdict on it (what it calls misplaced).
void warp_large(uint32_t fw, uint32_t fh) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> c;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &c))) {
        check(false, "a WARP device");
        return;
    }
    const UINT eyeW = 64, W = eyeW + 8 + fw, H = fh;
    D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R32_TYPELESS, {4, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> srv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &depth)) || FAILED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)) ||
        FAILED(device->CreateShaderResourceView(depth.Get(), &sd, &srv))) {
        check(false, "WARP: a large widened depth");
        return;
    }
    c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    simqvfr::FocusArea area;
    area.radius = 0.5f;
    area.aspect = static_cast<float>(fw) / static_cast<float>(fh);
    const std::vector<float> mesh = simqvfr::focus_mask_mesh(area, simqvfr::focus_mask_margin(16, fw, fh));
    const std::vector<float> shape = simqvfr::focus_mask_mesh(area, simqvfr::focus_mask_margin(0, fw, fh));
    MaskDraw m;
    const float fv[4] = {static_cast<float>(eyeW + 8), 0, static_cast<float>(fw), static_cast<float>(fh)};
    long r[4];
    MaskCells cells;
    const bool drawn = m.tools(device.Get()) && m.upload(c.Get(), mesh) && mask_scissor(fv, eyeW, r) &&
                       m.draw(c.Get(), dsv.Get(), fv, r);
    ID3D11Texture2D* st = drawn ? m.count(c.Get(), srv.Get(), fv, 8, cells) : nullptr;
    const bool read = st && MaskDraw::read(c.Get(), st, cells, true);
    // D3D's standard 4x pattern puts sample 0 at (-2/16, -6/16) of the texel's centre.
    const std::vector<uint32_t> cpu = cpu_cells(mesh, fw, fh, 8, -2.0 / 16, -6.0 / 16);
    uint64_t differ = 0, drawnTexels = 0, cpuTexels = 0;
    for (size_t i = 0; read && i < cells.masked.size() && i < cpu.size(); ++i) {
        differ += cells.masked[i] != cpu[i] ? 1 : 0;
        drawnTexels += cells.masked[i];
        cpuTexels += cpu[i];
    }
    // Cells the draw masked where no triangle covers a single texel of them (at any sample place): wrong draws.
    const std::vector<uint32_t> anyPlace = cpu_cells(mesh, fw, fh, 8, 0.0, 0.0);
    uint64_t outsideMesh = 0;
    for (size_t i = 0; read && i < cells.masked.size(); ++i)
        outsideMesh += cells.masked[i] && !cpu[i] && !anyPlace[i] ? 1 : 0;
    const MaskJudge j = mask_judge(cells, mask_cell_grid(shape, fw, fh, 8), mask_cell_grid(mesh, fw, fh, 8));
    char what[400];
    std::snprintf(what, sizeof(what),
                  "WARP %ux%u, rounded 50%%, margin 16: the draw's cells against a CPU rasterisation: %llu of %zu cells "
                  "differ (%llu texels drawn, %llu by the CPU), %llu masked cells no triangle reaches; the check: %llu "
                  "misplaced, %llu lost",
                  fw, fh, static_cast<unsigned long long>(differ), cells.masked.size(),
                  static_cast<unsigned long long>(drawnTexels), static_cast<unsigned long long>(cpuTexels),
                  static_cast<unsigned long long>(outsideMesh), static_cast<unsigned long long>(j.misplaced),
                  static_cast<unsigned long long>(j.lost));
    check(read && outsideMesh == 0 && j.misplaced == 0 && j.lost == 0 && j.control > 0, what);
    // The control: the same read shifted 2 cells (16 texels) right, as a mask drawn 2 cells too far: caught.
    MaskCells shifted = cells;
    for (uint32_t y = 0; y < cells.gh; ++y)
        for (uint32_t x = 0; x < cells.gw; ++x)
            shifted.masked[static_cast<size_t>(y) * cells.gw + x] =
                x >= 2 ? cells.masked[static_cast<size_t>(y) * cells.gw + x - 2] : 0;
    const MaskJudge k = mask_judge(shifted, mask_cell_grid(shape, fw, fh, 8), mask_cell_grid(mesh, fw, fh, 8));
    std::snprintf(what, sizeof(what), "WARP %ux%u: a mask drawn 2 cells too far is caught (%llu misplaced)", fw, fh,
                  static_cast<unsigned long long>(k.misplaced));
    check(k.misplaced > 0, what);
}

void gate_lines() {
    W5Tally t;
    t.b[0].frames = 900;
    t.b[0].comparePass = 3;
    t.b[0].sceneDraws = 1000;
    t.b[0].doubled = 990;
    t.b[0].redrawn = 10;
    t.b[0].gpuMs = 30;
    t.b[0].gpuFrames = 10;
    t.b[0].sceneCpuMs = 20;
    t.b[0].sceneCpuFrames = 10;
    t.b[1] = t.b[0];
    t.b[1].gpuMs = 32;
    t.switches = 5;
    bool pass = false;
    std::string l = gate_backends(t, pass);
    check(pass && has(l, "ac gate backends: nvidia_ok=3 instanced_ok=3 redrawn=1.00 ") && has(l, "gpu_delta_ms=0.200") &&
              has(l, "cpu_delta_ms=0.000") && has(l, "-> PASS"),
          l.c_str());
    bool failed = false;
    l = gate_backends_control(t, failed);
    check(failed && has(l, "ac gate backends control:") && has(l, "-> FAIL as it must"), l.c_str());
    W5Tally one = t;
    one.b[1] = W5Backend();
    l = gate_backends(one, pass);
    check(!pass && has(l, "instancing didn't run") && has(l, "gpu_delta_ms=na"), l.c_str());
    one = t;
    one.b[1].compareFail = 1;
    l = gate_backends(one, pass);
    check(!pass && has(l, "instancing: 1 compares failed"), l.c_str());

    GateRefusal r;
    r.armed = r.fellBack = true;
    r.refuseAfter = 1800;
    r.fellBackFrame = 1802;
    r.afterDraws = 5000;
    l = gate_refusal(r, pass);
    check(pass && has(l, "ac gate refusal: eye_alone=0 ") && has(l, "-> PASS"), l.c_str());
    r.eyeAloneFrames = 4;
    l = gate_refusal(r, pass);
    check(!pass && has(l, "eye_alone=4"), l.c_str());

    GateSweep s;
    s.frame(800, 640);
    s.frame(800, 640);
    s.compare(800, 640, true);
    s.frame(1200, 960);
    s.compare(1200, 960, true);
    s.frame(400, 320);  // seen, never compared
    std::string detail;
    l = gate_sweep(s, pass, &detail);
    check(pass && has(l, "ac gate sweep: sizes=2 failed=0 uncompared=1 seen=3 wanted=1 -> PASS") &&
              has(detail, "800x640 2 frames 1/1"),
          (l + " / " + detail).c_str());
    l = gate_sweep(s, pass, nullptr, 8, "the core's scripted sweep ([experiment] size_sweep=5, a development core)");
    check(!pass && has(l, "8 wanted by the core's scripted sweep ([experiment] size_sweep=5, a development core)"),
          l.c_str());
    l = gate_sweep(s, pass, nullptr, 8);  // the scripted sweep's 8 wanted: 2 compared is not enough
    check(!pass && has(l, "sizes=2 ") && has(l, "wanted=8 -> CHECK (2 distinct sizes composed and compared, 8 wanted"),
          l.c_str());
    s.compare(1200, 960, false);
    l = gate_sweep(s, pass);
    check(!pass && has(l, "failed=1"), l.c_str());

    l = gate_restart(2, 500, pass);
    check(pass && l == "ac gate restart: sessions=2 composed=500 -> PASS", l.c_str());
    l = gate_restart(1, 500, pass);
    check(!pass && has(l, "CHECK (one session"), l.c_str());

    GateCost stock;
    stock.valid = true;
    stock.gpuMs = 6.5;
    stock.cpuMs = 4.25;
    stock.fps = 90;
    stock.frames = 3000;
    stock.gpuFrames = 300;
    stock.eyeW = 2016;
    stock.eyeH = 2208;
    const GateCost back = stock_parse(stock_text(stock));
    check(back.valid && close_to(back.gpuMs, 6.5, 1e-9) && close_to(back.cpuMs, 4.25, 1e-9) && back.eyeW == 2016 &&
              back.gpuFrames == 300 && !stock_parse("").valid && !stock_parse("gpu_ms=1\n").valid,
          "cost: the stock numbers' file written and read back; an empty or partial one isn't taken");
    GateCost q = stock;
    q.gpuMs = 4.1;
    q.eyeW = 1008;
    q.eyeH = 1104;
    q.focusW = 806;
    q.focusH = 772;
    l = gate_cost(q, back, "read from x", pass);
    check(pass && has(l, "ac gate cost: gpu_ms=4.100 stock_gpu_ms=6.500 cpu_ms=4.250 stock_cpu_ms=4.250 fps=90.0 "
                         "stock_fps=90.0") &&
              has(l, "eye=1008x1104 stock_eye=2016x2208 native=0x0 focus=806x772") && has(l, "-> PASS"),
          l.c_str());
    // The stock eye against the native one the QVFR launch knows (offered over its periphery scale): an off launch with
    // eye_scale 50 drew half of it, not the stock game.
    q.nativeW = 2016;
    q.nativeH = 2208;
    l = gate_cost(q, back, "read from x", pass);
    check(pass && has(l, "native=2016x2208"), l.c_str());
    GateCost half = back;
    half.eyeW = 1008;
    half.eyeH = 1104;
    l = gate_cost(q, half, "read from x", pass);
    check(!pass && has(l, "stock_eye=1008x1104") && has(l, "CHECK (the stock launch drew its eyes at 1008x1104, under the "
                                                          "2016x2208"),
          l.c_str());
    // The quiet window: its text, its frames, the stock numbers from the same frames, no size change inside.
    bool okw = false;
    const CostWindow def{kCostWindowFirst, kCostWindowFrames};
    const CostWindow w1 = cost_window("1500:600", def, &okw);
    bool badOk = true;
    const CostWindow w2 = cost_window("15x", def, &badOk);
    check(okw && w1.first == 1500 && w1.frames == 600 && w1.contains(1500) && w1.contains(2099) && !w1.contains(2100) &&
              !w1.contains(1499) && !badOk && w2.first == kCostWindowFirst && cost_window("", def).frames == 1800 &&
              !cost_window("0", def).set() && cost_window("100:0", def).frames == kCostWindowFrames,
          "cost window: '<first>:<frames>', its frames, a bad text gives the default, 0 none");
    CostWindowSeen seen;
    for (uint64_t f = 1500; f < 2100; ++f)
        if (w1.contains(f))
            seen.add(f);
    check(seen.frames == 600 && seen.first == 1500 && seen.last == 2099, "cost window: the frames counted, first and last");
    GateCost qw = q;
    qw.windowSet = true;
    qw.windowFirst = 1200;
    qw.windowLast = 2999;
    qw.frameMs = 13.9;
    GateCost sw = back;
    sw.windowSet = true;
    sw.windowFirst = 1200;
    sw.windowLast = 2999;
    l = gate_cost(qw, stock_parse(stock_text(sw)), "read from x", pass);
    check(pass && has(l, "window=1200..2999 stock_window=1200..2999") && has(l, "frame_ms=13.900"), l.c_str());
    GateCost swOther = sw;
    swOther.windowFirst = 300;
    swOther.windowLast = 900;
    l = gate_cost(qw, swOther, "read from x", pass);
    check(!pass && has(l, "aren't from the same frames (stock 300..900, QVFR 1200..2999)"), l.c_str());
    GateCost qMoved = qw;
    qMoved.sizeChanges = 3;
    l = gate_cost(qMoved, sw, "read from x", pass);
    check(!pass && has(l, "3 live size changes inside the quiet window"), l.c_str());
    GateCost qNone = qw;
    qNone.frames = 0;
    l = gate_cost(qNone, sw, "read from x", pass);
    check(!pass && has(l, "the quiet window wasn't reached"), l.c_str());
    GateCost withOffered = stock;
    withOffered.offeredW = 2016;
    withOffered.offeredH = 2208;
    const GateCost back2 = stock_parse(stock_text(withOffered));
    check(back2.offeredW == 2016 && back2.offeredH == 2208, "cost: the offered size kept in the stock file");
    l = gate_cost(q, GateCost(), "read from C:\\logs\\ac-stock-cost.txt: none", pass);
    check(!pass && has(l, "CHECK (no stock numbers (read from"), l.c_str());
}

}  // namespace

// 0.9.13, a focus view the upscaler draws smaller (its render size at `scale`, even, in its viewport of the room): the mesh
// asked at the drawn size, drawn into that viewport, read back as the check reads it. The masked texels are exactly the
// drawn mesh's (lost 0, misplaced 0 on the drawn size's grids), and never inside the composed shape: the output's margin-0
// mesh (clip space, so the same place in the upscaled picture) laid over the drawn grid. The control, the mod before 0.9.13:
// the mesh and the check's cells at the focus view's own size laid over the smaller viewport (the run's "0 of 0 cells
// inside the shape", every masked cell misplaced).
void warp_scaled(uint32_t fw, uint32_t fh, double scale, unsigned margin) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> c;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                                 nullptr, &c))) {
        check(false, "a WARP device");
        return;
    }
    const uint32_t rw = up_render_size(fw, scale), rh = up_render_size(fh, scale);
    const UINT eyeW = 64, W = eyeW + 8 + fw, H = fh;
    D3D11_TEXTURE2D_DESC td = {W,
                               H,
                               1,
                               1,
                               DXGI_FORMAT_R32_TYPELESS,
                               {4, 0},
                               D3D11_USAGE_DEFAULT,
                               D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                               0,
                               0};
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> srv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &depth)) ||
        FAILED(device->CreateDepthStencilView(depth.Get(), &dd, &dsv)) ||
        FAILED(device->CreateShaderResourceView(depth.Get(), &sd, &srv))) {
        check(false, "WARP: a widened depth");
        return;
    }
    const auto mesh_at = [](uint32_t w, uint32_t h, unsigned margin) {
        simqvfr::FocusArea area;
        area.radius = 0.5f;
        area.aspect = static_cast<float>(w) / static_cast<float>(h);
        return simqvfr::focus_mask_mesh(area, simqvfr::focus_mask_margin(margin, w, h));
    };
    const float fv[4] = {static_cast<float>(eyeW + 8), 0, static_cast<float>(rw), static_cast<float>(rh)};
    uint32_t dw = 0, dh = 0;
    mask_drawn_size(fv, dw, dh);
    // What the mod draws (0.9.13): the mesh at the drawn size; and the control's (0.9.12): at the focus view's own size.
    const auto draw_read = [&](const std::vector<float>& mesh, MaskCells& cells) {
        c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        MaskDraw m;
        long r[4];
        const bool drawn = m.tools(device.Get()) && m.upload(c.Get(), mesh) && mask_scissor(fv, eyeW, r) &&
                           m.draw(c.Get(), dsv.Get(), fv, r);
        ID3D11Texture2D* st = drawn ? m.count(c.Get(), srv.Get(), fv, 8, cells) : nullptr;
        return st && MaskDraw::read(c.Get(), st, cells, true);
    };
    const std::vector<float> mesh = mesh_at(dw, dh, margin), shape = mesh_at(dw, dh, 0), composed = mesh_at(fw, fh, 0);
    MaskCells cells;
    const bool read = draw_read(mesh, cells);
    // (as warp_large: a cell masked where no triangle covers a texel at sample 0's place nor at the centre)
    const std::vector<uint32_t> cpu = cpu_cells(mesh, dw, dh, 8, -2.0 / 16, -6.0 / 16),
                                anyPlace = cpu_cells(mesh, dw, dh, 8, 0.0, 0.0);
    uint64_t outsideMesh = 0;
    for (size_t i = 0; read && i < cells.masked.size() && i < anyPlace.size(); ++i)
        outsideMesh += cells.masked[i] && !cpu[i] && !anyPlace[i] ? 1 : 0;
    const MaskJudge j = mask_judge(cells, mask_cell_grid(shape, dw, dh, 8), mask_cell_grid(mesh, dw, dh, 8));
    // Where the upscaled picture shows it: the composed (output) shape's clip-space mesh over the drawn grid.
    const MaskJudge e = mask_judge(cells, mask_cell_grid(composed, dw, dh, 8), mask_cell_grid(mesh, dw, dh, 8));
    char what[520];
    std::snprintf(
        what, sizeof(what),
        "WARP %ux%u at scale %.2f (drawn %ux%u, read %ux%u): %.1f%% masked; the check on the drawn size's "
        "grids: %llu of %llu inside cells lost, %llu misplaced, %llu masked cells no triangle reaches; against "
        "the composed shape at the output size: %llu of %llu inside cells masked",
        fw, fh, scale, rw, rh, cells.fw, cells.fh, 100.0 * j.saved(), static_cast<unsigned long long>(j.lost),
        static_cast<unsigned long long>(j.inside), static_cast<unsigned long long>(j.misplaced),
        static_cast<unsigned long long>(outsideMesh), static_cast<unsigned long long>(e.lost),
        static_cast<unsigned long long>(e.inside));
    std::printf("    %s\n", what);
    check(read && dw == rw && dh == rh && cells.fw == rw && cells.fh == rh && j.lost == 0 && j.misplaced == 0 &&
              j.inside > 0 && j.saved() > 0 && outsideMesh == 0 && e.lost == 0 && e.inside > 0,
          what);
    if (rw == fw && rh == fh) return;
    // The control: the mesh and the cells at the focus view's own size over the drawn (smaller) viewport.
    const std::vector<float> fullMesh = mesh_at(fw, fh, margin), fullShape = mesh_at(fw, fh, 0);
    MaskCells old;
    const bool readOld = draw_read(fullMesh, old);
    const MaskJudge k = mask_judge(old, mask_cell_grid(fullShape, fw, fh, 8), mask_cell_grid(fullMesh, fw, fh, 8));
    std::snprintf(what, sizeof(what),
                  "control, WARP %ux%u at scale %.2f: the mesh and the check's cells at the focus view's own size over "
                  "the %ux%u viewport: %llu of %llu inside cells, %llu misplaced -> FAIL as it must",
                  fw, fh, scale, rw, rh, static_cast<unsigned long long>(k.lost),
                  static_cast<unsigned long long>(k.inside), static_cast<unsigned long long>(k.misplaced));
    std::printf("    %s\n", what);
    check(readOld && k.inside == 0 && k.misplaced > 0, what);
}

int SIM_QVFR_TEST_MAIN() {
    placement();
    visible_fold();
    compare_rule();
    maps_and_judge();
    gate_mask();
    restrict_cells();
    warp_draw();
    warp_uav_kept();
    warp_large(2594, 2084);
    warp_large(2595, 1668);
    warp_large(1298, 1042);
    warp_scaled(1298, 1042, 1.0, 16);
    warp_scaled(1298, 1042, 0.5, 16);
    warp_scaled(1298, 1042, 0.67, 16);
    warp_scaled(400, 320, 0.5, 2);
    gate_lines();
    return test_result();
}
