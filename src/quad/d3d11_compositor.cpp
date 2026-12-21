#include "d3d11_compositor.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <d3dcompiler.h>

#include "../log.h"
#include "dxgi_formats.h"

namespace simqvfr {

bool D3D11Compositor::initialize(ID3D11Device* device, DXGI_FORMAT viewFormat) {
    shutdown();
    Com<ID3DBlob> vs, ps, lightPs, helmetPs, focusPs, gradePs, scalePs, errors;
    const auto compile = [&](const char* entry, const char* profile, Com<ID3DBlob>& blob) {
        return SUCCEEDED(D3DCompile(kComposeShader, sizeof(kComposeShader) - 1, "quad-compose", nullptr, nullptr, entry,
                                    profile, 0, 0, &blob, &errors));
    };
    if (!compile("VS", "vs_5_0", vs) || !compile("PS", "ps_5_0", ps) || !compile("LightPS", "ps_5_0", lightPs) ||
        !compile("HelmetLayerPS", "ps_5_0", helmetPs) || !compile("FocusLayerPS", "ps_5_0", focusPs) ||
        !compile("GradePS", "ps_5_0", gradePs) || !compile("UpscalePS", "ps_5_0", scalePs)) {
        logf("d3d11 compositor: shader compile failed: %s",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return false;
    }
    D3D11_BUFFER_DESC cb{kComposeConstants * sizeof(float), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER,
                         D3D11_CPU_ACCESS_WRITE};
    D3D11_SAMPLER_DESC sampler{D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP,
                               D3D11_TEXTURE_ADDRESS_CLAMP};
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    // The light pass: the new estimate weighted by the blend factor, the last frames' by its inverse.
    D3D11_BLEND_DESC blend = {};
    D3D11_RENDER_TARGET_BLEND_DESC& b = blend.RenderTarget[0];
    b.BlendEnable = TRUE;
    b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
    b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_INV_BLEND_FACTOR;
    b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_RASTERIZER_DESC raster = {};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    raster.ScissorEnable = TRUE;
    D3D11_TEXTURE2D_DESC lightDesc{4, 2, 1, 1, kLightFormat, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
    D3D11_TEXTURE2D_DESC readbackDesc = lightDesc;
    readbackDesc.Usage = D3D11_USAGE_STAGING;
    readbackDesc.BindFlags = 0;
    readbackDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bool ok = SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) &&
              SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_)) &&
              SUCCEEDED(device->CreatePixelShader(lightPs->GetBufferPointer(), lightPs->GetBufferSize(), nullptr, &lightPs_)) &&
              SUCCEEDED(device->CreatePixelShader(helmetPs->GetBufferPointer(), helmetPs->GetBufferSize(), nullptr,
                                                  &helmetPs_)) &&
              SUCCEEDED(device->CreatePixelShader(focusPs->GetBufferPointer(), focusPs->GetBufferSize(), nullptr,
                                                  &focusPs_)) &&
              SUCCEEDED(device->CreatePixelShader(gradePs->GetBufferPointer(), gradePs->GetBufferSize(), nullptr,
                                                  &gradePs_)) &&
              SUCCEEDED(device->CreatePixelShader(scalePs->GetBufferPointer(), scalePs->GetBufferSize(), nullptr,
                                                  &scalePs_)) &&
              SUCCEEDED(device->CreateSamplerState(&sampler, &sampler_)) &&
              SUCCEEDED(device->CreateBlendState(&blend, &lightBlend_)) &&
              SUCCEEDED(device->CreateRasterizerState(&raster, &scissored_)) &&
              SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, &light_)) &&
              SUCCEEDED(device->CreateShaderResourceView(light_.Get(), nullptr, &lightSrv_)) &&
              SUCCEEDED(device->CreateRenderTargetView(light_.Get(), nullptr, &lightRtv_)) &&
              SUCCEEDED(device->CreateDeferredContext(0, &deferred_));
    for (auto& buffer : constants_)
        ok = ok && SUCCEEDED(device->CreateBuffer(&cb, nullptr, &buffer));
    if (!ok) {
        log_line("d3d11 compositor: making its shaders, buffers, light texture or deferred context failed");
        shutdown();
        return false;
    }
    if (FAILED(device->CreateTexture2D(&readbackDesc, nullptr, &lightReadback_)))
        lightReadback_.Reset();  // no light in the log; the overlay itself is unaffected
    device_ = device;
    device->GetImmediateContext(&immediate_);
    viewFormat_ = viewFormat;
    ready_ = true;
    logf("d3d11 compositor: ready (view format %d)", viewFormat);
    return true;
}

