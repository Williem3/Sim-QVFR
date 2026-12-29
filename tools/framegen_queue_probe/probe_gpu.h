// The queue probe's Direct3D 12 side: one device, the "game" queue and our own high-priority DIRECT queue, each with
// its fence, command allocators and GPU timestamps mapped onto the CPU clock; a compute load of a chosen GPU time and
// a test pattern (phase colour, a moving bar, the frame number in digits and in bits) a person or a readback can check.
#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace simqvfr::queue_probe {

using Microsoft::WRL::ComPtr;

// What the pattern shader draws (its constant buffer, 8 values).
struct Pattern {
    uint32_t frame = 0;   // shown as digits and as 16 bits in the top-left corner
    uint32_t motion = 0;  // the bar's position step: equal speed in every phase
    uint32_t eye = 0;
    uint32_t loadIterations = 0;  // the compute load's (shared constant buffer)
    float red = 0, green = 0, blue = 0;
    uint32_t size = 0;  // width | height << 16, filled by record_pattern
};

// One submission's times on the CPU clock (probe_log.h's ms).
struct TimedWork {
    uint64_t tag = 0;  // the caller's frame number
    double submitMs = 0, gpuStartMs = 0, gpuEndMs = 0;
    bool timed = false;
};

class Queue {
  public:
    bool create(ID3D12Device* device, D3D12_COMMAND_QUEUE_PRIORITY priority, const char* name);
    // Waits (on the CPU) for the oldest allocator, opens the list and writes the start timestamp.
    ID3D12GraphicsCommandList* begin();
    // End timestamp, close, ExecuteCommandLists, Signal. Returns the fence value that marks this work done
    // (0 on error).
    uint64_t submit(uint64_t tag);
    // Work whose fence is done, oldest first, appended to out.
    void collect(std::vector<TimedWork>& out);
    bool wait_cpu(uint64_t value, uint32_t timeoutMs);
    uint64_t completed() const { return fence_ ? fence_->GetCompletedValue() : 0; }
    uint64_t last_signalled() const { return signalled_; }
    ID3D12CommandQueue* get() const { return queue_.Get(); }
    ID3D12Fence* fence() const { return fence_.Get(); }
    void drain();

  private:
    static constexpr uint32_t kRing = 3;
    struct Pending {
        uint64_t fenceValue = 0, tag = 0;
        int64_t submitQpc = 0;
        uint32_t slot = 0;
    };
    void calibrate_clock();
    void harvest(std::vector<TimedWork>& out);
    double gpu_to_ms(uint64_t ticks) const;

    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12CommandAllocator> allocators_[kRing];
    uint64_t allocatorFence_[kRing] = {};
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12QueryHeap> queries_;
    ComPtr<ID3D12Resource> readback_;
    const uint64_t* stamps_ = nullptr;
    uint64_t signalled_ = 0;
    uint64_t submissions_ = 0;
    uint32_t current_ = 0;
    std::vector<Pending> pending_;
    std::vector<TimedWork> done_;
    uint64_t gpuFrequency_ = 1;
    uint64_t calGpu_ = 0;
    int64_t calCpu_ = 0;
    double calAtMs_ = -1e9;
    std::string name_;
};

class Gpu {
  public:
    ~Gpu();
    // On the adapter with this LUID, or on WARP (the self-test). debugLayer: D3D12's debug layer where Windows has it.
    bool create(const LUID* adapter, bool warp, D3D_FEATURE_LEVEL level, bool debugLayer = false);
    // Errors the debug layer stored since the last call (each logged), or -1 without the debug layer.
    int debug_errors();
    ID3D12Device* device() const { return device_.Get(); }
    Queue& game() { return game_; }
    Queue& own() { return own_; }
    std::string adapter_name() const { return adapterName_; }

    // The compute load's iteration count for about targetMs of GPU time on the game queue.
    uint32_t calibrate_load(double targetMs, double* measuredMs);
    void record_load(ID3D12GraphicsCommandList* list, uint32_t iterations);
    // RTV for a texture in a typed format; slots are reused only after reset_targets().
    D3D12_CPU_DESCRIPTOR_HANDLE make_target(ID3D12Resource* texture, DXGI_FORMAT format);
    void reset_targets() { targetsUsed_ = 0; }
    bool record_pattern(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE target, DXGI_FORMAT format,
                        uint32_t width, uint32_t height, const Pattern& pattern);
    // A committed 2D texture that can be drawn into and copied from, resting in COMMON.
    ComPtr<ID3D12Resource> make_texture(uint32_t width, uint32_t height, DXGI_FORMAT format);
    // The self-test's readback of an RGBA8 texture in the given state (it is put back into that state).
    bool read_rgba8(ID3D12Resource* texture, D3D12_RESOURCE_STATES state, std::vector<uint32_t>& pixels,
                    uint32_t& width, uint32_t& height);

  private:
    bool make_pipelines();
    ID3D12PipelineState* pattern_pipeline(DXGI_FORMAT format);

    ComPtr<ID3D12Device> device_;
    Queue game_, own_;
    std::string adapterName_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> load_;
    ComPtr<ID3DBlob> vs_, ps_;
    struct Pipeline {
        DXGI_FORMAT format;
        ComPtr<ID3D12PipelineState> state;
    };
    std::vector<Pipeline> patterns_;
    ComPtr<ID3D12Resource> loadBuffer_;
    ComPtr<ID3D12DescriptorHeap> targets_;
    uint32_t targetSize_ = 0, targetsUsed_ = 0;
};

// The typed format a runtime's (maybe typeless) swapchain format is drawn in.
DXGI_FORMAT typed_format(DXGI_FORMAT format);
std::string hresult_text(HRESULT hr);

}  // namespace simqvfr::queue_probe
