// The mirror of ACE's shader-visible heap (replay_mirror.h): its hooks, from instance creation. Every descriptor ACE
// writes into its heap is written into a CPU staging heap at the same index, then copied from there into the mirror,
// except into our reserved blocks.
#include "replay_mirror.h"

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <vector>

#include "../../engine/code_patch.h"
#include "../../log.h"

extern "C" size_t simqvfr_slot_CreateDescriptorHeap(void);
extern "C" size_t simqvfr_slot_CreateShaderResourceView(void);
extern "C" size_t simqvfr_slot_CreateUnorderedAccessView(void);
extern "C" size_t simqvfr_slot_CreateConstantBufferView(void);
extern "C" size_t simqvfr_slot_CopyDescriptorsSimple(void);

namespace simqvfr {
namespace {

using Microsoft::WRL::ComPtr;

using HeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using SrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using UavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using CbvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopySimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                              D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                        const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
HeapFn heapOriginal = nullptr;
SrvFn srvOriginal = nullptr;
UavFn uavOriginal = nullptr;
CbvFn cbvOriginal = nullptr;
CopySimpleFn copySimpleOriginal = nullptr;
CopyFn copyOriginal = nullptr;
bool hooked = false;

// ACE's big heap only: its UAV and SRV bindless tables are 131,072 descriptors each (never a small one, ours or its).
constexpr UINT kMinHeap = 2 * 131072;
constexpr D3D12_DESCRIPTOR_HEAP_TYPE kType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;

struct Mirrored {
    ID3D12DescriptorHeap* ace = nullptr;  // not held: ACE's own
    ID3D12Device* device = nullptr;       // the device that made it (ACE's: it outlives the heap)
    ComPtr<ID3D12DescriptorHeap> staging, mirror;
    SIZE_T cpuLo = 0, cpuHi = 0, stagingCpu = 0, mirrorCpu = 0;  // ACE's CPU range; our heaps' CPU starts
    UINT size = 0, step = 0;
    mirror_math::Block reserved[2];
};
// Hooks look up under the lock shared; a heap made or a block reserved takes it exclusive, so a write in flight never
// lands in a block being reserved.
SRWLOCK lock = SRWLOCK_INIT;
std::vector<Mirrored> heaps;
std::atomic<bool> any{false};
std::atomic<uint64_t> mirrored{0}, reservedHits{0}, ticks{0};
// The watch (replay_mirror_watch): our descriptors written into ACE's OWN heap there; a bit set once ACE writes over one.
std::atomic<uint32_t> watchFirst{0}, watchCount{0};
std::atomic<uint64_t> watchHits{0};
thread_local bool ourWrite = false;  // (our own writes into ACE's heap pass through these hooks too)

// Under the lock (shared): the mirrored heap whose ACE CPU range holds `ptr`, and its index there.
Mirrored* find(SIZE_T ptr, UINT* index) {
    for (Mirrored& m : heaps)
        if (ptr >= m.cpuLo && ptr < m.cpuHi) {
            *index = static_cast<UINT>((ptr - m.cpuLo) / m.step);
            return &m;
        }
    return nullptr;
}
D3D12_CPU_DESCRIPTOR_HANDLE at(SIZE_T start, const Mirrored& m, UINT index) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{start + SIZE_T{index} * m.step};
}
int64_t now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Under the lock: staging [first, first + n) copied into the mirror, our reserved blocks left out.
void to_mirror(const Mirrored& m, UINT first, UINT n) {
    if (const uint32_t wf = watchFirst.load(std::memory_order_relaxed), wc = watchCount.load(std::memory_order_relaxed);
        wc && !ourWrite && first < wf + wc && first + n > wf) {
        uint64_t bits = 0;
        for (uint32_t i = std::max<uint32_t>(first, wf); i < std::min<uint32_t>(first + n, wf + wc); ++i)
            bits |= uint64_t{1} << (i - wf);
        watchHits.fetch_or(bits, std::memory_order_relaxed);
    }
    const uint32_t inside = mirror_math::outside(first, n, m.reserved, 2, [&](uint32_t from, uint32_t k) {
        copySimpleOriginal(m.device, k, at(m.mirrorCpu, m, from), at(m.stagingCpu, m, from), kType);
    });
    mirrored.fetch_add(n - inside, std::memory_order_relaxed);
    if (inside)
        reservedHits.fetch_add(inside, std::memory_order_relaxed);
}

// Under the lock: ACE copied n descriptors from `src` into its heap at `first`: the same into staging, then the mirror.
// (A source in ACE's own shader-visible heap, which D3D12 doesn't allow, is read from our staging copy instead.)
void copied(const Mirrored& m, UINT first, UINT n, SIZE_T src) {
    n = std::min(n, m.size - first);
    if (!n)
        return;
    UINT srcIndex = 0;
    if (const Mirrored* own = find(src, &srcIndex))
        src = at(own->stagingCpu, *own, srcIndex).ptr;
    copySimpleOriginal(m.device, n, at(m.stagingCpu, m, first), D3D12_CPU_DESCRIPTOR_HANDLE{src}, kType);
    to_mirror(m, first, n);
}

HRESULT STDMETHODCALLTYPE heapHook(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out) {
    const HRESULT hr = heapOriginal(d, desc, riid, out);
    if (FAILED(hr) || !desc || !out || !*out || desc->Type != kType || !(desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ||
        desc->NumDescriptors < kMinHeap)
        return hr;
    ComPtr<ID3D12DescriptorHeap> ace;
    if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&ace))))
        return hr;
    Mirrored m;
    m.ace = ace.Get();
    m.device = d;
    m.size = desc->NumDescriptors;
    m.step = d->GetDescriptorHandleIncrementSize(kType);
    D3D12_DESCRIPTOR_HEAP_DESC cpuOnly = *desc;
    cpuOnly.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    HRESULT made = heapOriginal(d, &cpuOnly, IID_PPV_ARGS(&m.staging));
    if (SUCCEEDED(made))
        made = heapOriginal(d, desc, IID_PPV_ARGS(&m.mirror));
    if (FAILED(made)) {
        logf("replay mirror: refused (hr=0x%08lX) beside ACE's heap of %u descriptors: the old slots are used",
             static_cast<unsigned long>(made), desc->NumDescriptors);
        return hr;
    }
    m.cpuLo = ace->GetCPUDescriptorHandleForHeapStart().ptr;
    m.cpuHi = m.cpuLo + SIZE_T{m.size} * m.step;
    m.stagingCpu = m.staging->GetCPUDescriptorHandleForHeapStart().ptr;
    m.mirrorCpu = m.mirror->GetCPUDescriptorHandleForHeapStart().ptr;
    AcquireSRWLockExclusive(&lock);
    // A heap ACE released and made again can take the old one's CPU range: that one's mirror goes.
    std::erase_if(heaps, [&](const Mirrored& o) { return o.cpuLo < m.cpuHi && m.cpuLo < o.cpuHi; });
    heaps.push_back(std::move(m));
    any.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&lock);
    logf("replay mirror: made (%u descriptors, and a CPU staging copy) beside ACE's shader-visible heap: our focus lists "
         "run on it",
         desc->NumDescriptors);
    return hr;
}

