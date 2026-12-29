// The queue probe's Direct3D 12 side (probe_gpu.h).
#include "probe_gpu.h"

#include "probe_log.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace simqvfr::queue_probe {
namespace {

// Thread groups of the compute load: enough to fill a large card, so its time scales with the iteration count.
constexpr uint32_t kLoadGroups = 1024;
constexpr uint32_t kLoadBufferBytes = 4096 * 4;
constexpr uint32_t kTargetSlots = 64;
constexpr double kClockRecalibrateMs = 250;
constexpr uint32_t kAllocatorWaitMs = 2000;
constexpr uint32_t kMaxLoadIterations = 4000000;

// One constant buffer for both shaders. The pattern: phase colour, a white bar that steps with `motion`, the frame
// number as six digits (seven segments) in the middle, and its low 16 bits as faint 24-pixel blocks along the top-left
// (20 % brighter for 1, 20 % darker for 0 than the background).
constexpr char kShaders[] = R"hlsl(
cbuffer Constants : register(b0) {
    uint frame; uint motion; uint eye; uint loadIterations;
    float red; float green; float blue; uint size;
};
RWByteAddressBuffer loadOut : register(u0);

[numthreads(256, 1, 1)]
void load_cs(uint id : SV_DispatchThreadID) {
    float x = id * 0.001f;
    for (uint i = 0; i < loadIterations; ++i)
        x = sin(x) * 1.0001f + 0.5f;
    loadOut.Store((id & 4095) * 4, asuint(x));
}

float4 pattern_vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

static const float kBitHigh = 1.2f;
static const float kBitLow = 0.8f;
static const uint kSegments[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};

bool segment_lit(uint mask, float2 q, float w, float h, float t) {
    bool a = q.y < t && q.x > t && q.x < w - t;
    bool b = q.x > w - t && q.y > t && q.y < h * 0.5f;
    bool c = q.x > w - t && q.y > h * 0.5f && q.y < h - t;
    bool d = q.y > h - t && q.x > t && q.x < w - t;
    bool e = q.x < t && q.y > h * 0.5f && q.y < h - t;
    bool f = q.x < t && q.y > t && q.y < h * 0.5f;
    bool g = abs(q.y - h * 0.5f) < t * 0.5f && q.x > t && q.x < w - t;
    return (a && (mask & 1)) || (b && (mask & 2)) || (c && (mask & 4)) || (d && (mask & 8)) ||
           (e && (mask & 16)) || (f && (mask & 32)) || (g && (mask & 64));
}

float4 pattern_ps(float4 position : SV_Position) : SV_Target {
    float2 p = position.xy;
    float width = (float)(size & 0xFFFF);
    float height = (float)(size >> 16);
    if (p.y < 24 && p.x < 16 * 24) {
        // Low contrast, so the blocks that change every frame don't flicker for the wearer; a capture reads them
        // against the background.
        uint bit = (frame >> (uint)(p.x / 24)) & 1;
        return float4(saturate(float3(red, green, blue) * (bit ? kBitHigh : kBitLow)), 1);
    }
    float barX = (float)((motion * 8) % (uint)width);
    if (abs(p.x - barX) < 12 && p.y > height * 0.15f)
        return float4(1, 1, 1, 1);
    float h = height / 5;
    float w = h * 0.6f;
    float gap = w * 0.3f;
    float2 origin = float2(width * 0.5f - 3 * (w + gap), height * 0.5f - h * 0.5f);
    float2 q = p - origin;
    if (q.y >= 0 && q.y < h && q.x >= 0) {
        uint cell = (uint)(q.x / (w + gap));
        float x = q.x - cell * (w + gap);
        if (cell < 6 && x < w) {
            uint value = frame % 1000000;
            for (uint i = cell; i < 5; ++i)
                value /= 10;
            if (segment_lit(kSegments[value % 10], float2(x, q.y), w, h, h * 0.12f))
                return float4(1, 1, 1, 1);
        }
    }
    return float4(red, green, blue, 1);
}
)hlsl";

