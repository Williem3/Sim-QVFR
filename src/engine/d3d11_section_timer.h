// GPU time of named sections of our own work inside a D3D11 game's frame, from timestamp queries around each piece of
// it on the immediate context (ACC's API-level focus views: the draws drawn again, DLAA, tone mapping, the paste).
// Every frame gets one span (its first section's frame start to the next frame's), so the frame's GPU period is known
// for all of them; only one frame in `sampleEvery` also stamps its sections (a pair of queries around each draw or
// dispatch of ours), so the stamps' own cost stays off most frames, and the log can show it: the period of sampled
// frames against the others. Results are read a few frames later without waiting (D3D11_ASYNC_GETDATA_DONOTFLUSH):
// the timer never stalls the frame; a disjoint frame is dropped. Not thread safe: one thread (the context's), or the
// caller's lock.
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

namespace simqvfr {

class D3D11SectionTimer {
public:
    static constexpr int kMaxSections = 24;

    // sampleEvery >= 1; maxPairs: section stamps per sampled frame (more are not timed, and counted).
    bool start(ID3D11Device* device, unsigned sampleEvery, unsigned maxPairs);
    void stop();
    bool running() const { return device_ != nullptr; }

    static constexpr int kGroups = 10;
    // At the frame's first work of ours or the game's (the context's thread): closes the frame before, reads finished
    // frames, opens this one. `sample` false: this frame isn't sampled whatever the count. `group`: the A/B group its
    // period counts in (0 to kGroups - 1); -1: its period isn't counted at all (a gate frame's stalls).
    void frame(ID3D11DeviceContext* context, bool sample = true, int group = 0);
    bool sampling() const { return open_ >= 0 && slots_[open_].sampled; }

    // Around one piece of work (not nested). The label groups pieces within the section for the report (may be empty).
    void begin(ID3D11DeviceContext* context, int section, const std::string& label = {});
    void end(ID3D11DeviceContext* context);

    struct Label {
        int section = 0;
        std::string name;
        double ms = 0;   // per sampled frame
        double count = 0;
    };
    struct Report {
        unsigned frames = 0, sampled = 0;     // frames read back, of them sampled
        double periodMs = 0;                  // per frame, unsampled frames of group 0 (or all, when every frame is sampled)
        std::array<double, kGroups> groupMs{};      // per unsampled frame of each group
        std::array<unsigned, kGroups> groupFrames{};
        double periodSampledMs = 0;           // per sampled frame
        std::array<double, kMaxSections> ms{}, count{};  // per sampled frame
        double capped = 0;                    // pieces per sampled frame not timed (out of stamps)
        std::vector<Label> labels;            // heaviest first
    };
    // The window since the last call, and resets.
    Report take();

    struct Scope {
        D3D11SectionTimer* timer;
        ID3D11DeviceContext* context;
        Scope(D3D11SectionTimer& t, ID3D11DeviceContext* c, int section, const std::string& label = {})
            : timer(t.sampling() ? &t : nullptr), context(c) {
            if (timer)
                timer->begin(c, section, label);
        }
        ~Scope() {
            if (timer)
                timer->end(context);
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };

private:
    struct Pair {
        int section = 0;
        std::string label;
    };
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, start, end;
        std::vector<Microsoft::WRL::ComPtr<ID3D11Query>> stamps;  // 2 per pair
        std::vector<Pair> pairs;
        unsigned used = 0, capped = 0;
        bool sampled = false, pending = false;
        int group = 0;
    };
    void read_finished(ID3D11DeviceContext* context);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    std::array<Slot, 6> slots_;
    int open_ = -1;
    bool pairOpen_ = false;
    unsigned next_ = 0, sampleEvery_ = 1, maxPairs_ = 0;
    unsigned long long frameNo_ = 0;
    // The window.
    unsigned frames_ = 0, sampled_ = 0;
    double periodMs_ = 0, periodSampledMs_ = 0, capped_ = 0;
    std::array<double, kGroups> groupMs_{};
    std::array<unsigned, kGroups> groupFrames_{};
    std::array<double, kMaxSections> ms_{}, count_{};
    std::unordered_map<std::string, Label> labels_;
};

}  // namespace simqvfr
