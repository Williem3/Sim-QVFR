// Offline check of the shader container name rules (games/ace/shader_names.h): a DXIL bitcode metadata string at any
// bit, the whole name only, only inside the parts that hold names, a bad part table read safely; 0.9's sky digest.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "games/ace/shader_names.h"
#include "test_util.h"

namespace {

using Bytes = std::vector<uint8_t>;
using simqvfr::ace_names::fourcc;

// An LLVM bitstream writer: fields packed from bit 0 of byte 0 upwards.
struct Bits {
    Bytes out;
    size_t bit = 0;
    void put(uint32_t v, int width) {
        for (int k = 0; k < width; ++k, ++bit) {
            if (bit / 8 >= out.size()) out.push_back(0);
            out[bit / 8] |= static_cast<uint8_t>(((v >> k) & 1u) << (bit % 8));
        }
    }
};

// Bitcode with one METADATA_STRING record (abbrev id, vbr6 length, Fixed(8) characters) starting `lead` bits in,
// filler around it.
Bytes md_string_record(const std::string& s, int lead) {
    Bits b;
    b.put(0x2a5, lead);  // whatever came before the record
    b.put(4, 4);         // the record's abbrev id
    b.put(static_cast<uint32_t>(s.size()), 6);
    for (const char ch : s) b.put(static_cast<uint8_t>(ch), 8);
    b.put(0x5, 4);  // the next record's abbrev id
    b.put(0, 32);
    return b.out;
}

// A DXBC container of these parts. `count` overrides the part count written (0: the real one).
Bytes container(const std::vector<std::pair<uint32_t, Bytes>>& parts, uint32_t count = 0) {
    Bytes c(32 + parts.size() * 4, 0);
    std::memcpy(c.data(), "DXBC", 4);
    c[20] = 1;  // version 1.0
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto off = static_cast<uint32_t>(c.size());
        std::memcpy(c.data() + 32 + i * 4, &off, 4);
        const auto size = static_cast<uint32_t>(parts[i].second.size());
        c.resize(c.size() + 8);
        std::memcpy(c.data() + off, &parts[i].first, 4);
        std::memcpy(c.data() + off + 4, &size, 4);
        c.insert(c.end(), parts[i].second.begin(), parts[i].second.end());
    }
    const auto total = static_cast<uint32_t>(c.size());
    const uint32_t n = count ? count : static_cast<uint32_t>(parts.size());
    std::memcpy(c.data() + 24, &total, 4);
    std::memcpy(c.data() + 28, &n, 4);
    return c;
}

bool declares(const Bytes& c, const char* name, uint32_t* where = nullptr) {
    return simqvfr::ace_names::dxil_declares_name(c.data(), c.size(), name, where);
}