bool compile(const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(kShaders, sizeof(kShaders) - 1, "queue_probe", nullptr, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors);
    if (FAILED(hr)) {
        logf("shader %s failed: %s %s", entry, hresult_text(hr).c_str(),
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    return true;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = type;
    return props;
}

D3D12_RESOURCE_DESC buffer_desc(uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

}  // namespace

std::string hresult_text(HRESULT hr) {
    char text[32];
    std::snprintf(text, sizeof(text), "hr=0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

DXGI_FORMAT typed_format(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return format;
    }
}

// --- Queue ----------------------------------------------------------------------------------------------------------

bool Queue::create(ID3D12Device* device, D3D12_COMMAND_QUEUE_PRIORITY priority, const char* name) {
    name_ = name;
    D3D12_COMMAND_QUEUE_DESC desc = {};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    desc.Priority = priority;
    HRESULT hr = device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue_));
    if (FAILED(hr)) {
        logf("%s queue: CreateCommandQueue failed %s", name, hresult_text(hr).c_str());
        return false;
    }
    if (FAILED(hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
        return logf("%s queue: CreateFence failed %s", name, hresult_text(hr).c_str()), false;
    for (auto& allocator : allocators_)
        if (FAILED(hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
            return logf("%s queue: CreateCommandAllocator failed %s", name, hresult_text(hr).c_str()), false;
    if (FAILED(hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr,
                                              IID_PPV_ARGS(&list_))))
        return logf("%s queue: CreateCommandList failed %s", name, hresult_text(hr).c_str()), false;
    list_->Close();
    D3D12_QUERY_HEAP_DESC queryDesc = {};
    queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queryDesc.Count = kRing * 2;
    if (FAILED(hr = device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries_))))
        return logf("%s queue: CreateQueryHeap failed %s", name, hresult_text(hr).c_str()), false;
    const D3D12_HEAP_PROPERTIES readback = heap(D3D12_HEAP_TYPE_READBACK);
    const D3D12_RESOURCE_DESC bufferDesc = buffer_desc(kRing * 2 * sizeof(uint64_t), D3D12_RESOURCE_FLAG_NONE);
    if (FAILED(hr = device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback_))))
        return logf("%s queue: timestamp readback failed %s", name, hresult_text(hr).c_str()), false;
    void* mapped = nullptr;
    if (FAILED(hr = readback_->Map(0, nullptr, &mapped)))
        return logf("%s queue: Map failed %s", name, hresult_text(hr).c_str()), false;
    stamps_ = static_cast<const uint64_t*>(mapped);
    queue_->GetTimestampFrequency(&gpuFrequency_);
    calibrate_clock();
    const wchar_t* label = priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ? L"queue probe: own" : L"queue probe: game";
    queue_->SetName(label);
    return true;
}

void Queue::calibrate_clock() {
    uint64_t gpu = 0, cpu = 0;
    if (SUCCEEDED(queue_->GetClockCalibration(&gpu, &cpu))) {
        calGpu_ = gpu;
        calCpu_ = static_cast<int64_t>(cpu);
        calAtMs_ = now_ms();
    }
}

double Queue::gpu_to_ms(uint64_t ticks) const {
    const double deltaTicks = static_cast<double>(static_cast<int64_t>(ticks - calGpu_));
    const double qpc = static_cast<double>(calCpu_) +
                       deltaTicks * static_cast<double>(qpc_frequency()) / static_cast<double>(gpuFrequency_);
    return qpc_to_ms(static_cast<int64_t>(qpc));
}

bool Queue::wait_cpu(uint64_t value, uint32_t timeoutMs) {
    if (fence_->GetCompletedValue() >= value) return true;
    // An event per thread: the game thread and the presenter wait on each other's fences.
    struct ThreadEvent {
        HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~ThreadEvent() {
            if (handle) CloseHandle(handle);
        }
    };
    static thread_local ThreadEvent event;
    if (!event.handle) return false;
    // A wait that timed out leaves its completion to signal the event later, so a wake-up is checked, not trusted.
    const double deadline = now_ms() + timeoutMs;
    while (fence_->GetCompletedValue() < value) {
        const double remaining = deadline - now_ms();
        if (remaining <= 0) return false;
        ResetEvent(event.handle);
        if (FAILED(fence_->SetEventOnCompletion(value, event.handle))) return false;
        if (fence_->GetCompletedValue() >= value) break;
        WaitForSingleObject(event.handle, static_cast<DWORD>(remaining) + 1);
    }
    return true;
}

