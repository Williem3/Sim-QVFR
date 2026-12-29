// Frame generation's eye rings under live eyes (framegen_live.h, set_framegen_takes_live_eyes): the textures of a new
// size made on a thread of their own, never on the game's thread inside its upscaler call. One maker an eye; its plan
// (SizePlan) keeps one size being made at most, the newest wanted size next, and a size made only once the one before
// it is read no more (the grave's frames passed and no lease on it). The textures are made by fg_texture, booked with
// the memory guard as the rings' own always are.
#pragma once

#include <atomic>
#include <functional>
#include <thread>
#include <vector>

#include "engine/multiview/framegen.h"
#include "engine/multiview/framegen_live.h"

namespace simqvfr::mv12 {
namespace impl {

// What a ring of one size is made of: an entry's vectors, depth and (when the game hands one) reactive mask.
struct FgRingFormats {
    DXGI_FORMAT motion = DXGI_FORMAT_UNKNOWN, depth = DXGI_FORMAT_UNKNOWN, reactive = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_FLAGS motionFlags = D3D12_RESOURCE_FLAG_NONE;  // (the scale pass's UAV)
};
struct FgRingSet {
    ComPtr<ID3D12Resource> motion[kFgRing], depth[kFgRing], reactive[kFgRing];
};
// The key of a ring's size: its size and what makes its textures another set (formats and flags, the mask aside).
inline SizeKey fg_ring_key(uint32_t w, uint32_t h, const FgRingFormats& f) {
    return {w, h,
            static_cast<uint32_t>(f.motion) | static_cast<uint32_t>(f.depth) << 8 |
                (f.motionFlags != D3D12_RESOURCE_FLAG_NONE ? 1u << 16 : 0u)};
}

class FgMaker {
  public:
    enum class State {
        Ready,    // the ring in place is of the size wanted
        Swap,     // a ring of the size wanted was made: `in` to be put in place (then Ready)
        Waiting,  // being made, or the one before still read: no copy this frame (shown twice)
        Failed,   // this size couldn't be made: no copy (shown twice), said once by the caller
    };
    FgMaker() = default;
    FgMaker(const FgMaker&) = delete;
    FgMaker& operator=(const FgMaker&) = delete;
    // (a process's end: never joined under the loader's lock; stop() at the session's end did it)
    ~FgMaker() {
        if (thread_.joinable()) thread_.detach();
    }

    // Under fg.lock, at the eye's upscaler call. `frame` the core's frame now; `leased(r)`: a lease of the frame
    // generator still holds r.
    State want(SizeKey key, const FgRingFormats& f, uint64_t frame, const std::function<bool(ID3D12Resource*)>& leased,
               FgRingSet& in);
    // The ring that was in place before a Swap, let go now (buried by the caller): read no more after `until` (a frame)
    // and once no lease holds it; the next size is started only then.
    void let_go(std::vector<ID3D12Resource*> old, uint64_t until);
    // The thread joined, everything forgotten (a session's end, shedding, the engine off).
    void stop();
    // (the log's and the tests') sizes whose textures live now; the last copy's size, for the switching frame.
    int alive() const { return plan_.alive(); }
    bool making() const { return thread_.joinable() && !done_.load(std::memory_order_acquire); }
    SizeKey current() const { return plan_.current(); }
    void set_rule(bool on) { plan_.rule = on; }
    uint32_t lastW = 0, lastH = 0;
    bool failSaid = false;
    // (the tests) the make fails after this many textures (-1 never); the old fault: a failed make's bookings kept.
    int failAfterForTests = -1;
    bool keepBookingsForTests = false;
    // A failed size is asked again after this long (doubling, at most kRetryMaxMs), or once the guard has room.
    static constexpr uint64_t kRetryFirstMs = 5000, kRetryMaxMs = 80000;

  private:
    void start(SizeKey key, const FgRingFormats& f);
    SizePlan plan_;
    std::thread thread_;
    std::atomic<bool> done_{false};
    bool ok_ = false;
    SizeKey making_;
    FgRingFormats makingFormats_;
    FgRingSet made_;
    std::vector<ID3D12Resource*> letGo_;  // (identity only: the grave holds them)
    uint64_t letGoUntil_ = 0;
    uint64_t retryAtMs_ = 0, retryMs_ = kRetryFirstMs;
};

// The core's makers, one a view (the eyes 0-1, the focus views 2-3; framegen_maker.cpp); fg_session and the shedding
// stop them.
extern FgMaker fgMakers[4];
// A ring of one size made (fg_texture each): false, everything it had made let go and its bookings given back. The
// tests' faults: fail after `failAfter` textures, keep the bookings (the old fault).
bool fg_ring_make(FgRingSet& set, SizeKey key, const FgRingFormats& f, int failAfter = -1, bool keepBookings = false);
// fg_texture (framegen.cpp): a ring texture of ours, booked with the memory guard.
bool fg_texture(ComPtr<ID3D12Resource>& t, uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state,
                D3D12_RESOURCE_FLAGS flags);

}  // namespace impl
}  // namespace simqvfr::mv12
