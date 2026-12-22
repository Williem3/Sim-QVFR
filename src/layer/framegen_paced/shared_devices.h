// Two D3D11 devices on one graphics card: the game's, and one of ours for the OpenXR session, with textures both can use.
// The paced frame generator (engine.h) presents from the second one, so its work neither waits for the game's nor holds it up.
//
// The two sides never touch a texture at once: the CPU sees when the game's work up to a value is done (game_done) before
// ours reads, and the game's GPU waits for our reads (game_waits) before it writes again.
//
// Ported from AMS2 QVFR (src/proxy/framegen_share.h), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>

namespace simqvfr::layer::framegen_paced {

struct Texture {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> game, ours;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;  // ours; none for a typeless texture
    uint32_t w = 0, h = 0, slices = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t bytes = 0;
    uint64_t read = 0;  // the value of our last work that reads it (ours_signal)
};

class Devices {
  public:
    ~Devices() { close(); }
    // False, with the reason: the device is not the game's card's, or it cannot share.
    bool open(ID3D11Device* game, const char*& why);
    void close();
    ID3D11Device* ours() const { return ours_.Get(); }
    ID3D11DeviceContext* ours_context() const { return oursContext_.Get(); }
    ID3D11DeviceContext* game_context() const { return gameContext_.Get(); }

    // One mip, `slices` array slices, for shaders and render targets on both. A typeless format where the card shares
    // one, else the format as it is. `writes`: for unordered access too.
    bool make(uint32_t w, uint32_t h, uint32_t slices, DXGI_FORMAT format, bool typeless, Texture& out,
              bool writes = false);

    // On the thread of the game's immediate context.
    uint64_t game_signal();          // the value its work so far has when done; sends the work off
    void game_waits(uint64_t ours);  // its work from here on waits for ours
    // Any thread.
    uint64_t game_done() const;                     // UINT64_MAX once the device is gone
    bool game_event(uint64_t value, HANDLE event);  // set when that value is done
    // On the presenter's thread.
    uint64_t ours_signal();

  private:
    Microsoft::WRL::ComPtr<ID3D11Device> ours_;
    Microsoft::WRL::ComPtr<ID3D11Device5> game_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> oursContext_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> gameContext_, oursContext4_;
    Microsoft::WRL::ComPtr<ID3D11Fence> gameFence_, oursFence_, oursFenceInGame_;
    uint64_t gameValue_ = 0, oursValue_ = 0;
};

DXGI_FORMAT typeless_of(DXGI_FORMAT format);  // the format's typeless family, or the format itself

}  // namespace simqvfr::layer::framegen_paced
