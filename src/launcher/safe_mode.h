// Safe mode (docs/architecture/mod-manager-plan.md, "A crash in a mod is its author's"): after a game crashed twice in
// a row with a community mod loaded, the launcher offers one launch without that mod. Per game, in sim-qvfr.ini
// [safe_mode]: <game>_streak (crashes in a row with a community mod loaded), <game>_mod (that mod's id) and
// <game>_next (the next launch leaves it out, once). A clean run (the game closed after Sim-QVFR loaded, with or
// without the mod) clears the streak. Sim-QVFR's own mods are never counted and never left out: the layer refuses to
// leave a first-party mod out (mod_trust.h safe_mode_names).
#pragma once

#include <string>

namespace simqvfr::launcher {

inline constexpr int kSafeModeCrashes = 2;  // crashes in a row before the offer

struct SafeMode {
    int streak = 0;
    std::wstring modId;
    bool next = false;
    bool offered() const { return streak >= kSafeModeCrashes && !modId.empty(); }
    bool operator==(const SafeMode&) const = default;
};

SafeMode read_safe_mode(const std::wstring& ini, const std::wstring& game);
bool write_safe_mode(const std::wstring& ini, const std::wstring& game, const SafeMode& state);

// What a finished launch does to the state: `crashed` (a crash or a hang it never got over), `clean` (closed after Sim-QVFR loaded),
// `communityMod` (the id of the community mod that loaded, empty: none). Pure, for the test.
SafeMode after_launch(SafeMode state, bool crashed, bool clean, const std::wstring& communityMod);

}  // namespace simqvfr::launcher