bool D3D11Compositor::ready_for(ID3D11Device* device, DXGI_FORMAT viewFormat, bool* remade) {
    if (remade)
        *remade = false;
    if (ready_ && viewFormat_ == viewFormat)
        return true;
    const bool was = ready_;
    if (!initialize(device, viewFormat))
        return false;
    if (remade)
        *remade = was;
    return true;
}

ID3D11ShaderResourceView* D3D11Compositor::source(ID3D11Texture2D* texture) {
    auto& view = sources_[texture];
    if (!view) {
        D3D11_TEXTURE2D_DESC d;
        texture->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC v{is_typeless_colour(d.Format) ? viewFormat_ : d.Format, D3D11_SRV_DIMENSION_TEXTURE2D};
        v.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(texture, &v, &view)))
            view.Reset();
    }
    return view.Get();
}

ID3D11RenderTargetView* D3D11Compositor::target(ID3D11Texture2D* texture, DXGI_FORMAT typelessAs, UINT slice) {
    auto& view = targets_[{texture, typelessAs, slice}];
    if (!view) {
        D3D11_TEXTURE2D_DESC d;
        texture->GetDesc(&d);
        D3D11_RENDER_TARGET_VIEW_DESC v{is_typeless_colour(d.Format) ? typelessAs : d.Format, D3D11_RTV_DIMENSION_TEXTURE2D};
        if (d.ArraySize > 1) {  // one slice of an array image (the output's eyes in slices)
            v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray.MipSlice = 0;
            v.Texture2DArray.FirstArraySlice = slice;
            v.Texture2DArray.ArraySize = 1;
        }
        if (FAILED(device_->CreateRenderTargetView(texture, &v, &view)))
            view.Reset();
    }
    return view.Get();
}

