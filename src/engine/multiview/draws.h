// What other files use from draws.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"

namespace simqvfr::mv12 {
namespace impl {

inline void doubled(const ListState&) {
    doubledAll.fetch_add(1, std::memory_order_relaxed);
}
void group_flush(List* l, ListState& s, uint8_t why);
void flags_second();
void STDMETHODCALLTYPE drawHook(List* l, UINT v, UINT i, UINT sv, UINT si);
void STDMETHODCALLTYPE drawIndexedHook(List* l, UINT c, UINT i, UINT si, INT bv, UINT sinst);
struct ArgPlan;
bool signature_layout(ID3D12CommandSignature* sig, IndirectLayout& out);  // (below)
int arg_plan(const ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
             ID3D12Resource* count, UINT64 countOffset, ArgPlan& plan);
bool arg_copy(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset);
int arg_batch(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset);
void ei_left(const ListState& s, int why, bool counted);
struct ArgPlan {
    IndirectLayout lay;
    UINT max = 0;
    ID3D12Resource *args = nullptr, *count = nullptr;
    UINT64 argOffset = 0, countOffset = 0, bytes = 0, groups = 0, blocks = 0;
};
void STDMETHODCALLTYPE indirectHook(List* l, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args,
                                    UINT64 argOffset, ID3D12Resource* count, UINT64 countOffset);
void STDMETHODCALLTYPE copyResourceHook(List* l, ID3D12Resource* dst, ID3D12Resource* src);

}  // namespace impl
}  // namespace simqvfr::mv12
