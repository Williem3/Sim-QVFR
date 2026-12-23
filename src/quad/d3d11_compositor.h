// D3D11 quad-view compositor, for a D3D11 game whose one image holds all four views (ACC: OpenComposite copies
// the game's whole target into each eye's swapchain). Draws each eye's outer view upscaled over its tangents
// with its focus view blended into the focus box, both eyes side by side into a double-wide output: the same
// shader and constants as the D3D12 compositor (compose_shader.h), the helmet overlay included (its light,
// built-in look, pieces and its own layer, helmet_pieces.h).
//
// It records into a deferred context and executes that on the immediate one with the game's state restored,
// so it can run inside the game's own frame (xrEndFrame, on its render thread) without disturbing it.
#pragma once

#include <map>
#include <tuple>
#include <utility>

#include <d3d11.h>
#include <wrl/client.h>

#include "compose_shader.h"
#include "compositor.h"
#include "helmet_pieces.h"

namespace simqvfr {

class D3D11Compositor : public HelmetPieceSet {
public:
    // viewFormat: the swapchains' colour format (the views read and write through it, so filtering happens in
    // linear space with an sRGB format); used for typeless images.
    bool initialize(ID3D11Device* device, DXGI_FORMAT viewFormat);
    bool ready() const { return ready_; }
    DXGI_FORMAT view_format() const { return viewFormat_; }
    // Ready for swapchain images viewed as `viewFormat`: true at once when made for it; made again when made for
    // another format (`*remade` true then: its helmet pieces went with it), since typeless images are read and
    // written through that format. False: it couldn't be made.
    bool ready_for(ID3D11Device* device, DXGI_FORMAT viewFormat, bool* remade = nullptr);
    // Draws both eyes into `output` (double-wide: eye e into its half; an array image of two slices: eye e into slice
    // e, the whole width) from `views` (eyes[e].outerSource and focusSource are regions of it). With the helmet in either eye (EyeComposition::helmet), the frame's light
    // is taken from the eyes' outer views first. Both images stay bound to nothing afterwards.
    // Optional clip rectangles use eye-local pixels. Pixels outside them are cleared to opaque black.
    bool compose(ID3D11Texture2D* views, ID3D11Texture2D* output, const EyeComposition (&eyes)[2],
                 const D3D11_RECT* clips = nullptr);
    // Draws the helmet's own layer into `target` (a kHelmetLayerFormat swapchain image): the frame's light from
    // `views` (d.outerSource), then the pieces, premultiplied, with alpha = how much of the scene they hide; only
    // d.bands (all of it when empty). False without pieces.
    bool draw_helmet_layer(ID3D11Texture2D* views, ID3D11Texture2D* target, const HelmetLayerDraw& d);
    // focus_layer: draws each eye's focus view into `target` (a kHelmetLayerFormat swapchain image), eye e at `rects[e]`
    // (x, y, width, height in pixels: the focus view's own size, so its region of `views` is copied texel for texel),
    // premultiplied, alpha its feather (FocusLayerPS).
    bool draw_focus_layer(ID3D11Texture2D* views, ID3D11Texture2D* target, const EyeComposition (&eyes)[2],
                          const int (&rects)[2][4]);
    // Native quad views with colour correction: each eye's region of `sources[e]` (from: x, y, width, height in texels)
    // drawn graded (compose_shader.h GradePS, `grade` color_grade_constants') texel for texel into `output` at to[e]
    // (x, y). The eyes' copies of the periphery the runtime shows, so they match the graded focus views.
    bool draw_graded(ID3D11Texture2D* const (&sources)[2], const int (&from)[2][4], ID3D11RenderTargetView* output,
                     const int (&to)[2][2], const float (&grade)[3]);
    // wmr fixed output (layer/views4_d3d11.cpp): each eye's region of `sources[e]` (from: x, y, width, height in texels)
    // drawn enlarged (compose_shader.h UpscalePS, bicubic) over dst[e] (x, y, width, height in pixels) of `output`
    // (an array image of two slices: eye e into slice e). The regions are copied into a texture of the compositor's
    // own first, so the sources need no shader-resource binding (the game's swapchain images: LMU asks for none).
    bool draw_scaled(ID3D11Texture2D* const (&sources)[2], const int (&from)[2][4], ID3D11Texture2D* output,
                     const int (&dst)[2][4]);
    void request_light() override { lightWanted_ = true; }
    bool read_light(float (&rgb)[2][4][3]) override;
    void shutdown();

protected:
    bool pieces_ready() const override { return ready_; }
    bool upload_piece(int piece, const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height) override;
    void drop_piece(int piece) override { pieces_[piece].Reset(); }

private:
    template <class T> using Com = Microsoft::WRL::ComPtr<T>;
    ID3D11ShaderResourceView* source(ID3D11Texture2D* texture);
    // A render target view of `texture`, as `typelessAs` when the texture is typeless; of its slice `slice` when it is
    // an array.
    ID3D11RenderTargetView* target(ID3D11Texture2D* texture, DXGI_FORMAT typelessAs, UINT slice = 0);
    bool set_constants(int buffer, const float (&constants)[kComposeConstants]);
    // Records the light pass (and read_light's copy) into the deferred context: each eye's sides from `views`.
    bool record_light(ID3D11ShaderResourceView* views, const float (&source0)[4], const float (&source1)[4]);
    // t0 and t1 `views`, t2 the light, t3-t5 the pieces (null where none).
    void bind_sources(ID3D11ShaderResourceView* views);
    bool finish();  // executes the deferred context on the immediate one, the game's state as it was
    bool discard();  // drops what the deferred context recorded; false

    Com<ID3D11Device> device_;
    Com<ID3D11DeviceContext> immediate_, deferred_;
    Com<ID3D11VertexShader> vs_;
    Com<ID3D11PixelShader> ps_, lightPs_, helmetPs_, focusPs_, gradePs_, scalePs_;
    // draw_scaled's copy of the two eyes' regions side by side (made at its first use, again at another size or format).
    Com<ID3D11Texture2D> scaleSource_;
    static constexpr int kLightBuffer = 2, kLayerBuffer = 3;
    Com<ID3D11Buffer> constants_[4];  // one per eye, the light pass, the helmet layer
    Com<ID3D11SamplerState> sampler_;
    Com<ID3D11BlendState> lightBlend_;      // the light pass: blended with the last frames' by the blend factor
    Com<ID3D11RasterizerState> scissored_;  // the helmet layer: only its bands
    // The helmet's light: 4 x 2 (left, right, top, bottom per eye), and read_light's copy of it.
    Com<ID3D11Texture2D> light_, lightReadback_;
    Com<ID3D11ShaderResourceView> lightSrv_;
    Com<ID3D11RenderTargetView> lightRtv_;
    bool lightFresh_ = true, lightWanted_ = false, lightCopied_ = false;
    Com<ID3D11ShaderResourceView> pieces_[3];  // HelmetPiece order
    // Views of the swapchain images, made once each (the images live as long as their swapchains, and the
    // compositor is shut down with the session).
    std::map<ID3D11Texture2D*, Com<ID3D11ShaderResourceView>> sources_;
    std::map<std::tuple<ID3D11Texture2D*, DXGI_FORMAT, UINT>, Com<ID3D11RenderTargetView>> targets_;
    DXGI_FORMAT viewFormat_ = DXGI_FORMAT_UNKNOWN;
    bool ready_ = false;
};

}  // namespace simqvfr