void STDMETHODCALLTYPE srvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    srvOriginal(d, r, desc, dest);
    if (!any.load(std::memory_order_acquire))
        return;
    AcquireSRWLockShared(&lock);
    UINT i = 0;
    if (const Mirrored* m = find(dest.ptr, &i)) {
        const int64_t t = now();
        srvOriginal(d, r, desc, at(m->stagingCpu, *m, i));
        to_mirror(*m, i, 1);
        ticks.fetch_add(static_cast<uint64_t>(now() - t), std::memory_order_relaxed);
    }
    ReleaseSRWLockShared(&lock);
}

void STDMETHODCALLTYPE uavHook(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    uavOriginal(d, r, counter, desc, dest);
    if (!any.load(std::memory_order_acquire))
        return;
    AcquireSRWLockShared(&lock);
    UINT i = 0;
    if (const Mirrored* m = find(dest.ptr, &i)) {
        const int64_t t = now();
        uavOriginal(d, r, counter, desc, at(m->stagingCpu, *m, i));
        to_mirror(*m, i, 1);
        ticks.fetch_add(static_cast<uint64_t>(now() - t), std::memory_order_relaxed);
    }
    ReleaseSRWLockShared(&lock);
}

void STDMETHODCALLTYPE cbvHook(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    cbvOriginal(d, desc, dest);
    if (!any.load(std::memory_order_acquire))
        return;
    AcquireSRWLockShared(&lock);
    UINT i = 0;
    if (const Mirrored* m = find(dest.ptr, &i)) {
        const int64_t t = now();
        cbvOriginal(d, desc, at(m->stagingCpu, *m, i));
        to_mirror(*m, i, 1);
        ticks.fetch_add(static_cast<uint64_t>(now() - t), std::memory_order_relaxed);
    }
    ReleaseSRWLockShared(&lock);
}

void STDMETHODCALLTYPE copySimpleHook(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                      D3D12_DESCRIPTOR_HEAP_TYPE type) {
    copySimpleOriginal(d, n, dest, src, type);
    if (type != kType || !n || !any.load(std::memory_order_acquire))
        return;
    AcquireSRWLockShared(&lock);
    UINT i = 0;
    if (const Mirrored* m = find(dest.ptr, &i)) {
        const int64_t t = now();
        copied(*m, i, n, src.ptr);
        ticks.fetch_add(static_cast<uint64_t>(now() - t), std::memory_order_relaxed);
    }
    ReleaseSRWLockShared(&lock);
}