bool D3D11Compositor::set_constants(int buffer, const float (&constants)[kComposeConstants]) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(deferred_->Map(constants_[buffer].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        return false;
    std::memcpy(mapped.pData, constants, sizeof(constants));
    deferred_->Unmap(constants_[buffer].Get(), 0);
    ID3D11Buffer* b = constants_[buffer].Get();
    deferred_->PSSetConstantBuffers(0, 1, &b);
    return true;
}

bool D3D11Compositor::discard() {
    Com<ID3D11CommandList> dropped;
    deferred_->FinishCommandList(FALSE, &dropped);
    return false;
}

bool D3D11Compositor::finish() {
    Com<ID3D11CommandList> list;
    if (FAILED(deferred_->FinishCommandList(FALSE, &list)))
        return false;
    immediate_->ExecuteCommandList(list.Get(), TRUE);  // the game's state as it was
    return true;
}

void D3D11Compositor::bind_sources(ID3D11ShaderResourceView* views) {
    ID3D11ShaderResourceView* sources[6] = {views, views, lightSrv_.Get(), pieces_[0].Get(), pieces_[1].Get(),
                                            pieces_[2].Get()};
    deferred_->PSSetShaderResources(0, 6, sources);
}

bool D3D11Compositor::record_light(ID3D11ShaderResourceView* views, const float (&source0)[4], const float (&source1)[4]) {
    ID3D11DeviceContext* c = deferred_.Get();
    ID3D11ShaderResourceView* none[6] = {};
    c->PSSetShaderResources(0, 6, none);  // the light texture is the target here
    c->PSSetShaderResources(0, 1, &views);
    ID3D11RenderTargetView* rtv = lightRtv_.Get();
    c->OMSetRenderTargets(1, &rtv, nullptr);
    const float factor = lightFresh_ ? 1.0f : kLightBlend, factors[4] = {factor, factor, factor, factor};
    c->OMSetBlendState(lightBlend_.Get(), factors, 0xffffffff);
    const D3D11_VIEWPORT viewport{0, 0, 4, 2, 0, 1};
    c->RSSetViewports(1, &viewport);
    c->PSSetShader(lightPs_.Get(), nullptr, 0);
    float constants[kComposeConstants] = {};
    light_constants(source0, source1, constants);
    if (!set_constants(kLightBuffer, constants))
        return false;
    c->Draw(3, 0);
    c->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ID3D11RenderTargetView* noTarget = nullptr;
    c->OMSetRenderTargets(1, &noTarget, nullptr);  // the light texture is read from here on
    if (lightWanted_ && lightReadback_ && !lightCopied_) {  // for read_light
        c->CopyResource(lightReadback_.Get(), light_.Get());
        lightCopied_ = true;
        lightWanted_ = false;
    }
    lightFresh_ = false;
    return true;
}

bool D3D11Compositor::compose(ID3D11Texture2D* views, ID3D11Texture2D* output, const EyeComposition (&eyes)[2],
                              const D3D11_RECT* clips) {
    if (!ready_ || !views || !output)
        return false;
    D3D11_TEXTURE2D_DESC outDesc;
    output->GetDesc(&outDesc);
    // Side by side (eye e into its half), or an array image of two slices (eye e into slice e, the whole width).
    const bool slices = outDesc.ArraySize >= 2;
    ID3D11ShaderResourceView* srv = source(views);
    ID3D11RenderTargetView* rtvs[2] = {target(output, viewFormat_, 0), slices ? target(output, viewFormat_, 1) : nullptr};
    if (!srv || !rtvs[0] || (slices && !rtvs[1]))
        return false;
    ID3D11DeviceContext* c = deferred_.Get();
    ID3D11SamplerState* sampler = sampler_.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs_.Get(), nullptr, 0);
    c->PSSetSamplers(0, 1, &sampler);
    if ((eyes[0].helmet > 0 || eyes[1].helmet > 0) && !record_light(srv, eyes[0].outerSource, eyes[1].outerSource))
        return discard();
    c->PSSetShader(ps_.Get(), nullptr, 0);
    c->OMSetRenderTargets(1, &rtvs[0], nullptr);
    bind_sources(srv);  // t0 outer, t1 focus: both views are in the one image
    const float eyeWidth = static_cast<float>(outDesc.Width) / (slices ? 1.0f : 2.0f);
    const unsigned pieceMask = helmet_piece_mask();
    if (clips) {
        const float black[4] = {0, 0, 0, 1};
        c->ClearRenderTargetView(rtvs[0], black);
        if (slices)
            c->ClearRenderTargetView(rtvs[1], black);
        c->RSSetState(scissored_.Get());
    }
    for (int eye = 0; eye < 2; ++eye) {
        if (slices)
            c->OMSetRenderTargets(1, &rtvs[eye], nullptr);
        const EyeComposition& e = eyes[eye];
        float constants[kComposeConstants] = {};
        compose_constants(e, eye, constants);
        helmet_constants(e, pieceMask, visor_tints(e.visorBlend), visor_white_point(), constants);
        if (!set_constants(eye, constants))
            return discard();
        // The FOV crop draws the eye into the top left of its half (slice), at the same density (as the D3D12 compositor).
        // With `clips` the viewport is the whole eye and the scissor cuts it to the crop.
        const float w = eyeWidth * (e.outputSize[0] > 0 ? e.outputSize[0] : 1.0f),
                    h = static_cast<float>(outDesc.Height) * (e.outputSize[1] > 0 ? e.outputSize[1] : 1.0f);
        const D3D11_VIEWPORT viewport{slices ? 0.0f : eye * eyeWidth, 0, w, h, 0, 1};
        if (clips) {
            D3D11_RECT clip = clips[eye];
            clip.left += static_cast<LONG>(viewport.TopLeftX);
            clip.right += static_cast<LONG>(viewport.TopLeftX);
            c->RSSetScissorRects(1, &clip);
        }
        c->RSSetViewports(1, &viewport);
        c->Draw(3, 0);
    }
    return finish();
}

