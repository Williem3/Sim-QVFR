// LMU's live [experiment] keys (lmu_dlss_dash_digits): read at launch from the launch's own ini (the layer's: the copy
// the launcher writes live while the game runs, runtime.ini's live_ini, and the headset menu saves into), then every
// kEveryFrames frames from it and from the launcher's own ini (SIM_QVFR_SETTINGS, where an edit by hand lands): a value
// that changed in either since its last read wins. No launcher UI: diagnostics keys, each with an old-behaviour value
// documented in manifest/sim-qvfr.ini.
#pragma once

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

namespace lmu {

class LiveKeys {
  public:
    struct Key {
        const wchar_t* name;
        int fallback;
        int value = 0;
        int seen[2] = {};  // as last read from the launch's ini, the launcher's
    };
    static constexpr int kEveryFrames = 45;

    void start(const wchar_t* ini, std::vector<Key> keys) {
        inis_[0] = ini ? ini : L"";
        wchar_t settings[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_SETTINGS", settings, MAX_PATH);
        inis_[1] = n > 0 && n < MAX_PATH ? settings : L"";
        if (inis_[1] == inis_[0]) inis_[1].clear();
        keys_ = std::move(keys);
        for (Key& k : keys_) {
            for (int i = 0; i < 2; ++i) k.seen[i] = read(k, i);
            k.value = k.seen[0];  // the launch's own
        }
    }
    // Every frame: true when a key changed (read every kEveryFrames frames).
    bool poll() {
        if (++frames_ % kEveryFrames != 0) return false;
        bool changed = false;
        for (Key& k : keys_)
            for (int i = 0; i < 2; ++i) {
                const int v = read(k, i);
                if (v == k.seen[i]) continue;
                k.seen[i] = v;
                changed = changed || v != k.value;
                k.value = v;
            }
        return changed;
    }
    int value(std::size_t i) const { return i < keys_.size() ? keys_[i].value : 0; }
    const std::wstring& ini(int i) const { return inis_[i & 1]; }

  private:
    int read(const Key& k, int i) const {
        return inis_[i].empty()
                   ? k.fallback
                   : static_cast<int>(GetPrivateProfileIntW(L"experiment", k.name, k.fallback, inis_[i].c_str()));
    }
    std::wstring inis_[2];
    std::vector<Key> keys_;
    int frames_ = 0;
};

}  // namespace lmu
