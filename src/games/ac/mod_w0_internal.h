// Assetto Corsa's mod: what W0's parts (mod_w0.cpp, mod_w0_draws.cpp, mod_w0_copies.cpp, mod_w0_checks.cpp) share.
#pragma once

#include <d3dcommon.h>
#include <windows.h>

#include <cstdint>

namespace acmod {

namespace w0_impl {

constexpr uint64_t kSummaryEvery = 600;
constexpr uint32_t kSaidMax = 16;  // unseen readers and skipped views said per session

template <class T> void release(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double ms_since(const LARGE_INTEGER& from);

constexpr uint32_t kMidMaxRetries = 20;               // at most this many times a session

bool is_dust_frame(uint64_t n);

bool compile(const char* entry, const char* profile, ID3DBlob** out);

}  // namespace w0_impl

}  // namespace acmod
