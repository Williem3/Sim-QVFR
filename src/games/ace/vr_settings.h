// ACE 0.10's VR video settings file (Saved Games\ACE\vr.videosettings): a binary protobuf. ACE 0.10 made
// single_pass_stereo one of its VR video settings (the VirtualReality message's field 19, a bool; the file's field 5 is
// that message, field 6 its major version) in place of the engine flag stereo_flag.h finds in builds before 0.10. ACE
// reads it once, when it makes its renderer. Pure (no file, no game): tests/ace_fingerprint_test.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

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

// The file set for Sim-QVFR's own route: Single pass stereo on (the VirtualReality message's field 19 = 1: changed in place
// when the field is there, else appended to the message, its length re-encoded) and the game's own quad views off (field
// 13 = 0 in place when there; absent is off), every other byte as it was. False
// (out untouched): not a file this version reads (not parsed, not exactly one VirtualReality message, field 19 not a
// one-byte varint). The launcher turns it on at Launch (main.cpp ace_turn_on_single_pass_stereo).
inline bool with_single_pass_stereo(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (!data || !parse(data, size).parsed)
        return false;
    // Skips one field's value at p (its key read); false when malformed.
    const auto skip = [](const uint8_t*& p, const uint8_t* end, uint64_t key) {
        uint64_t v = 0;
        switch (key & 7) {
        case 0:
            return detail::varint(p, end, v);
        case 1:
            if (end - p < 8)
                return false;
            p += 8;
            return true;
        case 2:
            if (!detail::varint(p, end, v) || v > static_cast<uint64_t>(end - p))
                return false;
            p += v;
            return true;
        case 5:
            if (end - p < 4)
                return false;
            p += 4;
            return true;
        default:
            return false;
        }
    };
    const uint8_t* const end = data + size;
    size_t keyAt = 0, lengthAt = 0, payloadAt = 0, payloadSize = 0;
    int messages = 0;
    for (const uint8_t* p = data; p < end;) {
        const uint8_t* const key0 = p;
        uint64_t key = 0;
        if (!detail::varint(p, end, key))
            return false;
        if ((key >> 3) == 5 && (key & 7) == 2) {
            const uint8_t* const length0 = p;
            uint64_t n = 0;
            if (!detail::varint(p, end, n) || n > static_cast<uint64_t>(end - p))
                return false;
            ++messages;
            keyAt = static_cast<size_t>(key0 - data);
            lengthAt = static_cast<size_t>(length0 - data);
            payloadAt = static_cast<size_t>(p - data);
            payloadSize = static_cast<size_t>(n);
            p += n;
        } else if (!skip(p, end, key)) {
            return false;
        }
    }
    if (messages != 1)
        return false;
    const uint8_t* const vr = data + payloadAt;
    const uint8_t* const vrEnd = vr + payloadSize;
    size_t valueAt = SIZE_MAX, quadAt = SIZE_MAX;
    for (const uint8_t* p = vr; p < vrEnd;) {
        uint64_t key = 0;
        if (!detail::varint(p, vrEnd, key))
            return false;
        if ((key >> 3) == 13) {  // quad_views: turned off in place (Sim-QVFR's own route; absent is off)
            const uint8_t* const v0 = p;
            uint64_t v = 0;
            if ((key & 7) != 0 || !detail::varint(p, vrEnd, v) || p - v0 != 1)
                return false;
            quadAt = static_cast<size_t>(v0 - data);
        } else if ((key >> 3) == 19) {
            const uint8_t* const v0 = p;
            uint64_t v = 0;
            if ((key & 7) != 0 || !detail::varint(p, vrEnd, v) || p - v0 != 1)
                return false;
            valueAt = static_cast<size_t>(v0 - data);
        } else if (!skip(p, vrEnd, key)) {
            return false;
        }
    }
    if (valueAt != SIZE_MAX) {  // there: its one byte set to 1
        out.assign(data, end);
        out[valueAt] = 1;
        if (quadAt != SIZE_MAX)
            out[quadAt] = 0;
        return true;
    }
    // Not there (the protobuf default, off): appended, key 19 varint (0x98 0x01), value 1.
    std::vector<uint8_t> result(data, data + lengthAt);  // everything before the message's length
    uint64_t n = payloadSize + 3;
    do {
        result.push_back(static_cast<uint8_t>((n & 0x7F) | (n > 0x7F ? 0x80 : 0)));
        n >>= 7;
    } while (n);
    const size_t vrAt = result.size();  // (the message's first byte in esult)
    result.insert(result.end(), vr, vrEnd);
    if (quadAt != SIZE_MAX)
        result[vrAt + (quadAt - payloadAt)] = 0;
    result.insert(result.end(), {0x98, 0x01, 0x01});
    result.insert(result.end(), vrEnd, end);
    (void)keyAt;
    out.swap(result);
    return true;
}

}  // namespace simqvfr::ace_vr