// 60 bytes of a real STAT part (dxc 1.8.2502, ps_6_6, cbuffers cbView, cbSky and cbSkyBox): cbSky's record lands on a
// byte (bit 6520 of the part, 0x63 0x62 0x53 0x6b 0x79 at offset 15 here), cbSkyBox's 4 bits into one (bit 6740).
const uint8_t kDxcStat[60] = {0x10, 0x06, 0x65, 0x03, 0x62, 0x28, 0x8b, 0xc1, 0x0c, 0x0d, 0x30, 0x41, 0xe0, 0x3a, 0x16,
                              0x63, 0x62, 0x53, 0x6b, 0x79, 0x13, 0x84, 0x61, 0x99, 0x20, 0x0c, 0xcc, 0x06, 0x64, 0x78,
                              0x20, 0x23, 0x1a, 0x24, 0x60, 0x82, 0x30, 0x34, 0x13, 0x04, 0xef, 0x23, 0x32, 0x26, 0x36,
                              0xb5, 0x96, 0x27, 0xf4, 0x86, 0x37, 0x41, 0x18, 0x9c, 0x0d, 0x08, 0x55, 0x59, 0xc6, 0x35};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // cbSky as a metadata string at every bit alignment, in STAT and in DXIL.
    int statShifts = 0, dxilShifts = 0;
    bool allStat = true;
    for (int lead = 0; lead < 8; ++lead) {
        uint32_t where = 0;
        if (declares(container({{fourcc("SFI0"), Bytes(8, 0)}, {fourcc("STAT"), md_string_record("cbSky", lead)}}),
                     "cbSky", &where)) {
            ++statShifts;
            allStat = allStat && where == fourcc("STAT");
        }
        if (declares(container({{fourcc("DXIL"), md_string_record("cbSky", lead)}}), "cbSky")) ++dxilShifts;
    }
    std::printf("     cbSky found at %d/8 bit shifts in STAT, %d/8 in DXIL\n", statShifts, dxilShifts);
    check(statShifts == 8 && allStat, "cbSky in STAT is found at every bit shift, and the part named is STAT");
    check(dxilShifts == 8, "cbSky in the DXIL part is found at every bit shift");

    // Only the whole name: a longer one that starts the same, or the same length with other characters, is not it.
    int longer = 0, other = 0;
    for (int lead = 0; lead < 8; ++lead) {
        longer += declares(container({{fourcc("STAT"), md_string_record("cbSkyBox", lead)}}), "cbSky") ? 1 : 0;
        other += declares(container({{fourcc("STAT"), md_string_record("cbSkz", lead)}}), "cbSky") ? 1 : 0;
    }
    check(longer == 0, "cbSkyBox is not cbSky at any shift");
    check(other == 0, "cbSkz (same length) is not cbSky at any shift");

    // Real compiler output: cbSky on a byte, cbSkyBox 4 bits into one; a 7-character prefix is not a declared name.
    const Bytes real = container({{fourcc("STAT"), Bytes(std::begin(kDxcStat), std::end(kDxcStat))}});
    check(declares(real, "cbSky"), "dxc's STAT bytes: cbSky found");
    check(declares(real, "cbSkyBox"), "dxc's STAT bytes: cbSkyBox found 4 bits into a byte");
    check(!declares(real, "cbSkyBo") && !declares(real, "cbView"),
          "dxc's STAT bytes: cbSkyBo and cbView (not in the window) not found");

    // Only the parts that hold names: the same record in PSV0, or past the last part's end, is not read.
    check(!declares(container({{fourcc("PSV0"), md_string_record("cbSky", 3)}}), "cbSky"),
          "a record in PSV0 is not read");
    Bytes outside = container({{fourcc("STAT"), Bytes(16, 0)}});
    const Bytes tail = md_string_record("cbSky", 0);
    outside.insert(outside.end(), tail.begin(), tail.end());
    check(!declares(outside, "cbSky"), "a record after the last part (outside any part) is not read");

    // RDAT's string table: a whole identifier only.
    const Bytes rdatName = {0, 'c', 'b', 'S', 'k', 'y', 0, 'm', 'a', 'i', 'n', 0};
    const Bytes rdatLonger = {0, 'c', 'b', 'S', 'k', 'y', 'B', 'o', 'x', 0};
    uint32_t where = 0;
    check(declares(container({{fourcc("RDAT"), rdatName}}), "cbSky", &where) && where == fourcc("RDAT"),
          "RDAT's cbSky as a whole identifier is found, part RDAT");
    check(!declares(container({{fourcc("RDAT"), rdatLonger}}), "cbSky"), "RDAT's cbSkyBox is not cbSky");

    // A bad part table is read safely: false, no fault.
    const Bytes good = container({{fourcc("STAT"), md_string_record("cbSky", 5)}});
    Bytes truncated = good;
    truncated.resize(34);  // the part table cut
    check(!declares(truncated, "cbSky"), "a truncated part table: not found, no fault");
    Bytes huge = good;
    const uint32_t beyond = 0xfffffff0u;
    std::memcpy(huge.data() + 32, &beyond, 4);
    check(!declares(huge, "cbSky"), "a part offset past the end: not found, no fault");
    Bytes bigPart = good;
    uint32_t off = 0;
    std::memcpy(&off, bigPart.data() + 32, 4);
    std::memcpy(bigPart.data() + off + 4, &beyond, 4);
    check(!declares(bigPart, "cbSky"), "a part size past the end: not found, no fault");
    check(!declares(container({{fourcc("STAT"), md_string_record("cbSky", 5)}}, 0x40000000u), "cbSky"),
          "a huge part count: not found, no fault");
    Bytes notDxbc = good;
    notDxbc[0] = 'X';
    check(!declares(notDxbc, "cbSky"), "not a DXBC container: not found");
    check(!simqvfr::ace_names::dxil_declares_name(nullptr, 100, "cbSky") && !declares(Bytes(20, 0), "cbSky"),
          "no bytes, or fewer than a header: not found");
    check(declares(good, "cbSky"), "control: the same container intact is found");

    // 0.9's rule unchanged: its digest alone knows the sky, with no name in the container.
    Bytes sky09 = container({{fourcc("SFI0"), Bytes(8, 0)}});
    const uint8_t digest09[16] = {0x24, 0xec, 0x19, 0x36, 0x9f, 0xad, 0x25, 0x4a,
                                  0xf6, 0x76, 0x8c, 0xb8, 0x33, 0xf9, 0xce, 0xe2};
    std::memcpy(sky09.data() + 4, digest09, 16);
    check(simqvfr::ace_names::sky_digest_09(sky09.data(), sky09.size()), "0.9's digest is the sky");
    check(!declares(sky09, "cbSky"), "0.9's digest container has no cbSky name (the digest rule, not the name rule)");
    sky09[19] ^= 1;
    check(!simqvfr::ace_names::sky_digest_09(sky09.data(), sky09.size()), "another digest is not the sky");
    check(!simqvfr::ace_names::sky_digest_09(sky09.data(), 19), "fewer than 20 bytes: not the sky");

    // The hash replay_shader_capture names its dump by (FNV-1a 32).
    const uint8_t abc[3] = {'a', 'b', 'c'};
    check(simqvfr::ace_names::shader_hash(abc, 3) == 0x1a47e90bu, "FNV-1a of \"abc\" is 1a47e90b");
    return test_result();
}
