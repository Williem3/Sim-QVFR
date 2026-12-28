// Screens a game draws into as it runs (a car's dash: its speed re-rendered into a texture every frame) under an
// upscaler's history. The screen's surface stands still, so its motion vectors say nothing moved and DLSS keeps showing
// the old digits over the new ones for many frames. The fix, in three game-agnostic parts:
//   1. ScreenChanges compares each watched screen texture with its own content of the frame before, texel by texel,
//      once per frame (a compute pass): the change mask, with mips.
//   2. The game's pixel shader twin (engine/dxbc_patch.h add_screen_mark) looks the mask up at the game's own sample of
//      the screen (its coordinates and sampler, a mip finer) and sets kSlotWordMark in the pixel's slot word. A draw in
//      front of the screen (a wheel, a hand) whose shader has a slot twin writes its own word, so it isn't marked; one
//      whose shader has none leaves the screen's word, mark and all, so its pixels lose their history there too.
//   3. ScreenMarkVectors, right before the upscaler, points the vectors of the marked pixels far off the view, so the
//      upscaler drops its history there on the frame of the change only (dlss_views.h DlssPass::objectMarkBit).
// The game's side chooses the screens and binds the mask and the selector at the draws that sample them (LMU:
// games/lmu/mvr_pass_live.h). Never NVIDIA's bias-current-colour mask: only preset F reads it (DLSS guide 3.15).
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>

namespace simqvfr {

// The slot word's mark (an object slot texture, dlss_views.h DlssPass::objectSlots): its top bit; the slot below it.
inline constexpr uint32_t kSlotWordMark = 0x8000u, kSlotWordSlot = 0x7fffu;
// Where the twin reads the change mask and the selector (dxbc::ScreenMarkOptions' defaults).
inline constexpr unsigned kScreenMaskRegister = 126, kScreenSelectorRegister = 125;
// A watched screen's identity on its texture (private data, a uint64): a texture made again at a freed address has none.
inline constexpr GUID kScreenSerialGuid = {
    0x6d2b8e41, 0x3a97, 0x4c05, {0xb8, 0x1e, 0x55, 0xf0, 0x2c, 0x7a, 0x93, 0x6d}};

struct ScreenChangeOptions {
    // A texel changed where a channel, as the game's view of the texture reads it, moved by more than this.
    float threshold = 1.0f / 512;
    // Frames a change stays in the mask (1: the frame of the change only).
    unsigned keepFrames = 1;
    // A screen changing nearly everywhere (a camera or a video page) would lose its history every frame: once more than
    // holdShare of its texels changed in holdFrames compared frames running, nothing is marked on it until it stays
    // under releaseShare for releaseFrames compared frames.
    float holdShare = 0.5f;
    unsigned holdFrames = 3;
    float releaseShare = 0.25f;
    unsigned releaseFrames = 30;
};

// What a watch decided (ScreenChanges::watch).
enum class ScreenWatch : int {
    compared,      // compared with the frame before: the mask is this frame's
    again,         // compared already this frame (another view or part): the same mask
    unchanged,     // not drawn into since the last watch: nothing changed, nothing marked
    first,         // seen for the first time: its content kept, nothing to compare with yet
    recreated,     // a new texture where a watched one was: as the first time
    resized,       // its size or format changed: as the first time
    held,          // changing nearly everywhere (ScreenChangeOptions::holdShare): nothing marked
    multisampled,  // a multisampled texture: not watched
    notPlain,      // not a 2D texture view (an array, a cube, a buffer): not watched
    full,          // kScreens watched already: not watched
    failed,        // the device couldn't make its textures or shaders (device removed): not watched
    count
};
const char* screen_watch_text(ScreenWatch verdict);

class ScreenChanges {
  public:
    static constexpr int kScreens = 8;
    // A screen not watched this long gives its entry and its textures back (frame_end; another screen may take its
    // entry then too). Its next watch keeps its content anew, which marks nothing it couldn't: not watched, it showed
    // nothing that a compare would need.
    static constexpr uint64_t kUnseenFrames = 600;
    void options(const ScreenChangeOptions& o) { options_ = o; }
    const ScreenChangeOptions& options() const { return options_; }
    // At a draw that samples `screen` (the game's view of a texture it draws into) in frame `frame`: the change mask
    // to bind at kScreenMaskRegister for that draw, or null (nothing to mark: `verdict` says why). `redrawn`: drawn into
    // at any time since the last watch of it, however many frames that gap spans (false: no compare, and after a gap
    // its copy kept as what it still shows; true after a gap: kept anew). One compare per texture and frame; the
    // context's compute state is put back. The copy of its content goes through CopySubresourceRegion: a caller whose
    // hooks see that keeps them out. Render thread only.
    ID3D11ShaderResourceView* watch(ID3D11DeviceContext* context, ID3D11ShaderResourceView* screen, uint64_t frame,
                                    bool redrawn, ScreenWatch* verdict = nullptr);
    // The selector naming texture register `reg` (t0-t31; dxbc::add_screen_mark), to bind at kScreenSelectorRegister.
    ID3D11ShaderResourceView* selector(ID3D11DeviceContext* context, unsigned reg);
    // Once a frame, after the frame's draws: the changed counts the GPU finished (a few frames late, never waited
    // for), the hold rule, and every 900 frames the counts' line ("screen changes: ...").
    void frame_end(uint64_t frame);
    void release();
    // Its compute shaders made ahead (a game's start: the first screen's frame then has no compile), on `device`.
    bool prepare(ID3D11Device* device) { return ready(device); }
    // Every screen forgotten, the counts still on their way dropped; the shaders kept (the game's side turned off).
    // Also each screen unwatched for kUnseenFrames, at frame_end.
    void reset();
    // The marked pixels' draw arguments (DrawInstancedIndirect: 3 vertices, 1 instance once a compare this frame found a
    // change or a texel still marked, else 0), for ScreenMarkVectors (MarkVectorsInputs::indirect). Null before a watch.
    ID3D11Buffer* mark_args() const { return markArgs_.Get(); }

