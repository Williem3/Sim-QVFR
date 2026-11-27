#include "engine/d3d11_section_timer.h"

#include <algorithm>

namespace simqvfr {

using Microsoft::WRL::ComPtr;

bool D3D11SectionTimer::start(ID3D11Device* device, unsigned sampleEvery, unsigned maxPairs) {
    stop();
    if (!device)
        return false;
    const D3D11_QUERY_DESC dq = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, tq = {D3D11_QUERY_TIMESTAMP, 0};
    for (Slot& s : slots_)
        if (FAILED(device->CreateQuery(&dq, &s.disjoint)) || FAILED(device->CreateQuery(&tq, &s.start)) ||
            FAILED(device->CreateQuery(&tq, &s.end))) {
            slots_ = {};
            return false;
        }
    device_ = device;
    sampleEvery_ = std::max(1u, sampleEvery);
    maxPairs_ = maxPairs;
    return true;
}

void D3D11SectionTimer::stop() {
    slots_ = {};
    device_.Reset();
    open_ = -1;
    pairOpen_ = false;
    next_ = 0;
    frameNo_ = 0;
    take();
}

void D3D11SectionTimer::read_finished(ID3D11DeviceContext* context) {
    for (Slot& s : slots_) {
        if (!s.pending)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        UINT64 t0 = 0, t1 = 0;
        const UINT flag = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (context->GetData(s.disjoint.Get(), &dj, sizeof(dj), flag) != S_OK ||
            context->GetData(s.end.Get(), &t1, sizeof(t1), flag) != S_OK ||
            context->GetData(s.start.Get(), &t0, sizeof(t0), flag) != S_OK)
            continue;  // not yet (the end stamp is the frame's last: the others are done when it is)
        std::vector<UINT64> stamps(s.used * 2, 0);
        bool all = true;
        for (unsigned i = 0; all && i < s.used * 2; ++i)
            all = context->GetData(s.stamps[i].Get(), &stamps[i], sizeof(UINT64), flag) == S_OK;
        if (!all)
            continue;
        s.pending = false;
        if (dj.Disjoint || !dj.Frequency || t1 < t0)
            continue;
        const double toMs = 1000.0 / static_cast<double>(dj.Frequency);
        const double period = static_cast<double>(t1 - t0) * toMs;
        if (s.group < 0)
            continue;  // not counted
        ++frames_;
        if (!s.sampled) {
            groupMs_[s.group] += period;
            ++groupFrames_[s.group];
            if (s.group == 0)
                periodMs_ += period;
            continue;
        }
        ++sampled_;
        periodSampledMs_ += period;
        capped_ += s.capped;
        for (unsigned i = 0; i < s.used; ++i) {
            const UINT64 a = stamps[2 * i], b = stamps[2 * i + 1];
            const double ms = b >= a ? static_cast<double>(b - a) * toMs : 0;
            const Pair& p = s.pairs[i];
            ms_[p.section] += ms;
            count_[p.section] += 1;
            Label& l = labels_[std::to_string(p.section) + "|" + p.label];
            l.section = p.section;
            if (l.name.empty())
                l.name = p.label;
            l.ms += ms;
            l.count += 1;
        }
    }
}

void D3D11SectionTimer::frame(ID3D11DeviceContext* context, bool sample, int group) {
    if (!device_)
        return;
    if (open_ >= 0) {  // the frame before ends where this one begins
        Slot& s = slots_[open_];
        if (pairOpen_) {
            context->End(s.stamps[2 * s.used + 1].Get());
            ++s.used;
            pairOpen_ = false;
        }
        context->End(s.end.Get());
        context->End(s.disjoint.Get());
        s.pending = true;
        open_ = -1;
    }
    read_finished(context);
    ++frameNo_;
    for (unsigned i = 0; i < slots_.size(); ++i) {
        const unsigned at = (next_ + i) % static_cast<unsigned>(slots_.size());
        Slot& s = slots_[at];
        if (s.pending)
            continue;
        s.used = s.capped = 0;
        s.group = group >= 0 && group < kGroups ? group : -1;
        s.sampled = sample && s.group >= 0 && frameNo_ % sampleEvery_ == 0;
        context->Begin(s.disjoint.Get());
        context->End(s.start.Get());
        open_ = static_cast<int>(at);
        next_ = (at + 1) % static_cast<unsigned>(slots_.size());
        return;
    }
    // every slot still in flight: this frame isn't timed
}

void D3D11SectionTimer::begin(ID3D11DeviceContext* context, int section, const std::string& label) {
    if (open_ < 0 || pairOpen_ || section < 0 || section >= kMaxSections)
        return;
    Slot& s = slots_[open_];
    if (!s.sampled)
        return;
    if (s.used >= maxPairs_) {
        ++s.capped;
        return;
    }
    if (s.stamps.size() < 2 * (s.used + 1)) {  // made as they are first needed
        const D3D11_QUERY_DESC tq = {D3D11_QUERY_TIMESTAMP, 0};
        ComPtr<ID3D11Query> a, b;
        if (FAILED(device_->CreateQuery(&tq, &a)) || FAILED(device_->CreateQuery(&tq, &b))) {
            ++s.capped;
            return;
        }
        s.stamps.push_back(a);
        s.stamps.push_back(b);
    }
    if (s.pairs.size() < s.used + 1)
        s.pairs.resize(s.used + 1);
    s.pairs[s.used].section = section;
    s.pairs[s.used].label = label;
    context->End(s.stamps[2 * s.used].Get());
    pairOpen_ = true;
}

void D3D11SectionTimer::end(ID3D11DeviceContext* context) {
    if (open_ < 0 || !pairOpen_)
        return;
    Slot& s = slots_[open_];
    context->End(s.stamps[2 * s.used + 1].Get());
    ++s.used;
    pairOpen_ = false;
}

D3D11SectionTimer::Report D3D11SectionTimer::take() {
    Report r;
    r.frames = frames_;
    r.sampled = sampled_;
    r.periodMs = groupFrames_[0] ? periodMs_ / groupFrames_[0] : sampled_ ? periodSampledMs_ / sampled_ : 0;
    for (int g = 0; g < kGroups; ++g) {
        r.groupFrames[g] = groupFrames_[g];
        r.groupMs[g] = groupFrames_[g] ? groupMs_[g] / groupFrames_[g] : 0;
    }
    r.periodSampledMs = sampled_ ? periodSampledMs_ / sampled_ : 0;
    if (sampled_) {
        for (int i = 0; i < kMaxSections; ++i) {
            r.ms[i] = ms_[i] / sampled_;
            r.count[i] = count_[i] / sampled_;
        }
        r.capped = capped_ / sampled_;
        for (auto& [key, l] : labels_) {
            Label out = l;
            out.ms /= sampled_;
            out.count /= sampled_;
            r.labels.push_back(std::move(out));
        }
        std::sort(r.labels.begin(), r.labels.end(), [](const Label& a, const Label& b) { return a.ms > b.ms; });
    }
    frames_ = sampled_ = 0;
    periodMs_ = periodSampledMs_ = capped_ = 0;
    groupMs_ = {};
    groupFrames_ = {};
    ms_ = {};
    count_ = {};
    labels_.clear();
    return r;
}

}  // namespace simqvfr