bool D3D11Compositor::draw_focus_layer(ID3D11Texture2D* views, ID3D11Texture2D* output, const EyeComposition (&eyes)[2],
                                       const int (&rects)[2][4]) {
    if (!ready_ || !views || !output)
        return false;
    ID3D11ShaderResourceView* srv = source(views);
    ID3D11RenderTargetView* rtv = target(output, kHelmetLayerFormat);
    if (!srv || !rtv)
        return false;
    ID3D11DeviceContext* c = deferred_.Get();
    ID3D11SamplerState* sampler = sampler_.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs_.Get(), nullptr, 0);
    c->PSSetSamplers(0, 1, &sampler);
    c->PSSetShader(focusPs_.Get(), nullptr, 0);
    c->OMSetRenderTargets(1, &rtv, nullptr);
    // The whole image to alpha 0 first: after a live shrink the texels past the new rects would keep the old, larger
    // focus view, which a runtime's lens colour correction samples just past a rect's edge (LMU a colour
    // fringe left at the old box's edge). As the D3D12 compositor does.
    const float clear[4] = {0, 0, 0, 0};
    c->ClearRenderTargetView(rtv, clear);
    bind_sources(srv);  // t1: the focus views' image
    for (int eye = 0; eye < 2; ++eye) {
        float constants[kComposeConstants] = {};
        compose_constants(eyes[eye], eye, constants);
        // Native quad views over the runtime's focus view: its tangents in the helmet opening's slot (the helmet is
        // off in the focus layer; FocusLayerPS).
        if (eyes[eye].viewTan[0] > 0.5f)
            for (int i = 0; i < 4; ++i)
                constants[40 + i] = eyes[eye].regionTan[i];
        if (!set_constants(eye, constants))  // buffers 0-1, one per eye, as compose
            return discard();
        const D3D11_VIEWPORT viewport{static_cast<float>(rects[eye][0]), static_cast<float>(rects[eye][1]),
                                      static_cast<float>(rects[eye][2]), static_cast<float>(rects[eye][3]), 0, 1};
        c->RSSetViewports(1, &viewport);
        c->Draw(3, 0);
    }
    return finish();
}

bool D3D11Compositor::draw_graded(ID3D11Texture2D* const (&sources)[2], const int (&from)[2][4],
                                  ID3D11RenderTargetView* output, const int (&to)[2][2], const float (&grade)[3]) {
    if (!ready_ || !output || !sources[0] || !sources[1])
        return false;
    ID3D11DeviceContext* c = deferred_.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs_.Get(), nullptr, 0);
    c->PSSetShader(gradePs_.Get(), nullptr, 0);
    c->OMSetRenderTargets(1, &output, nullptr);
    for (int eye = 0; eye < 2; ++eye) {
        ID3D11ShaderResourceView* srv = source(sources[eye]);
        if (!srv)
            return discard();
        c->PSSetShaderResources(0, 1, &srv);
        float constants[kComposeConstants] = {};
        for (int i = 0; i < 2; ++i) {
            constants[20 + i] = static_cast<float>(from[eye][i]);  // outerSrc.xy: the source's texel at the origin
            constants[22 + i] = static_cast<float>(to[eye][i]);    // outerSrc.zw: the viewport's origin
        }
        for (int i = 0; i < 3; ++i)
            constants[60 + i] = grade[i];
        if (!set_constants(eye, constants))
            return discard();
        const D3D11_VIEWPORT viewport{static_cast<float>(to[eye][0]), static_cast<float>(to[eye][1]),
                                      static_cast<float>(from[eye][2]), static_cast<float>(from[eye][3]), 0, 1};
        c->RSSetViewports(1, &viewport);
        c->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    return finish();
}