    struct Stats {
        uint64_t compares = 0;       // compute passes run
        uint64_t changedTexels = 0;  // texels found changed (counts read back)
        uint64_t changedFrames = 0;  // compares that found a change (read back), held ones not counted
        uint64_t heldCompares = 0;   // compares while a screen was held
        uint64_t holds = 0, releases = 0;
        uint64_t verdicts[static_cast<int>(ScreenWatch::count)] = {};
    };
    const Stats& stats() const { return stats_; }
    // Whether screen `texture` (the resource behind a watched view) is held now (false: not watched, or not held).
    bool held(ID3D11Resource* texture) const;
    // Whether a watch of `texture` in frame `next` compares with the copy kept now: watched with its content kept, in
    // `next` or the frame before (after a longer gap a redrawn screen's watch starts again).
    bool kept(ID3D11Resource* texture, uint64_t next) const;
    // `texture` is no screen now (the game's side says so): its entry and textures given back at once.
    void forget(ID3D11Resource* texture);
    int watched() const;  // screens watched now

  private:
    struct Screen {
        ID3D11Resource* texture = nullptr;  // not held: its identity is its private data's serial
        uint64_t serial = 0;
        unsigned width = 0, height = 0, mip = 0;
        DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN, format = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> before, mask, recent;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> beforeSrv, maskSrv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> maskUav, recentUav, countUav;
        Microsoft::WRL::ComPtr<ID3D11Buffer> count;
        static constexpr int kStaging = 4;
        Microsoft::WRL::ComPtr<ID3D11Buffer> staging[kStaging];
        uint64_t stagingFrame[kStaging] = {};  // the compare's frame (0: free)
        int stagingNext = 0;
        uint64_t seen = 0, compared = 0, drawnAt = 0;  // frames: last watch, last compare, last one redrawn
        uint64_t masked = 0;  // the frame its mask was written in (a compare): "again" gives it only in that frame
        bool have = false;                             // `before` holds its content
        bool failed = false;  // its textures couldn't be made at this size and format (said once; again at another)
        bool held = false;
        unsigned over = 0, under = 0;  // compared frames running above holdShare / under releaseShare
        uint64_t holdLines = 0;
    };
    bool ready(ID3D11Device* device);
    bool make(ID3D11Device* device, Screen& s, const D3D11_TEXTURE2D_DESC& d, const D3D11_SHADER_RESOURCE_VIEW_DESC& v);
    void count_back(Screen& s, int k, uint64_t texels);
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compare_[2];  // [keepFrames > 1]
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_, selectors_, markArgs_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> markArgsUav_;
    uint64_t argsFrame_ = 0;  // the frame markArgs_ was reset in
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> selectorViews_[32];
    Screen screens_[kScreens];
    ScreenChangeOptions options_;
    Stats stats_, logged_;
    uint64_t serials_ = 0, lastLine_ = 0;
    bool failed_ = false, fullSaid_ = false;
};

// The far vector for a view `width` pixels wide: past its right edge by several widths (exact in RG16F up to views of
// ~16,000 pixels), so the upscaler finds no history there, as at a disocclusion.
inline float screen_far_vector(unsigned width) {
    return 4.0f * static_cast<float>(width) + 16.0f;
}

struct MarkVectorsInputs {
    ID3D11ShaderResourceView* slots = nullptr;  // the object slot words (Texture2D<uint> or Texture2DMS<uint>)
    unsigned x = 0, y = 0;                      // the view's top-left in `slots`
    unsigned width = 0, height = 0;             // the view's (and its vectors') size
    ID3D11RenderTargetView* vectors = nullptr;  // the view's vectors (RG16F, width x height): rewritten where marked
    uint32_t markBit = kSlotWordMark;
    float farX = 0, farY = 0;  // the vector written (0, 0: screen_far_vector(width) to the right)
    // The draw arguments from ScreenChanges::mark_args (null: drawn directly): no work at all on a frame without a change.
    ID3D11Buffer* indirect = nullptr;
};

// Point the vectors of the marked pixels far off the view (one full-view draw that writes only there). The context's
// state is the caller's to keep (the DLSS views module runs it inside its full state guard). False: nothing drawn.
class ScreenMarkVectors {
  public:
    bool apply(ID3D11DeviceContext* context, const MarkVectorsInputs& in);
    // Its shaders made on the context's device (false: they can't be; said once): apply would draw.
    bool usable(ID3D11DeviceContext* context);
    void release();
    uint64_t applied() const { return applied_; }

  private:
    bool ready(ID3D11Device* device);
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_[2];  // [multisample slots]
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    bool failed_ = false;
    uint64_t applied_ = 0;
};

}  // namespace simqvfr
