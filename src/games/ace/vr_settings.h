// ACE 0.10's VR video settings file (Saved Games\ACE\vr.videosettings): a binary protobuf. ACE 0.10 made
// single_pass_stereo one of its VR video settings (the VirtualReality message's field 19, a bool; the file's field 5 is
// that message, field 6 its major version) in place of the engine flag stereo_flag.h finds in builds before 0.10. ACE
// reads it once, when it makes its renderer. Pure (no file, no game): tests/ace_fingerprint_test.cpp.
#pragma once

#include <cstddef>
#include <cstdint>

namespace simqvfr::ace_vr {

// -1: not in the file (the protobuf default: off).
struct VrSettings {
    bool parsed = false;      // the file read as a protobuf to its end
    int singlePassStereo = -1;  // vr field 19
    int quadViews = -1;         // vr field 13
    int majorVersion = -1;      // field 6
};

namespace detail {
inline bool varint(const uint8_t*& p, const uint8_t* end, uint64_t& v) {
    v = 0;
    for (int shift = 0; shift < 64 && p < end; shift += 7) {
        const uint8_t b = *p++;
        v |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80))
            return true;
    }
    return false;
}
// One message's fields: `onVarint(field, value)` for each varint, `onBytes(field, p, n)` for each length-delimited.
template <class V, class B>
bool fields(const uint8_t* p, const uint8_t* end, V onVarint, B onBytes) {
    while (p < end) {
        uint64_t key = 0, v = 0;
        if (!varint(p, end, key))
            return false;
        const uint32_t field = static_cast<uint32_t>(key >> 3);
        switch (key & 7) {
        case 0:
            if (!varint(p, end, v))
                return false;
            onVarint(field, v);
            break;
        case 1:
            if (end - p < 8)
                return false;
            p += 8;
            break;
        case 2:
            if (!varint(p, end, v) || v > static_cast<uint64_t>(end - p))
                return false;
            onBytes(field, p, static_cast<size_t>(v));
            p += v;
            break;
        case 5:
            if (end - p < 4)
                return false;
            p += 4;
            break;
        default:
            return false;
        }
    }
    return true;
}
}  // namespace detail

inline VrSettings parse(const uint8_t* data, size_t size) {
    VrSettings s;
    if (!data)
        return s;
    bool vrOk = true;
    s.parsed = detail::fields(
        data, data + size, [&](uint32_t f, uint64_t v) { if (f == 6) s.majorVersion = static_cast<int>(v); },
        [&](uint32_t f, const uint8_t* p, size_t n) {
            if (f != 5)
                return;
            vrOk &= detail::fields(
                p, p + n,
                [&](uint32_t g, uint64_t v) {
                    if (g == 19)
                        s.singlePassStereo = v != 0;
                    else if (g == 13)
                        s.quadViews = v != 0;
                },
                [](uint32_t, const uint8_t*, size_t) {});
        });
    s.parsed &= vrOk;
    return s;
}

}  // namespace simqvfr::ace_vr
