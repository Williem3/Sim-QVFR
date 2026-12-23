// The paced frame generator's clocks (engine.h): the time, a duration over many frames, a pass's GPU time.
//
// Ported from AMS2 QVFR (src/proxy/framegen_timer.h), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace simqvfr::layer::framegen_paced {

inline int64_t clock_ns() {
    static const int64_t frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart / frequency * 1'000'000'000 + t.QuadPart % frequency * 1'000'000'000 / frequency;
}
inline double ms_of(int64_t ns) {
    return (double)ns / 1e6;
}

struct Span {  // a duration over many frames
    int64_t sum = 0, max = 0;
    uint64_t count = 0;
    void add(int64_t ns) {
        sum += ns;
        max = std::max(max, ns);
        ++count;
    }
    double average() const { return count ? ms_of(sum) / (double)count : 0.0; }
};

// The GPU time of the presenter's work for a refresh, a few refreshes later. Presenter's thread.
class GpuTimer {
  public:
    void begin(ID3D11Device* dev, ID3D11DeviceContext* c) {
        Entry& e = entries_[at_];
        open_ = false;
        if (e.used) return;
        if (!e.span) {
            const D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0}, d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            if (FAILED(dev->CreateQuery(&t, &e.from)) || FAILED(dev->CreateQuery(&t, &e.to)) ||
                FAILED(dev->CreateQuery(&d, &e.span)))
                return;
        }
        c->Begin(e.span.Get());
        c->End(e.from.Get());
        open_ = true;
    }
    void end(ID3D11DeviceContext* c) {
        if (!std::exchange(open_, false)) return;
        Entry& e = entries_[at_];
        c->End(e.to.Get());
        c->End(e.span.Get());
        e.used = true;
        at_ = (at_ + 1) % kEntries;
    }
    bool take(ID3D11DeviceContext* c, double& ms) {
        Entry& e = entries_[read_];
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d;
        UINT64 from, to;
        if (!e.used || c->GetData(e.span.Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            c->GetData(e.from.Get(), &from, sizeof(from), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            c->GetData(e.to.Get(), &to, sizeof(to), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return false;
        e.used = false;
        read_ = (read_ + 1) % kEntries;
        ms = d.Disjoint || !d.Frequency ? -1 : 1000.0 * (double)(to - from) / (double)d.Frequency;
        return true;
    }

  private:
    static constexpr int kEntries = 8;
    struct Entry {
        Microsoft::WRL::ComPtr<ID3D11Query> from, to, span;
        bool used = false;
    } entries_[kEntries];
    int at_ = 0, read_ = 0;
    bool open_ = false;
};

}  // namespace simqvfr::layer::framegen_paced
