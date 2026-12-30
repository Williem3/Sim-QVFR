// The D3D12 paced frame generator's queues (engine.h): our own DIRECT queue on the game's device, which the runtime gets
// in the session binding, with its fence, command allocators and timestamps (how late it starts what it is given, and
// for how long it works); and the fence the game's queue signals once per frame. Nothing here ever waits on the game's
// queue: the CPU sees when its work is done. Sim-QVFR's own: the D3D11 engine's two devices (shared_devices.h) have no
// counterpart here.
#pragma once

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <deque>

namespace simqvfr::layer::framegen_paced_d3d12 {

class OurQueue {
  public:
    ~OurQueue() { close(); }
    // DIRECT, high priority, on the game's device. False, with the reason.
    bool open(ID3D12Device* device, const char*& why);
    void close();                   // waits for our work (2 s at most)
    bool close_within(DWORD ms);    // ... at most `ms`; false: our queue still has work
    ID3D12CommandQueue* get() const { return queue_.Get(); }
    ID3D12Fence* fence() const { return fence_.Get(); }

    // The presenter's thread. A list to record into (its allocator's work done first), then sent off: the value our
    // fence has once it is done, 0 on an error.
    ID3D12GraphicsCommandList* begin();
    uint64_t submit();
    uint64_t done() const { return fence_ ? fence_->GetCompletedValue() : UINT64_MAX; }
    uint64_t sent() const { return value_; }  // the last value a submission will signal
    bool wait(uint64_t value, DWORD ms);  // on the CPU, any thread
    // A finished submission's times: when it was sent off (clock_ns), how late it started, how long it ran. False: none.
    bool take(int64_t& atNs, int64_t& delayNs, int64_t& gpuNs);
    bool take(int64_t& atNs, int64_t& delayNs, int64_t& gpuNs, uint64_t& value);  // ... and its fence value

  private:
    static constexpr int kRing = 3;
    struct Sent {
        uint64_t value = 0;
        int64_t atNs = 0;
        int slot = 0;
    };
    bool calibrate();
    int64_t gpu_to_ns(uint64_t ticks) const;

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocators_[kRing];
    uint64_t allocatorValue_[kRing] = {};
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries_;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_;
    const uint64_t* stamps_ = nullptr;
    std::deque<Sent> sent_;
    uint64_t value_ = 0, submissions_ = 0;
    int current_ = 0;
    uint64_t frequency_ = 1, calGpu_ = 0;
    int64_t calNs_ = 0, calAtNs_ = 0;
};

// The fence the game's queue signals at the end of each of its frames: one Signal, never a Wait.
class GameFence {
  public:
    bool open(ID3D12Device* device);
    uint64_t signal(ID3D12CommandQueue* game);  // the value that marks the frame drawn, 0 on an error
    uint64_t done() const { return fence_ ? fence_->GetCompletedValue() : UINT64_MAX; }
    bool event(uint64_t value, HANDLE event);  // set once that value is done
    uint64_t last() const { return value_; }   // the value of the last Signal
    ID3D12Fence* fence() const { return fence_.Get(); }  // (the frame trace's stamps)
    bool wait(uint64_t value, DWORD ms);       // on the CPU (the session's end: the game's last copies)

  private:
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    uint64_t value_ = 0;
};

}  // namespace simqvfr::layer::framegen_paced_d3d12