ID3D12GraphicsCommandList* Queue::begin() {
    current_ = static_cast<uint32_t>(submissions_ % kRing);
    if (!wait_cpu(allocatorFence_[current_], kAllocatorWaitMs)) {
        logf("%s queue: work from 3 submissions ago is not done after %u ms", name_.c_str(), kAllocatorWaitMs);
        return nullptr;
    }
    harvest(done_);  // the slot's old timestamps are read before this list overwrites them
    allocators_[current_]->Reset();
    list_->Reset(allocators_[current_].Get(), nullptr);
    list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, current_ * 2);
    return list_.Get();
}

uint64_t Queue::submit(uint64_t tag) {
    list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, current_ * 2 + 1);
    list_->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, current_ * 2, 2, readback_.Get(),
                            current_ * 2 * sizeof(uint64_t));
    HRESULT hr = list_->Close();
    if (FAILED(hr)) {
        logf("%s queue: Close failed %s", name_.c_str(), hresult_text(hr).c_str());
        return 0;
    }
    Pending entry;
    entry.tag = tag;
    entry.slot = current_;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    entry.submitQpc = qpc.QuadPart;
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    if (FAILED(hr = queue_->Signal(fence_.Get(), ++signalled_))) {
        logf("%s queue: Signal failed %s", name_.c_str(), hresult_text(hr).c_str());
        return 0;
    }
    entry.fenceValue = signalled_;
    allocatorFence_[current_] = signalled_;
    pending_.push_back(entry);
    ++submissions_;
    return signalled_;
}

void Queue::collect(std::vector<TimedWork>& out) {
    out.insert(out.end(), done_.begin(), done_.end());
    done_.clear();
    harvest(out);
}

void Queue::harvest(std::vector<TimedWork>& out) {
    if (now_ms() - calAtMs_ > kClockRecalibrateMs) calibrate_clock();
    const uint64_t done = fence_->GetCompletedValue();
    size_t taken = 0;
    for (const Pending& entry : pending_) {
        if (entry.fenceValue > done) break;
        TimedWork work;
        work.tag = entry.tag;
        work.submitMs = qpc_to_ms(entry.submitQpc);
        const uint64_t start = stamps_[entry.slot * 2], end = stamps_[entry.slot * 2 + 1];
        work.timed = start != 0 && end >= start;
        if (work.timed) {
            work.gpuStartMs = gpu_to_ms(start);
            work.gpuEndMs = gpu_to_ms(end);
        }
        out.push_back(work);
        ++taken;
    }
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<ptrdiff_t>(taken));
}

void Queue::drain() {
    if (fence_ && !wait_cpu(signalled_, kAllocatorWaitMs))
        logf("%s queue: still busy after %u ms at the end", name_.c_str(), kAllocatorWaitMs);
}

// --- Gpu ------------------------------------------------------------------------------------------------------------

Gpu::~Gpu() {
    game_.drain();
    own_.drain();
}

