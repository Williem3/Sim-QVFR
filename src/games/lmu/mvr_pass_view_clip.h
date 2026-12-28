// Part of mvr_pass.cpp's translation unit (included once, in order): the view clip (mvr_pass.h). An overlay
// drawn after the post has its two viewports moved back by the DLSS jitter, and the focus final sits right beside the
// eye's corner of its final, so a move of half a pixel or more paints the neighbour's edge column (or row): the
// flickering column at the periphery's right border. Around such a draw each view's own rectangle (before the move)
// is its scissor, intersected with the game's where its rasterizer state has the scissor on, and the game's state and
// scissors go back right after the draw, so the game never sees ours. Included only by mvr_pass.cpp, inside its
// anonymous namespace (lmu::<anonymous>), after mvr_pass_post.h; no includes of its own: mvr_pass.cpp's.
#pragma once

// GUID of the game's rasterizer state's twin with the scissor on (its private data holds it).
constexpr GUID kViewClipRsTwinGuid = {0x5f0c2a7e, 0x93d1, 0x4b6e, {0x8a, 0x41, 0x2c, 0x77, 0xe0, 0x19, 0xb3, 0x6d}};

// `game`'s twin with ScissorEnable on, made once and kept in its private data (null: the default state's). The newer
// descriptions (forced sample count, conservative rasterization) are copied where the game's state has them.
ID3D11RasterizerState* clip_twin_made(ID3D11RasterizerState* game) {
    ComPtr<ID3D11Device> device;
    g.context->GetDevice(&device);
    if (!game) {
        if (!g.defaultClipRs) {
            D3D11_RASTERIZER_DESC d = CD3D11_RASTERIZER_DESC(CD3D11_DEFAULT());
            d.ScissorEnable = TRUE;
            if (SUCCEEDED(device->CreateRasterizerState(&d, &g.defaultClipRs))) ++g.stats.clipTwins;
        }
        return g.defaultClipRs.Get();
    }
    IUnknown* unknown = nullptr;
    UINT size = sizeof(unknown);
    if (SUCCEEDED(game->GetPrivateData(kViewClipRsTwinGuid, &size, &unknown)) && unknown) {
        ComPtr<ID3D11RasterizerState> t;
        unknown->QueryInterface(IID_PPV_ARGS(&t));
        unknown->Release();
        return t.Get();  // raw: the game's state holds it
    }
    ComPtr<ID3D11RasterizerState> twin;
    ComPtr<ID3D11RasterizerState2> game2;
    ComPtr<ID3D11RasterizerState1> game1;
    ComPtr<ID3D11Device3> device3;
    ComPtr<ID3D11Device1> device1;
    if (SUCCEEDED(game->QueryInterface(IID_PPV_ARGS(&game2))) && SUCCEEDED(device.As(&device3))) {
        D3D11_RASTERIZER_DESC2 d;
        game2->GetDesc2(&d);
        d.ScissorEnable = TRUE;
        ComPtr<ID3D11RasterizerState2> t;
        if (SUCCEEDED(device3->CreateRasterizerState2(&d, &t))) twin = t;
    } else if (SUCCEEDED(game->QueryInterface(IID_PPV_ARGS(&game1))) && SUCCEEDED(device.As(&device1))) {
        D3D11_RASTERIZER_DESC1 d;
        game1->GetDesc1(&d);
        d.ScissorEnable = TRUE;
        ComPtr<ID3D11RasterizerState1> t;
        if (SUCCEEDED(device1->CreateRasterizerState1(&d, &t))) twin = t;
    } else {
        D3D11_RASTERIZER_DESC d;
        game->GetDesc(&d);
        d.ScissorEnable = TRUE;
        device->CreateRasterizerState(&d, &twin);
    }
    if (!twin) return nullptr;
    game->SetPrivateDataInterface(kViewClipRsTwinGuid, twin.Get());
    ++g.stats.clipTwins;
    return twin.Get();
}

// The twin for the bound `game` state, remembered for the last one (overlays bind a few states over and over).
ID3D11RasterizerState* clip_twin(ID3D11RasterizerState* game, bool& gameScissor) {
    if (!g.clipLookValid || game != g.clipLookGame.Get()) {
        g.clipLookGame = game;
        g.clipLookScissor = false;
        if (game) {
            D3D11_RASTERIZER_DESC d;
            game->GetDesc(&d);
            g.clipLookScissor = d.ScissorEnable != FALSE;
        }
        g.clipLookTwin = g.clipLookScissor ? game : clip_twin_made(game);
        g.clipLookValid = true;
    }
    gameScissor = g.clipLookScissor;
    return g.clipLookTwin;
}

