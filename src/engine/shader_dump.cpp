// [experiment] shader_dump (shader_dump.h).
#include "engine/shader_dump.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>

#include "log.h"

namespace simqvfr {
namespace {

constexpr size_t kMaxShaderBytes = 16u << 20;
constexpr int kMaxFiles = 20000;  // a net: a game that makes pipelines without end stops filling the disk

std::atomic<bool> on{false};
std::atomic<int> saved{0};
SRWLOCK lock = SRWLOCK_INIT;
std::unordered_set<std::string> seen;  // under lock

// Reads the caller's shader bytes; false when they can't be read (a fault in a pointer the game handed over).
bool copy_bytes(const void* from, size_t size, void* to) {
    __try {
        std::memcpy(to, from, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string name_of(const std::string& bytes) {
    char hex[40] = {};
    bool zero = true, bypass = true;
    for (int i = 4; i < 20; ++i) {
        const uint8_t b = static_cast<uint8_t>(bytes[i]);
        zero = zero && b == 0;
        bypass = bypass && b == 1;
        std::snprintf(hex + (i - 4) * 2, 3, "%02x", b);
    }
    if (!zero && !bypass) return hex;
    uint64_t h = 14695981039346656037ull;
    for (const char c : bytes) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
    std::snprintf(hex, sizeof(hex), "fnv%016llx", static_cast<unsigned long long>(h));
    return hex;
}

}  // namespace

void shader_dump_start(const wchar_t* ini, const char* who) {
    const bool asked = ini && GetPrivateProfileIntW(L"experiment", L"shader_dump", 0, ini) != 0;
    if (!asked) return;
    if (!log_debug()) {
        log_line("shader dump: shader_dump=1 ignored: not a Detailed logs launch");
        return;
    }
    on.store(true);
    logf(
        "shader dump: on (shader_dump=1, Detailed logs) in %s: each pipeline's vertex and pixel shaders saved once to "
        "logs\\shaders",
        who ? who : "this module");
}

bool shader_dump_on() {
    return on.load(std::memory_order_relaxed);
}
void shader_dump_for_tests(bool dump) {
    on.store(dump);
}

std::string shader_dump_note(const char* stage, const void* bytecode, size_t size) {
    if (!on.load(std::memory_order_relaxed) || !bytecode || size < 32 || size > kMaxShaderBytes) return {};
    std::string bytes(size, '\0');
    if (!copy_bytes(bytecode, size, bytes.data()) || std::memcmp(bytes.data(), "DXBC", 4) != 0) return {};
    const std::string name = name_of(bytes);
    AcquireSRWLockExclusive(&lock);
    const bool fresh = seen.insert(name).second;
    ReleaseSRWLockExclusive(&lock);
    if (!fresh) return name;
    if (saved.fetch_add(1) >= kMaxFiles) {
        if (saved.load() == kMaxFiles + 1) logf("shader dump: %d files saved: no more this session", kMaxFiles);
        return name;
    }
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"shaders";
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path file = dir / (name + ".dxil");
    std::ofstream(file, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    logf("shader dump: %s %s %zu B saved to logs\\shaders\\%s.dxil", stage ? stage : "?", name.c_str(), size,
         name.c_str());
    return name;
}

namespace {
std::atomic<int> censusLines{0};
bool census_line() {
    return censusLines.fetch_add(1) < kMaxFiles;
}
bool is_target(const D3D12_RESOURCE_DESC& d) {
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
}
}  // namespace

// The layout's per-instance elements as text (C types only: __try can't unwind C++ objects); false if unreadable.
static bool per_instance_text(const D3D12_INPUT_LAYOUT_DESC* layout, char* out, size_t size, UINT* count) {
    out[0] = 0;
    *count = 0;
    __try {
        if (!layout || !layout->pInputElementDescs) return true;
        *count = layout->NumElements;
        size_t used = 0;
        for (UINT i = 0; i < layout->NumElements && used + 1 < size; ++i) {
            const D3D12_INPUT_ELEMENT_DESC& e = layout->pInputElementDescs[i];
            if (e.InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) continue;
            const int n =
                std::snprintf(out + used, size - used, " %.40s%u/slot%u/step%u", e.SemanticName ? e.SemanticName : "?",
                              e.SemanticIndex, e.InputSlot, e.InstanceDataStepRate);
            if (n < 0) break;
            used += static_cast<size_t>(n);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void shader_dump_pso(const void* pso, const std::string& vs, const std::string& ps,
                     const D3D12_INPUT_LAYOUT_DESC* layout) {
    if (!on.load(std::memory_order_relaxed) || !pso || !census_line()) return;
    char inputs[512];
    UINT count = 0;
    const bool readable = per_instance_text(layout, inputs, sizeof(inputs), &count);
    logf("shader dump: pso %p vs %s ps %s inputs %u per-instance:%s", pso, vs.empty() ? "-" : vs.c_str(),
         ps.empty() ? "-" : ps.c_str(), count,
         !readable   ? " (unreadable)"
         : inputs[0] ? inputs
                     : " none");
}

void shader_dump_target(const char* how, const void* resource, const D3D12_RESOURCE_DESC* desc, ID3D12Heap* heap,
                        uint64_t offset) {
    if (!on.load(std::memory_order_relaxed) || !desc || !resource || !is_target(*desc) || !census_line()) return;
    if (heap) {
        const D3D12_HEAP_DESC h = heap->GetDesc();
        logf(
            "shader dump: target %p %s %llux%u x%u fmt %d samples %u flags 0x%x: placed in heap %p at %llu (heap %llu "
            "B, "
            "flags 0x%x)",
            resource, how, static_cast<unsigned long long>(desc->Width), desc->Height, desc->DepthOrArraySize,
            static_cast<int>(desc->Format), desc->SampleDesc.Count, static_cast<unsigned>(desc->Flags),
            static_cast<void*>(heap), static_cast<unsigned long long>(offset),
            static_cast<unsigned long long>(h.SizeInBytes), static_cast<unsigned>(h.Flags));
    } else {
        logf("shader dump: target %p %s %llux%u x%u fmt %d samples %u flags 0x%x: committed", resource, how,
             static_cast<unsigned long long>(desc->Width), desc->Height, desc->DepthOrArraySize,
             static_cast<int>(desc->Format), desc->SampleDesc.Count, static_cast<unsigned>(desc->Flags));
    }
}

void shader_dump_copy(const char* what, ID3D12Resource* dst, ID3D12Resource* src) {
    if (!on.load(std::memory_order_relaxed) || !dst || !src) return;
    const D3D12_RESOURCE_DESC d = dst->GetDesc(), s = src->GetDesc();
    if (!is_target(d) && !is_target(s)) return;
    static SRWLOCK pairLock = SRWLOCK_INIT;
    static std::unordered_set<std::string> pairs;
    char key[64];
    std::snprintf(key, sizeof(key), "%p>%p", static_cast<void*>(src), static_cast<void*>(dst));
    AcquireSRWLockExclusive(&pairLock);
    const bool fresh = pairs.insert(key).second;
    ReleaseSRWLockExclusive(&pairLock);
    if (!fresh || !census_line()) return;
    logf("shader dump: copy %s %p %llux%u fmt %d -> %p %llux%u fmt %d", what, static_cast<void*>(src),
         static_cast<unsigned long long>(s.Width), s.Height, static_cast<int>(s.Format), static_cast<void*>(dst),
         static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
}

}  // namespace simqvfr
