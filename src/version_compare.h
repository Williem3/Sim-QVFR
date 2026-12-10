// Sim-QVFR's version comparison, one for the launcher (update_check.h compare_versions, a mod's minSimQvfr) and the
// core (mod_api/mod_loader.h: a mod that needs a newer Sim-QVFR isn't loaded). A version's leading numbers, after an
// optional "v": "2.0.0-nightly (abc1234)" -> 2, 0, 0. An older dated nightly's date and its day's count follow as more
// numbers ("1.3.0-nightly.20261124.2" -> 1, 3, 0, 20261124, 2). "dev" has none: unknown, never compared.
#pragma once

#include <cwctype>
#include <iterator>
#include <string>
#include <vector>

namespace simqvfr {

inline std::vector<int> version_numbers(const std::wstring& version) {
    std::vector<int> out;
    size_t i = 0;
    while (i < version.size() && (std::iswspace(version[i]) || version[i] == L'v' || version[i] == L'V'))
        ++i;
    while (i < version.size() && std::iswdigit(version[i])) {  // none for "dev" and the like
        int n = 0;
        while (i < version.size() && std::iswdigit(version[i]))
            n = n * 10 + (version[i++] - L'0');
        out.push_back(n);
        if (i < version.size() && version[i] == L'.')
            ++i;
        else
            break;
    }
    // An older dated nightly ("1.3.0-nightly.20261124"; now "2.0.0-nightly", numbered by hand): its date as one more
    // number. Only right after the numbers, so "-beta" and the commit in brackets still end them.
    static constexpr wchar_t kNightly[] = L"-nightly.";
    constexpr size_t kNightlyLength = std::size(kNightly) - 1;
    if (!out.empty() && version.compare(i, kNightlyLength, kNightly) == 0) {
        size_t j = i + kNightlyLength;
        int n = 0;
        const size_t start = j;
        while (j < version.size() && std::iswdigit(version[j]) && j - start < 9)
            n = n * 10 + (version[j++] - L'0');
        if (j > start) {
            out.push_back(n);
            // A second nightly of the same day ("1.3.0-nightly.20261124.2"): its count as one more number.
            if (j + 1 < version.size() && version[j] == L'.' && std::iswdigit(version[j + 1])) {
                int count = 0;
                const size_t from = ++j;
                while (j < version.size() && std::iswdigit(version[j]) && j - from < 4)
                    count = count * 10 + (version[j++] - L'0');
                out.push_back(count);
            }
        }
    }
    return out;
}

// <0, 0, >0 by the numbers; 0 when either has none.
inline int compare_version_numbers(const std::wstring& a, const std::wstring& b) {
    const std::vector<int> x = version_numbers(a), y = version_numbers(b);
    if (x.empty() || y.empty())
        return 0;
    for (size_t i = 0; i < (x.size() > y.size() ? x.size() : y.size()); ++i) {
        const int p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
        if (p != q)
            return p < q ? -1 : 1;
    }
    return 0;
}

// Whether a mod that needs Sim-QVFR `minSimQvfr` can't run on `core`: a floor and a core both of known versions, the
// core older. A development build ("dev") or no floor: never.
inline bool core_older_than(const std::wstring& minSimQvfr, const std::wstring& core) {
    return !minSimQvfr.empty() && !version_numbers(minSimQvfr).empty() && !version_numbers(core).empty() &&
           compare_version_numbers(core, minSimQvfr) < 0;
}

// The oldest release of one of Sim-QVFR's own mods that this core still runs: a release that relies on something the
// core no longer does. Empty: any. Raise it only when the core's change stops the older mod working (Willie's rule).
// - lmu 1.0.1: since 2.0.2 the core no longer marks YEBIS's shaders; the mod finds them in its own list (issue 66).
inline const wchar_t* first_party_mod_floor(const std::wstring& id) {
    if (id == L"lmu")
        return L"1.0.1";
    return L"";
}

// Whether mod `id` at `version` (its mod.json) is older than this core runs (first_party_mod_floor).
inline bool mod_older_than_floor(const std::wstring& id, const std::wstring& version) {
    const std::wstring floor = first_party_mod_floor(id);
    return !floor.empty() && !version_numbers(version).empty() && compare_version_numbers(version, floor) < 0;
}

}  // namespace simqvfr