bool Gpu::create(const LUID* luid, bool warp, D3D_FEATURE_LEVEL level, bool debugLayer) {
    if (debugLayer) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
            debug->EnableDebugLayer();
        else
            logf("D3D12 debug layer: not installed on this PC (Graphics Tools), checks without it");
    }
    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return logf("CreateDXGIFactory2 failed %s", hresult_text(hr).c_str()), false;
    ComPtr<IDXGIAdapter1> adapter;
    if (warp)
        hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    else if (luid)
        hr = factory->EnumAdapterByLuid(*luid, IID_PPV_ARGS(&adapter));
    else
        hr = factory->EnumAdapters1(0, &adapter);
    if (FAILED(hr)) return logf("the runtime's graphics card was not found %s", hresult_text(hr).c_str()), false;
    DXGI_ADAPTER_DESC1 desc = {};
    adapter->GetDesc1(&desc);
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
    adapterName_ = name;
    if (FAILED(hr = D3D12CreateDevice(adapter.Get(), level, IID_PPV_ARGS(&device_))))
        return logf("D3D12CreateDevice on %s failed %s", name, hresult_text(hr).c_str()), false;
    if (!game_.create(device_.Get(), D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, "game") ||
        !own_.create(device_.Get(), D3D12_COMMAND_QUEUE_PRIORITY_HIGH, "own"))
        return false;
    return make_pipelines();
}

int Gpu::debug_errors() {
    ComPtr<ID3D12InfoQueue> info;
    if (FAILED(device_.As(&info))) return -1;
    int errors = 0;
    const UINT64 count = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T bytes = 0;
        info->GetMessage(i, nullptr, &bytes);
        std::vector<char> buffer(bytes);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
        if (FAILED(info->GetMessage(i, message, &bytes))) continue;
        if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
            message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            ++errors;
            logf("D3D12 debug layer: %s", message->pDescription);
        }
    }
    info->ClearStoredMessages();
    return errors;
}

bool Gpu::make_pipelines() {
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = sizeof(Pattern) / 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = 2;
    rootDesc.pParameters = params;
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (SUCCEEDED(hr))
        hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_));
    if (FAILED(hr)) return logf("root signature failed %s", hresult_text(hr).c_str()), false;
    ComPtr<ID3DBlob> cs;
    if (!compile("load_cs", "cs_5_0", cs) || !compile("pattern_vs", "vs_5_0", vs_) ||
        !compile("pattern_ps", "ps_5_0", ps_))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc = {};
    computeDesc.pRootSignature = root_.Get();
    computeDesc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(hr = device_->CreateComputePipelineState(&computeDesc, IID_PPV_ARGS(&load_))))
        return logf("load pipeline failed %s", hresult_text(hr).c_str()), false;
    const D3D12_HEAP_PROPERTIES defaultHeap = heap(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC bufferDesc = buffer_desc(kLoadBufferBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(hr = device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&loadBuffer_))))
        return logf("load buffer failed %s", hresult_text(hr).c_str()), false;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = kTargetSlots;
    if (FAILED(hr = device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&targets_))))
        return logf("RTV heap failed %s", hresult_text(hr).c_str()), false;
    targetSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

ID3D12PipelineState* Gpu::pattern_pipeline(DXGI_FORMAT format) {
    for (const Pipeline& pipeline : patterns_)
        if (pipeline.format == format) return pipeline.state.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = root_.Get();
    desc.VS = {vs_->GetBufferPointer(), vs_->GetBufferSize()};
    desc.PS = {ps_->GetBufferPointer(), ps_->GetBufferSize()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc.Count = 1;
    Pipeline pipeline{format, nullptr};
    const HRESULT hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline.state));
    if (FAILED(hr)) {
        logf("pattern pipeline for format %d failed %s", static_cast<int>(format), hresult_text(hr).c_str());
        return nullptr;
    }
    patterns_.push_back(pipeline);
    return patterns_.back().state.Get();
}

uint32_t Gpu::calibrate_load(double targetMs, double* measuredMs) {
    uint32_t iterations = 2000;
    double measured = 0;
    for (int round = 0; round < 8; ++round) {
        ID3D12GraphicsCommandList* list = game_.begin();
        if (!list) return 0;
        record_load(list, iterations);
        const uint64_t value = game_.submit(round);
        if (!value || !game_.wait_cpu(value, 5000)) return 0;
        std::vector<TimedWork> done;
        game_.collect(done);
        if (done.empty() || !done.back().timed) return 0;
        measured = done.back().gpuEndMs - done.back().gpuStartMs;
        if (std::abs(measured - targetMs) < targetMs * 0.03) break;
        const double scale = measured < 0.2 ? 8.0 : std::clamp(targetMs / measured, 0.1, 8.0);
        iterations = static_cast<uint32_t>(std::clamp(iterations * scale, 1.0, double(kMaxLoadIterations)));
    }
    if (measuredMs) *measuredMs = measured;
    return iterations;
}