void STDMETHODCALLTYPE copyHook(ID3D12Device* d, UINT destRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* dest, const UINT* destSizes,
                                UINT srcRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* srcSizes,
                                D3D12_DESCRIPTOR_HEAP_TYPE type) {
    copyOriginal(d, destRanges, dest, destSizes, srcRanges, src, srcSizes, type);
    if (type != kType || !dest || !src || !any.load(std::memory_order_acquire))
        return;
    const UINT step = d->GetDescriptorHandleIncrementSize(type);
    AcquireSRWLockShared(&lock);
    const int64_t t = now();
    bool touched = false;
    mirror_math::copy_runs(destRanges, dest, destSizes, srcRanges, src, srcSizes, step, [&](SIZE_T to, SIZE_T from, uint32_t n) {
        UINT i = 0;
        if (const Mirrored* m = find(to, &i)) {
            copied(*m, i, n, from);
            touched = true;
        }
    });
    if (touched)
        ticks.fetch_add(static_cast<uint64_t>(now() - t), std::memory_order_relaxed);
    ReleaseSRWLockShared(&lock);
}

}  // namespace

void replay_mirror_early_hooks() {
    if (hooked)
        return;
    // The loaded one, else only System32's (never a d3d12.dll planted beside the game or on the search path).
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12)
        d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create = d3d12 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> d;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) {
        log_line("replay mirror: no early D3D12 device: no mirror, the old slots are used");
        return;
    }
    void** table = *reinterpret_cast<void***>(d.Get());
    // The writes first, the heap last: a heap is mirrored only with every write into it seen.
    hooked = vtable_hook(table, simqvfr_slot_CreateShaderResourceView(), &srvHook, &srvOriginal) &&
             vtable_hook(table, simqvfr_slot_CreateUnorderedAccessView(), &uavHook, &uavOriginal) &&
             vtable_hook(table, simqvfr_slot_CreateConstantBufferView(), &cbvHook, &cbvOriginal) &&
             vtable_hook(table, simqvfr_slot_CopyDescriptorsSimple(), &copySimpleHook, &copySimpleOriginal) &&
             vtable_hook(table, simqvfr_slot_CopyDescriptorsSimple() - 1, &copyHook, &copyOriginal) &&  // CopyDescriptors
             vtable_hook(table, simqvfr_slot_CreateDescriptorHeap(), &heapHook, &heapOriginal);
    logf("replay mirror: descriptor hooks %s at instance creation", hooked ? "installed" : "FAILED (no mirror)");
}

ID3D12DescriptorHeap* replay_mirror_of(ID3D12DescriptorHeap* ace) {
    ID3D12DescriptorHeap* out = nullptr;
    AcquireSRWLockShared(&lock);
    for (const Mirrored& m : heaps)
        if (m.ace == ace)
            out = m.mirror.Get();
    ReleaseSRWLockShared(&lock);
    return out;
}

void replay_mirror_reserve(ID3D12DescriptorHeap* ace, int which, uint32_t first, uint32_t count) {
    if (which < 0 || which > 1)
        return;
    AcquireSRWLockExclusive(&lock);
    for (Mirrored& m : heaps) {
        if (m.ace != ace)
            continue;
        const mirror_math::Block old = m.reserved[which];
        m.reserved[which] = {first, std::min(count, first < m.size ? m.size - first : 0u)};
        if (old.count)  // where the block was: ACE's descriptors back (our other block stays ours)
            mirror_math::outside(old.first, old.count, m.reserved, 2, [&](uint32_t from, uint32_t k) {
                copySimpleOriginal(m.device, k, at(m.mirrorCpu, m, from), at(m.stagingCpu, m, from), kType);
            });
    }
    ReleaseSRWLockExclusive(&lock);
}

void replay_mirror_watch(uint32_t first, uint32_t count) {
    count = std::min<uint32_t>(count, 64);
    if (watchFirst.load() == first && watchCount.load() == count)
        return;  // (the same slots again, after a rebuild: what ACE wrote there stays known)
    watchCount.store(0);
    watchHits.store(0);
    watchFirst.store(first);
    watchCount.store(count);
}
uint64_t replay_mirror_watch_hits() { return watchHits.load(std::memory_order_relaxed); }
void replay_mirror_our_write(bool on) { ourWrite = on; }

MirrorWindow replay_mirror_window() {
    static const double msPerTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1000.0 / static_cast<double>(f.QuadPart);
    }();
    MirrorWindow w;
    w.mirrored = mirrored.exchange(0, std::memory_order_relaxed);
    w.reservedHits = reservedHits.exchange(0, std::memory_order_relaxed);
    w.ms = static_cast<double>(ticks.exchange(0, std::memory_order_relaxed)) * msPerTick;
    return w;
}

}  // namespace simqvfr
