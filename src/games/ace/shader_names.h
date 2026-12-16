#pragma once

// Names inside a shader container (DXBC or DXIL), read as plain bytes: no compiler, no reflection API.
// A DXIL container keeps its names in LLVM 3.7 bitcode (the DXIL part, or the STAT part when the compiler moved the
// reflection there): each metadata string is a METADATA_STRING record whose characters are an array of Fixed(8)
// fields after a vbr6 length, packed at whatever bit the record starts on, so the bytes of a name are shifted by 0..7
// bits and have no terminator.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace simqvfr::ace_names {

inline uint32_t fourcc(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 |
           uint32_t(uint8_t(s[3])) << 24;
}

// The FNV-1a hash replay_shader_capture names its saved shaders by (logs\replay\shaders\<hash>.bin).
inline uint32_t shader_hash(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

// ACE 0.9's sky pixel shader: its container digest (DXBC header bytes 4..19; ACE's sky material, from a PIX capture).
inline bool sky_digest_09(const uint8_t* p, size_t len) {
    static const uint8_t kSkyDigest[16] = {0x24, 0xec, 0x19, 0x36, 0x9f, 0xad, 0x25, 0x4a,
                                           0xf6, 0x76, 0x8c, 0xb8, 0x33, 0xf9, 0xce, 0xe2};
    return p && len >= 20 && std::memcmp(p, "DXBC", 4) == 0 && std::memcmp(p + 4, kSkyDigest, 16) == 0;
}

// Part `index` of a DXBC container (header: "DXBC", digest[16], version u16 x2, size u32, part count u32, then a u32
// offset per part; a part: fourcc u32, size u32, data). False when anything lies outside the `len` bytes given.
inline bool container_part(const uint8_t* p, size_t len, uint32_t index, uint32_t& code, const uint8_t*& data,
                           size_t& size) {
    constexpr size_t kHeader = 32;
    constexpr uint32_t kMaxParts = 64;  // DXC writes about a dozen at most
    if (!p || len < kHeader || std::memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t count = 0;
    std::memcpy(&count, p + 28, 4);
    if (count > kMaxParts || index >= count || kHeader + size_t(count) * 4 > len) return false;
    uint32_t offset = 0;
    std::memcpy(&offset, p + kHeader + size_t(index) * 4, 4);
    if (offset < kHeader + size_t(count) * 4 || offset > len || len - offset < 8) return false;
    uint32_t partSize = 0;
    std::memcpy(&code, p + offset, 4);
    std::memcpy(&partSize, p + offset + 4, 4);
    if (partSize > len - offset - 8) return false;
    data = p + offset + 8;
    size = partSize;
    return true;
}

// The 8 bits at bit `b` (LLVM's bitstream order: bit 0 is the low bit of byte 0). b + 8 <= bits of n bytes.
inline uint32_t bits8_at(const uint8_t* p, size_t n, size_t b) {
    const size_t i = b >> 3;
    const uint32_t lo = p[i];
    const uint32_t hi = i + 1 < n ? p[i + 1] : 0u;
    return ((lo | hi << 8) >> (b & 7)) & 0xffu;
}

// Whether bitcode bytes hold the metadata string `name` exactly: its vbr6 length (one chunk, so 2..31 characters)
// right before its characters as Fixed(8) fields, at any bit. A longer name that starts the same (cbSkyBox) has
// another length; the 46-bit pattern is all a match needs.
inline bool bitcode_has_string(const uint8_t* p, size_t n, const char* name) {
    const size_t len = name ? std::strlen(name) : 0;
    if (!p || len < 2 || len > 31 || n < len + 2) return false;
    const auto* c = reinterpret_cast<const uint8_t*>(name);
    // One byte of the stream every placement fully covers: for shift s the byte after the first character's start
    // (s > 0: its high bits and the second character's low bits), for s 0 the first character itself.
    uint8_t anchor[8];
    anchor[0] = c[0];
    for (int s = 1; s < 8; ++s) anchor[s] = static_cast<uint8_t>((c[0] >> (8 - s)) | (c[1] << s));
    const size_t bits = n * 8;
    for (size_t j = 0; j < n; ++j) {
        for (int s = 0; s < 8; ++s) {
            if (p[j] != anchor[s] || (s > 0 && j == 0)) continue;
            const size_t b = s == 0 ? j * 8 : (j - 1) * 8 + size_t(s);  // the first character's bit
            if (b < 6 || b + len * 8 > bits) continue;
            if (((bits8_at(p, n, b - 6) & 0x3fu)) != len)  // vbr6 length, no continuation bit
                continue;
            size_t k = 0;
            while (k < len && bits8_at(p, n, b + k * 8) == c[k]) ++k;
            if (k == len) return true;
        }
    }
    return false;
}

inline bool ident_char(uint8_t ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
}

// Whether plain bytes hold `name` as a whole identifier (the bytes around it not [A-Za-z0-9_]).
inline bool plain_has_ident(const uint8_t* p, size_t n, const char* name) {
    const size_t len = name ? std::strlen(name) : 0;
    if (!p || len == 0 || n < len) return false;
    for (size_t i = 0; i + len <= n; ++i)
        if (p[i] == uint8_t(name[0]) && std::memcmp(p + i, name, len) == 0 && (i == 0 || !ident_char(p[i - 1])) &&
            (i + len == n || !ident_char(p[i + len])))
            return true;
    return false;
}

// Whether a DXIL container declares `name`: as a metadata string in a bitcode part (DXIL; STAT, where DXC keeps the
// reflection by default; ILDB, the debug copy) or as a whole identifier in RDAT's string table. Only bytes inside
// those parts are read. `where` gets the part's fourcc (0 none).
inline bool dxil_declares_name(const uint8_t* p, size_t len, const char* name, uint32_t* where = nullptr) {
    if (where) *where = 0;
    for (uint32_t i = 0;; ++i) {
        uint32_t code = 0;
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (!container_part(p, len, i, code, data, size)) return false;
        const bool bitcode = code == fourcc("DXIL") || code == fourcc("STAT") || code == fourcc("ILDB");
        if ((bitcode && bitcode_has_string(data, size, name)) ||
            (code == fourcc("RDAT") && plain_has_ident(data, size, name))) {
            if (where) *where = code;
            return true;
        }
    }
}

}  // namespace simqvfr::ace_names