bool D3D11Compositor::draw_scaled(ID3D11Texture2D* const (&sources)[2], const int (&from)[2][4], ID3D11Texture2D* output,
                                  const int (&dst)[2][4]) {
    if (!ready_ || !scalePs_ || !output || !sources[0] || !sources[1])
        return false;
    D3D11_TEXTURE2D_DESC sd[2];
    for (int eye = 0; eye < 2; ++eye) {
        sources[eye]->GetDesc(&sd[eye]);
        const int* f = from[eye];
        if (f[0] < 0 || f[1] < 0 || f[2] <= 0 || f[3] <= 0 || static_cast<UINT>(f[0] + f[2]) > sd[eye].Width ||
            static_cast<UINT>(f[1] + f[3]) > sd[eye].Height || sd[eye].SampleDesc.Count != 1)
            return false;
    }
    if (sd[0].Format != sd[1].Format)
        return false;  // one texture holds both
    // Both regions side by side in our own texture (shader-readable whatever the runtime made the game's images with).
    const UINT width = static_cast<UINT>(from[0][2] + from[1][2]);
    const UINT height = static_cast<UINT>((std::max)(from[0][3], from[1][3]));
    D3D11_TEXTURE2D_DESC have{};
    if (scaleSource_)
        scaleSource_->GetDesc(&have);
    if (!scaleSource_ || have.Width != width || have.Height != height || have.Format != sd[0].Format) {
        if (scaleSource_)
            sources_.erase(scaleSource_.Get());  // its view goes with it
        scaleSource_.Reset();
        D3D11_TEXTURE2D_DESC own{width, height, 1, 1, sd[0].Format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
        if (FAILED(device_->CreateTexture2D(&own, nullptr, &scaleSource_))) {
            scaleSource_.Reset();
            return false;
        }
    }
    ID3D11ShaderResourceView* srv = source(scaleSource_.Get());
    if (!srv)
        return false;
    D3D11_TEXTURE2D_DESC od;
    output->GetDesc(&od);
    ID3D11DeviceContext* c = deferred_.Get();
    UINT x = 0;
    float region[2][4];
    for (int eye = 0; eye < 2; ++eye) {
        const D3D11_BOX box{static_cast<UINT>(from[eye][0]), static_cast<UINT>(from[eye][1]), 0,
                            static_cast<UINT>(from[eye][0] + from[eye][2]), static_cast<UINT>(from[eye][1] + from[eye][3]),
                            1};
        c->CopySubresourceRegion(scaleSource_.Get(), 0, x, 0, 0, sources[eye], 0, &box);
        region[eye][0] = static_cast<float>(x) / static_cast<float>(width);
        region[eye][1] = 0;
        region[eye][2] = static_cast<float>(from[eye][2]) / static_cast<float>(width);
        region[eye][3] = static_cast<float>(from[eye][3]) / static_cast<float>(height);
        x += static_cast<UINT>(from[eye][2]);
    }
    ID3D11SamplerState* sampler = sampler_.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs_.Get(), nullptr, 0);
    c->PSSetShader(scalePs_.Get(), nullptr, 0);
    c->PSSetSamplers(0, 1, &sampler);
    c->PSSetShaderResources(0, 1, &srv);  // t0, outerTex: UpscalePS reads its outerSrc region
    for (int eye = 0; eye < 2; ++eye) {
        ID3D11RenderTargetView* rtv = target(output, viewFormat_, od.ArraySize > 1 ? static_cast<UINT>(eye) : 0);
        if (!rtv)
            return discard();
        c->OMSetRenderTargets(1, &rtv, nullptr);
        float constants[kComposeConstants] = {};
        for (int i = 0; i < 4; ++i)
            constants[20 + i] = region[eye][i];  // outerSrc
        if (!set_constants(eye, constants))
            return discard();
        const D3D11_VIEWPORT viewport{static_cast<float>(dst[eye][0]), static_cast<float>(dst[eye][1]),
                                      static_cast<float>(dst[eye][2]), static_cast<float>(dst[eye][3]), 0, 1};
        c->RSSetViewports(1, &viewport);
        c->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    ID3D11RenderTargetView* noTarget = nullptr;
    c->OMSetRenderTargets(1, &noTarget, nullptr);
    return finish();
}

bool D3D11Compositor::draw_helmet_layer(ID3D11Texture2D* views, ID3D11Texture2D* target_, const HelmetLayerDraw& d) {
    if (!ready_ || !views || !target_ || !has_helmet_pieces())
        return false;
    ID3D11ShaderResourceView* srv = source(views);
    ID3D11RenderTargetView* rtv = target(target_, kHelmetLayerFormat);
    if (!srv || !rtv)
        return false;
    D3D11_TEXTURE2D_DESC desc;
    target_->GetDesc(&desc);
    ID3D11DeviceContext* c = deferred_.Get();
    ID3D11SamplerState* sampler = sampler_.Get();
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs_.Get(), nullptr, 0);
    c->PSSetSamplers(0, 1, &sampler);
    if (!record_light(srv, d.outerSource[0], d.outerSource[1]))
        return discard();
    c->PSSetShader(helmetPs_.Get(), nullptr, 0);
    c->OMSetRenderTargets(1, &rtv, nullptr);
    bind_sources(srv);
    float constants[kComposeConstants] = {};
    helmet_layer_constants(d, helmet_piece_mask(), visor_tints(d.visorBlend), visor_white_point(), constants);
    if (!set_constants(kLayerBuffer, constants))
        return discard();
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0, 1};
    c->RSSetViewports(1, &viewport);
    c->RSSetState(scissored_.Get());
    // Only the bands the pieces draw on (the rest of the image is never submitted).
    const std::vector<HelmetBand> whole = {{0, 1}};
    for (const HelmetBand& band : d.bands.empty() ? whole : d.bands) {
        const D3D11_RECT scissor{0, static_cast<LONG>(std::floor(band.top * desc.Height)), static_cast<LONG>(desc.Width),
                                 static_cast<LONG>(std::ceil(band.bottom * desc.Height))};
        c->RSSetScissorRects(1, &scissor);
        c->Draw(3, 0);
    }
    return finish();
}