void Gpu::record_load(ID3D12GraphicsCommandList* list, uint32_t iterations) {
    if (iterations == 0) return;
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(load_.Get());
    list->SetComputeRoot32BitConstant(0, iterations, 3);
    list->SetComputeRootUnorderedAccessView(1, loadBuffer_->GetGPUVirtualAddress());
    list->Dispatch(kLoadGroups, 1, 1);
}

D3D12_CPU_DESCRIPTOR_HANDLE Gpu::make_target(ID3D12Resource* texture, DXGI_FORMAT format) {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = targets_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(targetsUsed_ % kTargetSlots) * targetSize_;
    ++targetsUsed_;
    D3D12_RENDER_TARGET_VIEW_DESC desc = {};
    desc.Format = format;
    desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(texture, &desc, handle);
    return handle;
}

bool Gpu::record_pattern(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE target, DXGI_FORMAT format,
                         uint32_t width, uint32_t height, const Pattern& pattern) {
    ID3D12PipelineState* state = pattern_pipeline(format);
    if (!state) return false;
    Pattern constants = pattern;
    constants.size = (width & 0xFFFF) | ((height & 0xFFFF) << 16);
    list->SetGraphicsRootSignature(root_.Get());
    list->SetPipelineState(state);
    list->SetGraphicsRoot32BitConstants(0, sizeof(Pattern) / 4, &constants, 0);
    list->SetGraphicsRootUnorderedAccessView(1, loadBuffer_->GetGPUVirtualAddress());
    const D3D12_VIEWPORT viewport = {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    const D3D12_RECT scissor = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &target, FALSE, nullptr);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    return true;
}

ComPtr<ID3D12Resource> Gpu::make_texture(uint32_t width, uint32_t height, DXGI_FORMAT format) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_HEAP_PROPERTIES defaultHeap = heap(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    const HRESULT hr = device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture));
    if (FAILED(hr))
        logf("texture %ux%u format %d failed %s", width, height, static_cast<int>(format), hresult_text(hr).c_str());
    return texture;
}

bool Gpu::read_rgba8(ID3D12Resource* texture, D3D12_RESOURCE_STATES state, std::vector<uint32_t>& pixels,
                     uint32_t& width, uint32_t& height) {
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT64 bytes = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    const D3D12_HEAP_PROPERTIES readbackHeap = heap(D3D12_HEAP_TYPE_READBACK);
    const D3D12_RESOURCE_DESC bufferDesc = buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE);
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))))
        return false;
    ID3D12GraphicsCommandList* list = game_.begin();
    if (!list) return false;
    const D3D12_RESOURCE_BARRIER to = transition(texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_RESOURCE_BARRIER back = transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) list->ResourceBarrier(1, &to);
    D3D12_TEXTURE_COPY_LOCATION source = {}, target = {};
    source.pResource = texture;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    target.pResource = buffer.Get();
    target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    target.PlacedFootprint = footprint;
    list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) list->ResourceBarrier(1, &back);
    const uint64_t value = game_.submit(0);
    if (!value || !game_.wait_cpu(value, 5000)) return false;
    std::vector<TimedWork> unused;
    game_.collect(unused);
    width = static_cast<uint32_t>(desc.Width);
    height = desc.Height;
    void* mapped = nullptr;
    if (FAILED(buffer->Map(0, nullptr, &mapped))) return false;
    pixels.resize(static_cast<size_t>(width) * height);
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(&pixels[static_cast<size_t>(y) * width],
                    static_cast<const uint8_t*>(mapped) + footprint.Offset + y * footprint.Footprint.RowPitch,
                    width * 4);
    buffer->Unmap(0, nullptr);
    return true;
}

}  // namespace simqvfr::queue_probe
