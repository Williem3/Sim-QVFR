// Frame generation's GPU timing (layer/framegen/state.h): the slot's cost by part (the 'framegen cost' lines) and
// the D3D11 timestamps around a slot's copies and a real frame, read back a few frames later without waiting.
#include "layer/framegen/state.h"

#include <d3d11.h>

#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

namespace {

void cost_read(ID3D11DeviceContext* context) {
    for (CostTimer::Set& s : cost.sets) {
        if (!s.issued)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        if (context->GetData(s.disjoint.Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        UINT64 t[CostTimer::kMarks] = {};
        bool all = true;
        for (int i = 0; i < s.marks && all; ++i)
            all = context->GetData(s.stamp[i].Get(), &t[i], sizeof(t[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!all)
            continue;
        s.issued = false;
        if (d.Disjoint || !d.Frequency || s.marks < 2)
            continue;
        const double toMs = 1000.0 / static_cast<double>(d.Frequency);
        for (int i = 1; i < s.marks; ++i)
            if (t[i] >= t[i - 1])
                cost.sumMs[s.part[i]] += static_cast<double>(t[i] - t[i - 1]) * toMs;
        if (t[s.marks - 1] >= t[0])
            cost.totalMs += static_cast<double>(t[s.marks - 1] - t[0]) * toMs;
        ++cost.slots;
    }
}

}  // namespace

// The slot's first mark (its start), on `context`. Nothing timed when the ring's next set is still in flight.
void cost_begin(ID3D11Device* device, ID3D11DeviceContext* context) {
    cost.open = -1;
    if (cost.failed)
        return;
    cost_read(context);
    CostTimer::Set& s = cost.sets[cost.next];
    if (s.issued)
        return;
    if (!s.disjoint) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t{D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(device->CreateQuery(&q, &s.disjoint));
        for (int i = 0; i < CostTimer::kMarks && ok; ++i)
            ok = SUCCEEDED(device->CreateQuery(&t, &s.stamp[i]));
        if (!ok) {
            cost.failed = true;
            log_line("framegen: cost: the timestamp queries couldn't be made: no cost lines");
            return;
        }
    }
    cost.open = cost.next;
    cost.next = (cost.next + 1) % CostTimer::kRing;
    cost.context = context;
    cost.device = device;
    context->Begin(s.disjoint.Get());
    s.marks = 0;
    context->End(s.stamp[s.marks].Get());
    s.part[s.marks++] = kCostSetup;
}

// The GPU work since the mark before counted as `part`.
void cost_mark(CostPart part) {
    if (cost.open < 0)
        return;
    CostTimer::Set& s = cost.sets[cost.open];
    if (s.marks >= CostTimer::kMarks)
        return;
    cost.context->End(s.stamp[s.marks].Get());
    s.part[s.marks++] = part;
}

void cost_end() {
    if (cost.open < 0)
        return;
    CostTimer::Set& s = cost.sets[cost.open];
    cost.context->End(s.disjoint.Get());
    s.issued = true;
    cost.open = -1;
}

namespace {

void gpu_timing_read(GpuTiming& g, ID3D11DeviceContext* context) {
    for (int i = 0; i < GpuTiming::kRing; ++i) {
        if (!g.issued[i])
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        UINT64 t0 = 0, t1 = 0;
        if (context->GetData(g.disjoint[i].Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context->GetData(g.begin[i].Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context->GetData(g.end[i].Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        g.issued[i] = false;
        if (!d.Disjoint && d.Frequency && t1 >= t0) {
            g.lastMs = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(d.Frequency);
            g.sumMs += g.lastMs;
            ++g.count;
        }
    }
}

}  // namespace

// The queries of the ring's next slot (made at first use), or -1: none free or none to be had.
int gpu_timing_start(GpuTiming& g, ID3D11Device* device, ID3D11DeviceContext* context) {
    if (g.failed)
        return -1;
    gpu_timing_read(g, context);
    const int i = g.next;
    if (g.issued[i])
        return -1;  // still in flight
    if (!g.disjoint[i]) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0};
        if (FAILED(device->CreateQuery(&q, &g.disjoint[i])) || FAILED(device->CreateQuery(&t, &g.begin[i])) ||
            FAILED(device->CreateQuery(&t, &g.end[i]))) {
            g.failed = true;
            return -1;
        }
    }
    g.next = (i + 1) % GpuTiming::kRing;
    context->Begin(g.disjoint[i].Get());
    context->End(g.begin[i].Get());
    return i;
}

void gpu_timing_end(GpuTiming& g, ID3D11DeviceContext* context, int i) {
    if (i < 0)
        return;
    context->End(g.end[i].Get());
    context->End(g.disjoint[i].Get());
    g.issued[i] = true;
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
