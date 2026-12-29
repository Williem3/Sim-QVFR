// What other files use from deferred_submit.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/twins.h"

namespace simqvfr::mv12 {
namespace impl {

extern std::mutex submitLocksLock;
extern std::unordered_map<const void*, std::unique_ptr<std::recursive_mutex>> submitLocks;
std::recursive_mutex& submit_lock(const void* q);  // (a queue's: executeHook's ordered steps; never freed)
void STDMETHODCALLTYPE executeHook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
void STDMETHODCALLTYPE enhancedBarrierHook(ID3D12GraphicsCommandList7* l, UINT32 n, const D3D12_BARRIER_GROUP* groups);
void STDMETHODCALLTYPE renderPassHook(ID3D12GraphicsCommandList4* l, UINT n,
                                      const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags);

// A render pass ends: our work may be recorded again, and focus groups record again (always hooked: a list's stereo
// passes after one are otherwise kept per draw for the rest of it).
using EndPassFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*);
extern EndPassFn endPassOriginal;
void STDMETHODCALLTYPE endPassHook(ID3D12GraphicsCommandList4* l);
bool debug_setup();

inline std::string hash_name(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || b.BytecodeLength < 20) return "none";
    const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < b.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
    char t[24];
    std::snprintf(t, sizeof(t), "%016llx", static_cast<unsigned long long>(h));
    return t;
}
inline bool read_file(const std::filesystem::path& f, std::vector<uint8_t>& out) {
    std::ifstream in(f, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), {});
    return true;
}
bool write_file(const std::filesystem::path& f, const std::vector<uint8_t>& data);

}  // namespace impl
}  // namespace simqvfr::mv12