bool D3D11Compositor::read_light(float (&rgb)[2][4][3]) {
    if (!lightCopied_ || !lightReadback_ || !immediate_)
        return false;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(immediate_->Map(lightReadback_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
        return false;  // not copied yet (DXGI_ERROR_WAS_STILL_DRAWING): asked again later
    lightCopied_ = false;
    for (int eye = 0; eye < 2; ++eye)
        for (int side = 0; side < 4; ++side) {
            uint16_t texel[4];
            std::memcpy(texel, static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(eye) * mapped.RowPitch +
                                   static_cast<size_t>(side) * sizeof(texel),
                        sizeof(texel));
            for (int ch = 0; ch < 3; ++ch)
                rgb[eye][side][ch] = half_to_float(texel[ch]);
        }
    immediate_->Unmap(lightReadback_.Get(), 0);
    return true;
}

bool D3D11Compositor::upload_piece(int which, const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height) {
    const D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D11_USAGE_IMMUTABLE,
                                    D3D11_BIND_SHADER_RESOURCE};
    const D3D11_SUBRESOURCE_DATA init{pixels.data(), width * 4};
    Com<ID3D11Texture2D> texture;
    Com<ID3D11ShaderResourceView> view;
    if (FAILED(device_->CreateTexture2D(&desc, &init, &texture)) ||
        FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, &view)))
        return false;
    pieces_[which] = view;
    return true;
}

void D3D11Compositor::shutdown() {
    ready_ = false;
    sources_.clear();
    targets_.clear();
    deferred_.Reset();
    immediate_.Reset();
    vs_.Reset();
    ps_.Reset();
    lightPs_.Reset();
    helmetPs_.Reset();
    focusPs_.Reset();
    gradePs_.Reset();
    scalePs_.Reset();
    scaleSource_.Reset();
    for (auto& buffer : constants_)
        buffer.Reset();
    sampler_.Reset();
    lightBlend_.Reset();
    scissored_.Reset();
    light_.Reset();
    lightReadback_.Reset();
    lightSrv_.Reset();
    lightRtv_.Reset();
    lightFresh_ = true;
    lightWanted_ = lightCopied_ = false;
    for (auto& piece : pieces_)
        piece.Reset();
    clear_pieces();
    device_.Reset();
}

}  // namespace simqvfr
