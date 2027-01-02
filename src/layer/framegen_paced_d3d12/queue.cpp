// The D3D12 paced frame generator's queues: see queue.h.
#include "layer/framegen_paced_d3d12/queue.h"

#include <string>

#include "engine/d3d12_multiview.h"

#include "layer/framegen_paced/clocks.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

constexpr DWORD kAllocatorWaitMs = 2000;
constexpr DWORD kCloseWaitMs = 2000;
constexpr int64_t kCalibrateNs = 250'000'000;  // the GPU's clock against ours, again after so long

// Waits for a fence value on the CPU; an event of the calling thread's own, and a late wake-up of an earlier wait
// checked rather than trusted.
FenceStatus wait_fence(ID3D12Fence* fence, uint64_t value, DWORD ms) {
    if (!fence) return FenceStatus::Failed;
    const auto status = [&] { return fence_status(fence->GetCompletedValue(), value); };
    const auto initial = status();
    if (initial != FenceStatus::Pending || !ms) return initial;
    struct Event {
        HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~Event() {
            if (h) CloseHandle(h);
        }
    };
    static thread_local Event event;
    if (!event.h || !ResetEvent(event.h)) return FenceStatus::Failed;
    const int64_t until = framegen_paced::clock_ns() + (int64_t)ms * 1'000'000;
    if (FAILED(fence->SetEventOnCompletion(value, event.h))) return FenceStatus::Failed;
    while (status() == FenceStatus::Pending) {
        const int64_t left = until - framegen_paced::clock_ns();
        if (left <= 0) break;
        const DWORD r = WaitForSingleObject(event.h, (DWORD)((left + 999'999) / 1'000'000));
        if (r == WAIT_TIMEOUT) break;
        if (r != WAIT_OBJECT_0) return FenceStatus::Failed;
    }
    return status();
}

}  // namespace

bool OurQueue::open(ID3D12Device* device, const char*& why) {
    const mv12::OwnScope own;  // our queue, its fence, allocators, list and timestamps: never the game's
    D3D12_COMMAND_QUEUE_DESC d{};
    d.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    why = "our queue could not be made";
    if (!device || FAILED(device->CreateCommandQueue(&d, IID_PPV_ARGS(&queue_)))) return false;
    queue_->SetName(L"Sim-QVFR paced frame generation");
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;
    for (int i = 0; i < kRing; ++i) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators_[i]))))
            return false;
        allocators_[i]->SetName((L"Sim-QVFR paced frame generation: our allocator " + std::to_wstring(i)).c_str());
    }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr,
                                         IID_PPV_ARGS(&list_))))
        return false;
    list_->SetName(L"Sim-QVFR paced frame generation: our list");  // (named in the debug layer's and PIX's lines)
    list_->Close();
    D3D12_QUERY_HEAP_DESC q{};
    q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    q.Count = 2 * kRing;
    if (FAILED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&queries_)))) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = 2 * kRing * sizeof(uint64_t);
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&readback_))))
        return false;
    void* mapped = nullptr;
    if (FAILED(readback_->Map(0, nullptr, &mapped))) return false;
    stamps_ = static_cast<const uint64_t*>(mapped);
    queue_->GetTimestampFrequency(&frequency_);
    calibrate();
    why = nullptr;
    return true;
}

void OurQueue::close() {
    close_within(kCloseWaitMs);
}

bool OurQueue::close_within(DWORD ms) {
    const bool idle = !queue_ || wait(value_, ms);
    sent_.clear();
    return idle;
}

