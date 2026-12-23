// The refusals and the game's pipeline state put back (SIM_QVFR_TEST_MAIN in main.cpp calls them).
#pragma once

#include "common.h"

namespace {

// Refusals (multisampled, unreadable, api 1), then the game's pipeline state put back.
void refusal_and_state_tests(Rig& rig, const SqvfrHost& h, const std::wstring& log, const double& revA,
                             const double& revB) {
    // Refusals, each with its line: a multisampled depth, a depth no shader can read, api 1. Control: a readable one is
    // made.
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 4;
        td.Format = DXGI_FORMAT_R32_TYPELESS, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> ms, unreadable;
        rig.device->CreateTexture2D(&td, nullptr, &ms);
        td.SampleDesc.Count = 1, td.Format = DXGI_FORMAT_D32_FLOAT, td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        rig.device->CreateTexture2D(&td, nullptr, &unreadable);
        const Cam c = yaw_cam(0, 0, 1, 0);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        out.width = 4242;
        SqvfrVectorsView in = view_in(ms.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 1);
        const bool msRefused = ms && h.vectors_make(&h, rig.context.Get(), &in, &out) == 0 && out.width == 4242;
        in = view_in(unreadable.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_UPSCALER, 1);
        const bool unreadableRefused = unreadable && h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        in.api = 1;
        const bool d3d11OnD3d12Refused = h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        in.api = 2;
        const bool apiRefused = h.vectors_make(&h, rig.context.Get(), &in, &out) == 0;
        check(msRefused && log_has(log,
                                   "vectors: a mod: view 1 (frame generation): refused: the depth can't be read: "
                                   "R32_TYPELESS, 4 sample(s)"),
              "vectors: a multisampled depth refused, the log names its format and samples");
        check(unreadableRefused && log_has(log,
                                           "vectors: a mod: view 1 (upscaler): refused: the depth can't be read: "
                                           "D32_FLOAT, 1 sample(s), bind flags 0x40"),
              "vectors: a depth no shader can read refused, the log names its format and bind flags");
        check(d3d11OnD3d12Refused && apiRefused && log_has(log, "refused: api 2 isn't offered"),
              "vectors: api 1 with D3D11 context refused cleanly, and api 2 refused with its line");
        std::vector<float> zBox(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> boxDepth = depth_texture(rig, zBox, revA, revB);
        in = view_in(boxDepth.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_UPSCALER, 3);
        in.headBoxOn = 1;
        const float negative[6] = {1, 1, 1, -0.5f, 1, 1};
        std::memcpy(in.headBox, negative, sizeof(negative));
        check(h.vectors_make(&h, rig.context.Get(), &in, &out) == 0 &&
                  log_has(log, "vectors: a mod: view 3 (upscaler): refused: a head box side below 0"),
              "vectors: a head box side below 0 refused with its own reason");
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> good = depth_texture(rig, z, revA, revB);
        in = view_in(good.Get(), revA, revB, c, c, 0, 0, SQVFR_VECTORS_FRAMEGEN, 1);
        check(
            h.vectors_make(&h, rig.context.Get(), &in, &out) == 1 && out.width == kW &&
                log_has(log, "vectors: a mod: view 1 (frame generation): 64x48 at 8,4 of a 80x60 depth (R32_TYPELESS)"),
            "vectors control: a readable depth is made, its first line logged");
    }

    // The game's pipeline state put back: its depth bound as the depth target again, an output-merger UAV, and a
    // predicate that would skip every draw. The vectors are read back and checked while the game's depth stays bound
    // as the depth target (a depth not unbound first reads as nothing) and the predicate is set (a draw it skipped
    // would leave the call before's vectors). Controls: a state changed on purpose is seen by the same comparison; a
    // clear under the predicate is skipped (the predicate does skip work on this device).
    {
        simqvfr::vectors::session_ended();
        std::vector<float> z(kW * kH, 5.0f);
        const ComPtr<ID3D11Texture2D> depth = depth_texture(rig, z, revA, revB);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW, td.Height = kTexH, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM, td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> colour, other, probe;
        rig.device->CreateTexture2D(&td, nullptr, &colour);
        rig.device->CreateTexture2D(&td, nullptr, &other);
        rig.device->CreateTexture2D(&td, nullptr, &probe);
        td.Format = DXGI_FORMAT_R32_FLOAT, td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> uavTexture;
        rig.device->CreateTexture2D(&td, nullptr, &uavTexture);
        ComPtr<ID3D11RenderTargetView> rtv, probeRtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11DepthStencilView> dsv;
        ComPtr<ID3D11UnorderedAccessView> uav;
        rig.device->CreateRenderTargetView(colour.Get(), nullptr, &rtv);
        rig.device->CreateRenderTargetView(probe.Get(), nullptr, &probeRtv);
        rig.device->CreateShaderResourceView(other.Get(), nullptr, &srv);
        rig.device->CreateUnorderedAccessView(uavTexture.Get(), nullptr, &uav);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D32_FLOAT, dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        rig.device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb;
        rig.device->CreateBuffer(&bd, nullptr, &cb);
        // A predicate whose result is false (nothing drawn between its begin and end), set to skip work while false.
        D3D11_QUERY_DESC qd{D3D11_QUERY_OCCLUSION_PREDICATE, 0};
        ComPtr<ID3D11Predicate> predicate;
        rig.device->CreatePredicate(&qd, &predicate);
        rig.context->Begin(predicate.Get());
        rig.context->End(predicate.Get());
        BOOL passed = TRUE;
        for (int spin = 0; spin < 100000 && rig.context->GetData(predicate.Get(), &passed, sizeof(passed), 0) != S_OK;
             ++spin) {
        }
        // The first call: the camera still (zero vectors), before the predicate is set.
        const Cam c = yaw_cam(0, 0, 1, 0), turnedCam = yaw_cam(4, 0, 1, 0);
        SqvfrVectorsOut out = sqvfr::sized<SqvfrVectorsOut>();
        SqvfrVectorsView standing = view_in(depth.Get(), revA, revB, c, c, 0, 0);
        const bool first = h.vectors_make(&h, rig.context.Get(), &standing, &out) == 1;
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        ID3D11UnorderedAccessView* uavs[1] = {uav.Get()};
        rig.context->OMSetRenderTargetsAndUnorderedAccessViews(1, rtvs, dsv.Get(), 1, 1, uavs, nullptr);
        rig.context->PSSetShaderResources(3, 1, srv.GetAddressOf());
        rig.context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        rig.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
        const D3D11_VIEWPORT vp{1, 2, 30, 40, 0.25f, 0.75f};
        rig.context->RSSetViewports(1, &vp);
        const float zeroColour[4] = {};
        rig.context->ClearRenderTargetView(probeRtv.Get(), zeroColour);  // (before the predicate: done)
        rig.context->SetPredication(predicate.Get(), FALSE);
        struct Seen {
            ID3D11RenderTargetView* rtv = nullptr;
            ID3D11DepthStencilView* dsv = nullptr;
            ID3D11UnorderedAccessView* uav = nullptr;
            ID3D11ShaderResourceView* srv0 = nullptr;
            ID3D11ShaderResourceView* srv3 = nullptr;
            ID3D11Buffer* cb = nullptr;
            ID3D11PixelShader* ps = nullptr;
            ID3D11Predicate* predicate = nullptr;
            BOOL predicateValue = TRUE;
            D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
            D3D11_VIEWPORT vp{};
            UINT viewports = 1;
        };
        const auto seen = [&]() {
            Seen s;
            ComPtr<ID3D11RenderTargetView> r;
            ComPtr<ID3D11DepthStencilView> d;
            ComPtr<ID3D11UnorderedAccessView> u;
            ComPtr<ID3D11ShaderResourceView> s0, s3;
            ComPtr<ID3D11Buffer> b;
            ComPtr<ID3D11PixelShader> p;
            ComPtr<ID3D11Predicate> q;
            rig.context->OMGetRenderTargetsAndUnorderedAccessViews(1, &r, &d, 1, 1, &u);
            rig.context->PSGetShaderResources(0, 1, &s0);
            rig.context->PSGetShaderResources(3, 1, &s3);
            rig.context->PSGetConstantBuffers(0, 1, &b);
            rig.context->PSGetShader(&p, nullptr, nullptr);
            rig.context->GetPredication(&q, &s.predicateValue);
            rig.context->IAGetPrimitiveTopology(&s.topology);
            rig.context->RSGetViewports(&s.viewports, &s.vp);
            s.rtv = r.Get(), s.dsv = d.Get(), s.uav = u.Get(), s.srv0 = s0.Get(), s.srv3 = s3.Get(), s.cb = b.Get();
            s.ps = p.Get(), s.predicate = q.Get();
            return s;
        };
        const auto same = [](const Seen& a, const Seen& b) {
            return a.rtv == b.rtv && a.dsv == b.dsv && a.uav == b.uav && a.srv0 == b.srv0 && a.srv3 == b.srv3 &&
                   a.cb == b.cb && a.ps == b.ps && a.predicate == b.predicate && a.predicateValue == b.predicateValue &&
                   a.topology == b.topology && a.viewports == b.viewports &&
                   std::memcmp(&a.vp, &b.vp, sizeof(a.vp)) == 0;
        };
        const Seen before = seen();
        // The second call: the camera turned, under the game's predicate, with its depth bound as the depth target.
        SqvfrVectorsView in = view_in(depth.Get(), revA, revB, turnedCam, c, 0, 0);
        const bool made = first && h.vectors_make(&h, rig.context.Get(), &in, &out) == 1;
        const Seen after = seen();
        check(made && before.dsv == dsv.Get() && before.uav == uav.Get() && before.predicate == predicate.Get() &&
                  same(before, after),
              "vectors: the game's pipeline state put back (targets, its depth bound as the depth target, the output "
              "merger's UAV, shader resources, constants, shader, topology, viewport, the predicate)");
        // Control for the predicate: a clear under it is skipped (the probe stays as it was: 0).
        const float one[4] = {1, 1, 1, 1};
        rig.context->ClearRenderTargetView(probeRtv.Get(), one);
        const D3D11_VIEWPORT moved{0, 0, 30, 40, 0, 1};
        rig.context->RSSetViewports(1, &moved);
        check(!same(before, seen()), "vectors state control: a viewport changed on purpose is seen -> FAIL as it must");
        rig.context->SetPredication(nullptr, FALSE);
        rig.context->OMSetRenderTargets(0, nullptr, nullptr);
        // The probe read back: 0 where the clear under the predicate was skipped.
        D3D11_TEXTURE2D_DESC sdesc{};
        probe->GetDesc(&sdesc);
        sdesc.Usage = D3D11_USAGE_STAGING, sdesc.BindFlags = 0, sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        unsigned probeTexel = 0xffffffffu;
        if (SUCCEEDED(rig.device->CreateTexture2D(&sdesc, nullptr, &staging))) {
            rig.context->CopyResource(staging.Get(), probe.Get());
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(rig.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                std::memcpy(&probeTexel, m.pData, sizeof(probeTexel));
                rig.context->Unmap(staging.Get(), 0);
            }
        }
        check(passed == FALSE && probeTexel == 0,
              "vectors predicate control: a clear under the game's predicate is skipped -> FAIL as it must");
        // The vectors made under the predicate and with the depth bound as the depth target: the turned camera's.
        const auto expect = [&](unsigned col, unsigned row, double& ex, double& ey) {
            double p[3], bx, by;
            point_at(turnedCam, col + 0.5, row + 0.5, 0, 0, z[row * kW + col], p);
            if (!pixel_of(c, p, bx, by)) return false;
            ex = bx - (col + 0.5), ey = by - (row + 0.5);
            return true;
        };
        double err = 1e9, largest = 0;
        if (made) err = max_error(read_vectors(rig, out.motionTexture), expect, largest);
        gate("under the game's predicate, its depth still bound as the depth target", err, largest,
             made && err <= tolerance(largest) && largest > 1);
        rig.context->ClearState();
    }
}

}  // namespace
