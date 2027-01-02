// Each wait in a trace scene sends a different list, with no extra Signal until the waiting thread joins.
#pragma once

#include "framegen_paced_d3d12_fake.h"
#include "layer/framegen_paced_d3d12/frame_trace.h"

namespace {

struct TraceOrder {
    UINT sent = 0;
    template <class Submit>
    bool issue(UINT ordinal, UINT capacity, Submit submit) {
        if (ordinal != sent || ordinal >= capacity) return false;
        submit();
        ++sent;
        return true;
    }
    // List i writes [i+1, ~(i+1)] at i. Only the next list may overwrite that second word.
    static bool observed(const UINT* words, UINT count) {
        if (!count || words[count] != ~count) return false;
        for (UINT i = 0; i < count; ++i)
            if (words[i] != i + 1) return false;
        return true;
    }
};

class TraceLists {
  public:
    TraceLists(ID3D12Device* dev, D3D12_COMMAND_LIST_TYPE type, UINT capacity) : lists_(capacity) {
        const auto buffer = [&](D3D12_HEAP_TYPE heap, UINT words, D3D12_RESOURCE_STATES state,
                                ComPtr<ID3D12Resource>& out) {
            const D3D12_HEAP_PROPERTIES hp{heap};
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = words * sizeof(UINT);
            desc.Height = desc.SampleDesc.Count = 1;
            desc.MipLevels = desc.DepthOrArraySize = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            require(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                           IID_PPV_ARGS(&out))),
                    "buffer");
        };
        buffer(D3D12_HEAP_TYPE_UPLOAD, capacity * 2, D3D12_RESOURCE_STATE_GENERIC_READ, upload_);
        buffer(D3D12_HEAP_TYPE_READBACK, capacity + 1, D3D12_RESOURCE_STATE_COPY_DEST, readback_);
        const D3D12_RANGE none{};
        void* data = nullptr;
        require(SUCCEEDED(upload_->Map(0, &none, &data)), "upload");
        auto* words = static_cast<UINT*>(data);
        for (UINT i = 0; i < capacity; ++i) {
            words[2 * i] = i + 1;
            words[2 * i + 1] = ~(i + 1);
        }
        upload_->Unmap(0, nullptr);
        require(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done_))), "fence");
        // One allocator, never reset. Only one of these lists is open at a time.
        require(SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc_))), "allocator");
        for (UINT i = 0; i < capacity; ++i) {
            auto& list = lists_[i];
            require(SUCCEEDED(dev->CreateCommandList(0, type, alloc_.Get(), nullptr, IID_PPV_ARGS(&list))), "list");
            list->CopyBufferRegion(readback_.Get(), i * sizeof(UINT), upload_.Get(), 2 * i * sizeof(UINT),
                                   2 * sizeof(UINT));
            require(SUCCEEDED(list->Close()), "close");
        }
    }

    void send(ID3D12CommandQueue* queue, UINT ordinal, void* expectedSlot = nullptr) {
        const bool sent = order_.issue(ordinal, static_cast<UINT>(lists_.size()), [&] {
            ID3D12CommandList* batch[] = {lists_[ordinal].Get()};
            // A direct call on a final CountingQueue could bypass the copied vtable.
            using Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
            auto* slot = simqvfr::layer::framegen_paced_d3d12::trace::execute_slot_for_tests(queue);
            require(slot && (!expectedSlot || slot == expectedSlot), "execute_slot");
            reinterpret_cast<Execute>(slot)(queue, 1, batch);
        });
        require(sent, "reused_or_missing_list");
    }

    UINT drain(ID3D12CommandQueue* queue) {
        require(SUCCEEDED(queue->Signal(done_.Get(), 1)) && wait_value(done_.Get(), 1, 5000, ": trace submissions") &&
                    done_->GetCompletedValue() == 1,
                "drain");
        void* data = nullptr;
        const D3D12_RANGE range{0, (order_.sent + 1) * sizeof(UINT)};
        require(SUCCEEDED(readback_->Map(0, &range, &data)), "readback");
        const bool valid = TraceOrder::observed(static_cast<const UINT*>(data), order_.sent);
        const D3D12_RANGE none{};
        readback_->Unmap(0, &none);
        require(valid, "missing_or_reordered_marker");
        return order_.sent;
    }

  private:
    static void require(bool ok, const char* what) {
        if (ok) return;
        // An unproved drain must never unwind resources still being used.
        std::printf("framegen_paced_d3d12_hookup gate trace_lists: %s -> CHECK\n", what);
        std::fflush(stdout);
        ExitProcess(1);
    }
    TraceOrder order_;
    ComPtr<ID3D12Resource> upload_, readback_;
    ComPtr<ID3D12Fence> done_;
    ComPtr<ID3D12CommandAllocator> alloc_;
    std::vector<ComPtr<ID3D12GraphicsCommandList>> lists_;
};

}  // namespace
