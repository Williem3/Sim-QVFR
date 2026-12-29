// One OpenXR session of the queue probe: made with the queue a phase names in XrGraphicsBindingD3D12KHR, a VIEW
// space, one swapchain per eye at the runtime's recommended size, and its state events. It always ends and destroys
// what it made, also after an error.
#pragma once

#include "probe_gpu.h"
#include "probe_xr.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::queue_probe {

struct Eye {
    XrSwapchain chain = XR_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT imageFormat = DXGI_FORMAT_UNKNOWN;  // the resource's own (may be typeless)
    DXGI_FORMAT drawFormat = DXGI_FORMAT_UNKNOWN;   // the one we draw in
    std::vector<ID3D12Resource*> images;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> targets;
};

class Session {
  public:
    Session(Xr& xr, Gpu& gpu) : xr_(xr), gpu_(gpu) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session();

    // The session on this queue: xrCreateSession's own result. The space and swapchains after it: set_up().
    XrResult create(ID3D12CommandQueue* queue, const char* queueName);
    bool set_up() const { return setUp_; }
    const std::string& setup_error() const { return setupError_; }
    // Pumps events until the runtime says READY, then xrBeginSession. False after timeoutMs or an error.
    bool begin(double timeoutMs);
    // Reads every waiting event; called on the phase's main thread only.
    void pump();
    void request_exit();
    // xrEndSession (once), after the frame threads stopped; then the runtime's last events for it (IDLE, EXITING).
    void end();
    // A thread is still inside a runtime call on this session: leave it to the runtime (it ends with the process).
    void abandon() { abandoned_ = true; }

    bool stopping() const { return state_ == XR_SESSION_STATE_STOPPING || lost_; }
    bool lost() const { return lost_; }
    XrSessionState state() const { return state_; }
    XrSession get() const { return session_; }
    XrSpace view() const { return view_; }
    Eye eyes[2];
    uint32_t images_per_chain() const { return static_cast<uint32_t>(eyes[0].images.size()); }

  private:
    bool make_swapchains();
    void drain_events(const char* why);
    void destroy();

    Xr& xr_;
    Gpu& gpu_;
    XrSession session_ = XR_NULL_HANDLE;
    XrSpace view_ = XR_NULL_HANDLE;
    std::atomic<XrSessionState> state_{XR_SESSION_STATE_UNKNOWN};
    std::atomic<bool> lost_{false};
    bool begun_ = false, ended_ = false, abandoned_ = false, setUp_ = false;
    std::string setupError_;
};

const char* state_name(XrSessionState state);

}  // namespace simqvfr::queue_probe
