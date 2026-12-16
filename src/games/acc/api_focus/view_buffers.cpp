// ACC's API route: CPU copies of UE's View buffers as written, and their focus twins.

#include "games/acc/api_focus/view_buffers.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <cstdint>

#include "log.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"

namespace acc {

namespace api_focus_impl {

PtrMap<ID3D11Buffer*, Shadow> shadows;

struct PendingMap {
    ID3D11Resource* resource;
    const void* data;
    unsigned bytes;
};

std::vector<PendingMap> pendingMaps;

void write_shadow(ID3D11Buffer* b, const void* data, unsigned offset, unsigned bytes, unsigned total) {
    cut_buffer_written(b);
    Shadow& s = shadows[b];
    if (s.floats.size() != total / 4) {
        s.floats.assign(total / 4, 0.0f);
        s.viewGen = ~0ull;  // (acc_rt_buffer_info: the answers kept for the old contents go, generation or not)
        s.none.clear();
    }
    if (offset + bytes > total)
        return;
    std::memcpy(reinterpret_cast<uint8_t*>(s.floats.data()) + offset, data, bytes);
    // Unique over the session, not per shadow: a shadow erased after a census and made again (or a new buffer at a
    // released one's address) never repeats a generation an older copy was keyed by (focus_cb's memo holds across frames)
    s.generation = ++shadowGenerations;
    ++totals.viewWrites;
}

void on_map(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& m) {
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || type == D3D11_MAP_READ)
        return;
    const unsigned bytes = buffer_bytes(static_cast<ID3D11Buffer*>(r));
    if (!shadowed_size(bytes) && !(bytes && bytes <= 65536 && shadow_all()))
        return;
    std::lock_guard guard(mutex);
    ObserverClock clock(windowMapMs);
    if (pendingMaps.size() < 64)
        pendingMaps.push_back({r, m.pData, bytes});
}

void on_unmap(ID3D11DeviceContext*, ID3D11Resource* r, UINT) {
    std::lock_guard guard(mutex);
    ObserverClock clock(windowMapMs);
    for (size_t i = 0; i < pendingMaps.size(); ++i)
        if (pendingMaps[i].resource == r) {
            if (pendingMaps[i].data)
                write_shadow(static_cast<ID3D11Buffer*>(r), pendingMaps[i].data, 0, pendingMaps[i].bytes, pendingMaps[i].bytes);
            pendingMaps.erase(pendingMaps.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
}

void on_update(ID3D11DeviceContext*, ID3D11Resource* r, UINT, const D3D11_BOX* box, const void* data, UINT, UINT) {
    {
        std::lock_guard guard(mutex);
        if (batch_reads(r))
            flush_batch(1);  // a batched draw reads it: executed before the write
    }
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || !data)
        return;
    const unsigned bytes = buffer_bytes(static_cast<ID3D11Buffer*>(r));
    if (!shadowed_size(bytes) && !(bytes && bytes <= 65536 && shadow_all()))
        return;
    std::lock_guard guard(mutex);
    ObserverClock clock(windowMapMs);
    if (box)
        write_shadow(static_cast<ID3D11Buffer*>(r), data, box->left, box->right - box->left, bytes);
    else
        write_shadow(static_cast<ID3D11Buffer*>(r), data, 0, bytes, bytes);
}

std::unordered_map<ID3D11Resource*, FogVolume> fogVolumes;

// [experiment] acc_rt_srv_exact (round 5, A.1): moves whenever fogVolumes gains a volume or is cleared, so the answers
// "is this view on a fog volume" (srvIsFog) made before are made again. Before, a view tested before its volume was
// known stayed "not fog" for the session's rest (or until 65536 views), and the cut read the eye's full-size volume.
uint64_t fogVolumesSerial = 0;

void fog_volumes_clear() {
    fogVolumes.clear();
    ++fogVolumesSerial;
}

bool cutFogOn = true;      // [experiment] acc_cut_fog (default 1): the fog follows the cut

UINT fogGrid[2] = {0, 0};  // ACC's grid (its volumes' size), and the cut's

UINT cutFogGrid[2] = {0, 0};

// The cut's volume of ACC's fog volume `game` (made at the cut's grid), or null.
FogVolume* cut_fog(ID3D11Resource* game) {
    const auto it = fogVolumes.find(game);
    if (it == fogVolumes.end() || !cutFogOn || cutW_() <= 16)
        return nullptr;
    FogVolume& f = it->second;
    const UINT tw = static_cast<UINT>((cutW_() + 7) / 8), th = static_cast<UINT>((cutH_() + 7) / 8);
    if (f.cut) {
        D3D11_TEXTURE3D_DESC cur{};
        f.cut->GetDesc(&cur);
        if (cur.Width != tw || cur.Height != th || cur.Depth != f.game.Depth || cur.Format != f.game.Format) {
            f.cut.Reset();
            f.cutSrv.Reset();
            f.cutUav.Reset();
        }
    }
    if (!f.cut) {
        D3D11_TEXTURE3D_DESC td = f.game;
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (FAILED(device->CreateTexture3D(&td, nullptr, &f.cut)) ||
            FAILED(device->CreateShaderResourceView(f.cut.Get(), nullptr, &f.cutSrv)) ||
            FAILED(device->CreateUnorderedAccessView(f.cut.Get(), nullptr, &f.cutUav))) {
            f.cut.Reset();
            f.cutSrv.Reset();
            f.cutUav.Reset();
            return nullptr;
        }
        f.cutWritten = ~0ull;
        static unsigned made = 0;
        if (made++ < 4)
            simqvfr::logf("acc api focus: the cut's fog volume %ux%ux%u for eye %d's %ux%ux%u (format %d)", tw, th, td.Depth,
                          f.eye, f.game.Width, f.game.Height, f.game.Depth, static_cast<int>(td.Format));
    }
    fogGrid[0] = f.game.Width;
    fogGrid[1] = f.game.Height;
    cutFogGrid[0] = tw;
    cutFogGrid[1] = th;
    return &f;
}

// A view of ACC's: its fog volume's cut twin view (SRV or UAV), or null.
ID3D11Resource* view_resource(ID3D11View* v) {
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return r.Get();  // (ACC's views hold their resources; not held here)
}

ID3D11ShaderResourceView* cut_fog_srv(ID3D11ShaderResourceView* v) {
    if (!v || fogVolumes.empty())
        return nullptr;
    FogVolume* f = cut_fog(view_resource(v));
    return f ? f->cutSrv.Get() : nullptr;
}

ID3D11UnorderedAccessView* cut_fog_uav(ID3D11UnorderedAccessView* v) {
    if (!v || fogVolumes.empty())
        return nullptr;
    FogVolume* f = cut_fog(view_resource(v));
    if (!f)
        return nullptr;
    f->cutWritten = frame.load(std::memory_order_relaxed);
    return f->cutUav.Get();
}

int fogFactorIndex = -1;  // the View's float holding VolumetricFogSVPosToVolumeUV.x, once found

bool fogFactorLogged = false;

// The focus View's fog factors: its own rectangle onto the twin volume's whole extent. UE's are 1 / (froxels x 8).
void patch_fog_factors(const float* eye, float* out, size_t floats) {
    if (fogVolumes.empty())
        return;
    const float* size = eye + fv::kViewSizeAndInvSize * 4;
    const double fx = 1.0 / (std::ceil(size[0] / 8.0) * 8.0), fy = 1.0 / (std::ceil(size[1] / 8.0) * 8.0);
    const auto at = [&](size_t i) {
        return i + 1 < floats && std::fabs(eye[i] - fx) <= 1e-5 * fx && std::fabs(eye[i + 1] - fy) <= 1e-5 * fy;
    };
    if (fogFactorIndex < 0 || !at(static_cast<size_t>(fogFactorIndex))) {
        fogFactorIndex = -1;
        int found = 0;
        for (size_t i = static_cast<size_t>(fv::kRewrittenBelow) * 4; i + 1 < floats; ++i)
            if (at(i)) {
                if (fogFactorIndex < 0)
                    fogFactorIndex = static_cast<int>(i);
                ++found;
            }
        if (!fogFactorLogged && eyes[0].valid && std::fabs(size[0] - eyes[0].eyeSize[0]) < 0.5f) {
            fogFactorLogged = true;
            simqvfr::logf("acc api focus: the View's fog factors (%.6g, %.6g = 1 / (froxels x 8)) %s float %d (%d place%s)",
                          fx, fy, found ? "at" : "NOT found: the focus views read the eye's fog volume as it is;", fogFactorIndex,
                          found, found == 1 ? "" : "s");
        }
    }
    if (fogFactorIndex >= 0) {
        out[fogFactorIndex] = 1.0f / static_cast<float>(focusW);
        out[fogFactorIndex + 1] = 1.0f / static_cast<float>(focusH);
        if (cutPhase && cutFogOn && focusW > 16) {  // the cut's own volume: UE's own form, over its grid
            out[fogFactorIndex] = 1.0f / static_cast<float>(8 * ((focusW + 7) / 8));
            out[fogFactorIndex + 1] = 1.0f / static_cast<float>(8 * ((focusH + 7) / 8));
        }
    }
}

std::unordered_map<ID3D11Buffer*, TwinView> twinViews;

std::unordered_map<ID3D11Buffer*, TwinView*> twinViewOf;  // a twin buffer's own entry

std::vector<float> scratch;

void clear_twin_views() {  // the batched draws executed first: they hold copies of these
    flush_batch(6);
    twinViews.clear();
    twinViewOf.clear();
}

// The focus twin of game View buffer `b`, current; null: not a View (or not seen written). `sh`: its shadow found by the
// caller (acc_rt_buffer_info: one lookup for the slot), else looked up here.

ID3D11Buffer* twin_view(ID3D11Buffer* b) {
    const auto s = shadows.find(b);
    return twin_view_of_shadow(b, s == shadows.end() ? nullptr : &s->second);
}

ID3D11Buffer* twin_view_of_shadow(ID3D11Buffer* b, Shadow* sh) {
    if (!sh || !shadow_view(*sh))
        return nullptr;
    struct {
        Shadow& second;
    } sv{*sh};
    const auto* s = &sv;
    EyeFocus* ef = cutPhase ? (eyes[eye_of(s->second.floats)].valid ? &eyes[eye_of(s->second.floats)] : nullptr)
                            : focus_for(s->second.floats);
    if (!ef)
        return nullptr;
    TwinView& t = twinViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return nullptr;
        twinViewOf[t.buffer.Get()] = &t;
        ++totals.twinsMade;
    }
    const int e = eye_of(s->second.floats);
    fv::Params p;
    p.now = cutPhase ? simqvfr::ClipRemap{} : ef->now;  // the cut keeps the eye's projection (only its pixels change)
    p.prev = cutPhase ? simqvfr::ClipRemap{} : ef->prev;
    p.rectMin[0] = static_cast<float>((e == 0 ? 0 : focusW + gap_now()) + (roomPhase ? mvr_room_x() : 0));
    p.rectMin[1] = 0;
    p.size[0] = static_cast<float>(focusW);
    p.size[1] = static_cast<float>(focusH);
    p.buffer[0] = static_cast<float>(pair_buffer_width());
    p.buffer[1] = static_cast<float>(pair_buffer_height());
    scratch.resize(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), scratch.size(), p, scratch.data()))
        return nullptr;
    // ACC's instanced stereo: each eye's share of the pair's viewport (UE's 2 x 3462 / 6926), the vertex shaders'
    // squeeze into their half.
    constexpr int kWidthShare = 195;
    scratch[kWidthShare * 4 + 1] = static_cast<float>(2.0 * focusW / pair_width());
    patch_fog_factors(s->second.floats.data(), scratch.data(), scratch.size());
    if (const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
        !postPhase && !cutPhase && std::fabs(size[0] - ef->eyeSize[0]) < 0.5f && std::fabs(size[1] - ef->eyeSize[1]) < 0.5f) {
        std::memcpy(ef->focusClipToPrevClip, scratch.data() + fv::kClipToPrevClip * 4, sizeof(ef->focusClipToPrevClip));
        std::memcpy(ef->focusJitter, scratch.data() + fv::kTemporalAAJitter * 4, sizeof(ef->focusJitter));
        ef->viewRemap = fv::view_remap(s->second.floats.data(), scratch.data());
        ef->focusViewFrame = now;
    }
    if (!ab_no_uploads())
        context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, scratch.data(), 0, 0);
    t.data = scratch;
    ++t.version;
    ++twinViewWrites;
    t.generation = s->second.generation;
    t.frame = now;
    ++totals.syntheses;
    return t.buffer.Get();
}

}  // namespace api_focus_impl

}  // namespace acc