bool OurQueue::calibrate() {
    uint64_t gpu = 0, cpu = 0;
    if (!queue_ || FAILED(queue_->GetClockCalibration(&gpu, &cpu))) return false;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    calGpu_ = gpu;
    calNs_ = (int64_t)(cpu / (uint64_t)f.QuadPart * 1'000'000'000 +
                       cpu % (uint64_t)f.QuadPart * 1'000'000'000 / (uint64_t)f.QuadPart);
    calAtNs_ = framegen_paced::clock_ns();
    return true;
}

int64_t OurQueue::gpu_to_ns(uint64_t ticks) const {
    const double delta = (double)(int64_t)(ticks - calGpu_) * 1e9 / (double)(frequency_ ? frequency_ : 1);
    return calNs_ + (int64_t)delta;
}

ID3D12GraphicsCommandList* OurQueue::begin() {
    if (!list_ || recording_ || failed()) return nullptr;
    current_ = (int)(submissions_ % kRing);
    if (!wait(allocatorValue_[current_], kAllocatorWaitMs)) return nullptr;
    if (FAILED(allocators_[current_]->Reset()) || FAILED(list_->Reset(allocators_[current_].Get(), nullptr)))
        return nullptr;
    recording_ = true;
    list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, current_ * 2);
    return list_.Get();
}

void OurQueue::discard() {
    if (recording_) {
        recording_ = false;
        if (FAILED(list_->Close())) untracked_ = true;  // never reset a list in an unknown state
    }
}

uint64_t OurQueue::submit(const std::atomic<bool>* quit) {
    list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, current_ * 2 + 1);
    list_->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, current_ * 2, 2, readback_.Get(),
                            current_ * 2 * sizeof(uint64_t));
    recording_ = false;
    if (FAILED(list_->Close())) return 0;
    // A slot's last times are taken before the list that reuses it is sent (its allocator was waited for in begin).
    while (sent_.size() >= kRing) sent_.pop_front();
    ID3D12CommandList* lists[] = {list_.Get()};
    const int64_t at = framegen_paced::clock_ns();
    if (quit && quit->load()) return 0;  // even Close may have blocked across session shutdown
    queue_->ExecuteCommandLists(1, lists);
    if (FAILED(queue_->Signal(fence_.Get(), value_ + 1))) {
        abandon();
        return 0;
    }
    ++value_;
    allocatorValue_[current_] = value_;
    sent_.push_back({value_, at, current_});
    ++submissions_;
    return value_;
}

bool OurQueue::wait(uint64_t value, DWORD ms) {
    return wait_status(value, ms) == FenceStatus::Complete;
}

FenceStatus OurQueue::wait_status(uint64_t value, DWORD ms) {
    if (untracked_) return FenceStatus::Failed;
    const auto status = wait_fence(fence_.Get(), value, ms);
    return untracked_ ? FenceStatus::Failed : status;
}

bool OurQueue::take(int64_t& atNs, int64_t& delayNs, int64_t& gpuNs) {
    uint64_t value = 0;
    return take(atNs, delayNs, gpuNs, value);
}

bool OurQueue::take(int64_t& atNs, int64_t& delayNs, int64_t& gpuNs, uint64_t& value) {
    if (sent_.empty() || done() < sent_.front().value) return false;
    if (framegen_paced::clock_ns() - calAtNs_ > kCalibrateNs) calibrate();
    const Sent s = sent_.front();
    sent_.pop_front();
    value = s.value;
    const uint64_t from = stamps_[s.slot * 2], to = stamps_[s.slot * 2 + 1];
    if (!from || to < from) return false;
    atNs = s.atNs;
    delayNs = gpu_to_ns(from) - s.atNs;
    gpuNs = (int64_t)((double)(to - from) * 1e9 / (double)(frequency_ ? frequency_ : 1));
    return true;
}

bool GameFence::open(ID3D12Device* device) {
    const mv12::OwnScope own;
    return device && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)));
}

uint64_t GameFence::signal(ID3D12CommandQueue* game) {
    if (untracked_ || !fence_ || !game || FAILED(game->Signal(fence_.Get(), value_ + 1))) {
        untracked_ = true;  // earlier input copies cannot be retired against a preceding frame's value
        return 0;
    }
    return ++value_;
}

bool GameFence::event(uint64_t value, HANDLE event) {
    return !untracked_ && fence_ && event && value && value != UINT64_MAX &&
           fence_->GetCompletedValue() != UINT64_MAX && SUCCEEDED(fence_->SetEventOnCompletion(value, event));
}

bool GameFence::wait(uint64_t value, DWORD ms) {
    return !untracked_ && wait_fence(fence_.Get(), value, ms) == FenceStatus::Complete && !untracked_;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