// What a clipped draw changed, to be put back: the game's state (held) and its scissors as bound.
struct ViewClip {
    ComPtr<ID3D11RasterizerState> game;
    D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT count = 0;
    bool swapped = false;
};

// Before an overlay's draw with its viewports `moved` (for the log): views[k] becomes view k's scissor, inside the
// game's own k-th where its state has the scissor on (one it didn't set clips everything, as d3d11 does without us).
// False: nothing changed.
bool view_clip_begin(ID3D11DeviceContext* context, const D3D11_RECT (&views)[2], const D3D11_VIEWPORT (&moved)[2],
                     ViewClip& k) {
    context->RSGetState(&k.game);
    bool gameScissor = false;
    ID3D11RasterizerState* twin = clip_twin(k.game.Get(), gameScissor);
    if (!twin) {
        ++g.stats.clipFailed;
        if (!g.clipFailLogged) {
            g.clipFailLogged = true;
            simqvfr::logf(
                "lmu mvr: view clip: pass %d: the rasterizer state's twin with the scissor on couldn't be made: "
                "the overlay drawn unclipped (counted from now on)",
                g.pass);
        }
        return false;
    }
    k.count = static_cast<UINT>(std::size(k.rects));
    context->RSGetScissorRects(&k.count, k.rects);
    D3D11_RECT two[2];
    for (UINT i = 0; i < 2; ++i) {
        ClipRect r{views[i].left, views[i].top, views[i].right, views[i].bottom};
        if (gameScissor) {  // a rectangle the game didn't set clips everything there (as d3d11 does: the test's control)
            const D3D11_RECT s = i < k.count ? k.rects[i] : D3D11_RECT{};
            r = clip_intersect(r, {s.left, s.top, s.right, s.bottom});
        }
        two[i] = {static_cast<LONG>(r.left), static_cast<LONG>(r.top), static_cast<LONG>(r.right),
                  static_cast<LONG>(r.bottom)};
    }
    k.swapped = twin != k.game.Get();
    if (k.swapped) context->RSSetState(twin);
    realRSSetScissorRects(context, 2, two);
    ++g.stats.clippedDraws;
    if (!g.clipLogged) {
        g.clipLogged = true;
        simqvfr::logf(
            "lmu mvr: view clip: pass %d: an overlay's viewports moved by the jitter (eye %.2f,%.2f, focus "
            "%.2f,%.2f px): each view scissored to its own rectangle (eye %ld,%ld-%ld,%ld, focus "
            "%ld,%ld-%ld,%ld), the game's scissor %s (the first; counted from now on)",
            g.pass, moved[0].TopLeftX - static_cast<float>(views[0].left),
            moved[0].TopLeftY - static_cast<float>(views[0].top), moved[1].TopLeftX - static_cast<float>(views[1].left),
            moved[1].TopLeftY - static_cast<float>(views[1].top), two[0].left, two[0].top, two[0].right, two[0].bottom,
            two[1].left, two[1].top, two[1].right, two[1].bottom,
            gameScissor ? "on (kept inside it)" : "off (a twin with it on)");
    }
    return true;
}

void view_clip_end(ID3D11DeviceContext* context, ViewClip& k) {
    if (k.swapped) context->RSSetState(k.game.Get());
    realRSSetScissorRects(context, k.count, k.count ? k.rects : nullptr);
}

// The draw in a pass clipped while the applied viewports are an overlay's moved by the jitter (apply_viewports arms it).
bool view_clip_armed(ID3D11DeviceContext* context) {
    return g.clipArmed && g.twoVpsApplied && context == g.context && !g.replaying &&
           g.viewClip.load(std::memory_order_relaxed);
}

// `draw` in a pass, inside each view's own rectangle while armed; an unarmed draw pays the one check.
template <typename F>
void view_clipped(ID3D11DeviceContext* context, F&& draw) {
    if (!view_clip_armed(context)) {
        draw();
        return;
    }
    ViewClip clip;
    const bool clipped = view_clip_begin(context, g.clipRects, g.appliedVps, clip);
    draw();
    if (clipped) view_clip_end(context, clip);
}
