// Offline check of the screen-tile rules (engine/dxil_tiles.h) and the focus twin's live tile fix (dxil Options::
// screenTiles): stand-in shaders compiled here in the shapes a forward+ renderer uses (a pixel's position / 16 into
// tile(y) x stride + tile(x), an integer path with the right eye's half width taken off and a float path by 1/16; a
// compute pass writing 16 words a tile at (stride x groupId.y + groupId.x) << 4), never a game's own shaders. The
// share's maths is checked over every pixel of several eye sizes: at share 1 the pixel itself, live never past the
// last tile the region's grid writes.
//
//   sim_qvfr_tests dxil_rewrite_tiles_test
//   sim_qvfr_tests dxil_rewrite_tiles_test --tile-corpus <folder of a game's .dxil containers>   (local only: every
//                  pixel shader's lookups and every compute shader's writer, counted and named; also run after the
//                  checks when SIM_QVFR_TILE_CORPUS names such a folder)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include <windows.h>

#include "engine/d3d12_multiview_live_consts.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/dxil_rewrite.h"
#include "engine/dxil_tiles.h"
#include "test_util.h"

namespace dxil = simqvfr::dxil;
namespace mv = simqvfr::mv12;

namespace {

// The lookup's two forms in one shader, as such renderers write it: a stereo pass's integer path (the right eye's
// half width off, the eye in bit 31) and a single view's float path (fmul 1/16).
constexpr char kLookupPs[] = R"(
cbuffer Frame : register(b0) { uint4 tiles; };  // x: the list's row stride (tiles a row at the launch size)
cbuffer Pass : register(b1) { float4 screenOffset; float4 eye; uint4 lists; };  // eye.x stereo, eye.z half width
ByteAddressBuffer bindless[] : register(t0, space1);
float4 main(float4 pos : SV_Position) : SV_Target {
    const uint px = uint(pos.x), py = uint(pos.y);
    uint entry;
    if (eye.x != 0) {
        uint x = px - uint(screenOffset.x);
        const uint half = uint(eye.z);
        const bool right = x >= half;
        x -= right ? half : 0;
        const uint tx = uint(floor(float(x >> 4))), ty = uint(floor(float(py >> 4)));
        entry = ((ty * tiles.x + tx) << 4) | (right ? 0x80000000u : 0u);
    } else {
        const float2 t = floor((float2(px, py) - screenOffset.xy) * 0.0625);
        entry = (uint(t.y) * tiles.x + uint(t.x)) << 4;
    }
    const uint list = (entry & 0x80000000u) ? lists.y : lists.x;
    const uint word = bindless[NonUniformResourceIndex(list)].Load((entry & 0x7fffffffu) * 4);
    uint lit = 0;
    for (uint bits = word; bits != 0; bits &= bits - 1) ++lit;
    return float4(lit, word, 0, 1);
}
)";
// Looks alike, isn't a lookup: a pixel / 16 that never meets a row stride (a 16-pixel block's own value).
constexpr char kDitherPs[] = R"(
float4 main(float4 pos : SV_Position) : SV_Target {
    return float4(float(uint(pos.x) >> 4) * 0.37, float(uint(pos.y) >> 4) * 0.11, 0, 1);
}
)";
// A lookup whose tile(x) also feeds something else (a tint by the tile's column): left whole, counted.
constexpr char kSharedPs[] = R"(
cbuffer Frame : register(b0) { uint4 tiles; };
ByteAddressBuffer list : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target {
    const uint tx = uint(floor(float(uint(pos.x) >> 4))), ty = uint(floor(float(uint(pos.y) >> 4)));
    const uint word = list.Load(((ty * tiles.x + tx) << 4) * 4);
    return float4(word, tx * 0.01, 0, 1);
}
)";
// SV_Position read, no tile at all.
constexpr char kPlainPs[] = R"(
cbuffer Pass : register(b1) { float4 screen; };
float4 main(float4 pos : SV_Position) : SV_Target { return float4(pos.xy / screen.xy, 0, 1); }
)";
// The writer: 8 x 8 threads a 16-pixel tile, 16 words a tile in two lists, the stride a float in its constants.
constexpr char kWriterCs[] = R"(
cbuffer C : register(b0) { float4 m[12]; float2 tileCount; uint entityCount; float pad; int2 dimension; int2 offset; };
RWStructuredBuffer<uint> opaque : register(u0);
RWStructuredBuffer<uint> transparent : register(u1);
groupshared uint o[16], t[16];
[numthreads(8, 8, 1)] void main(uint3 g : SV_GroupID, uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    const uint first = (uint(tileCount.x) * g.y + g.x) << 4;
    if (gi < 16) { o[gi] = 0; t[gi] = 0; }
    GroupMemoryBarrierWithGroupSync();
    if (int(id.x * 2) < dimension.x && entityCount > gi) InterlockedOr(o[gi & 15], 1u << (id.y & 31));
    if (int(id.y * 2) < dimension.y && entityCount > gi) InterlockedOr(t[gi & 15], 1u << (id.x & 31));
    GroupMemoryBarrierWithGroupSync();
    if (gi < 16) { opaque[first + gi] = o[gi]; transparent[first + gi] = t[gi]; }
}
)";
// Not a writer: stores at the thread's own index.
constexpr char kNotWriterCs[] = R"(
RWStructuredBuffer<uint> outBuf : register(u0);
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { outBuf[id.x] = id.x * 3; }
)";

// Each gate line printed, and copied to the file SIM_QVFR_TILE_REPORT names (when set: a passing test's lines are
// otherwise only in ctest's own log).
FILE* report = nullptr;
template <typename... A>
void say(const char* format, A... a) {
    std::printf(format, a...);
    if (report) std::fprintf(report, format, a...);
}

std::vector<uint8_t> compile(const char* source, const wchar_t* profile) {
    std::string error;
    std::vector<uint8_t> code = dxil::compile_hlsl(
        source, {L"-T", profile, L"-E", L"main", L"-O3", L"-Qstrip_reflect", L"-Qstrip_debug"}, &error);
    if (code.empty()) say("     compile failed: %s\n", error.c_str());
    return code;
}

dxil::Options twin_options() {
    dxil::Options o;
    o.transform = dxil::Transform::kPixelFocusToEye;
    o.firstFocusViewport = 2;
    o.screenTiles = true;
    return o;
}

size_t count_of(const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

void lookup_checks() {
    const auto ps = compile(kLookupPs, L"ps_6_5");
    const dxil::TileLookups t = [&] {
        const std::string ir = dxil::disassemble(ps.data(), ps.size());
        std::vector<std::string> lines;
        for (size_t at = 0; at < ir.size();) {
            const size_t nl = ir.find('\n', at);
            lines.push_back(ir.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
        size_t begin = 0, end = 0;
        for (size_t i = 0; i < lines.size(); ++i)
            if (lines[i].rfind("define ", 0) == 0) {
                begin = i + 1;
                for (end = begin; end < lines.size() && lines[end] != "}"; ++end) {
                }
            }
        return dxil::tile_lookups(lines, begin, end, 0);
    }();
    int ints = 0, floats = 0, xs = 0, ys = 0;
    for (const dxil::TileDivision& d : t.divisions) {
        (d.isFloat ? floats : ints) += 1;
        (d.axis ? ys : xs) += 1;
    }
    const bool found =
        t.lookups.size() == 2 && t.left == 0 && t.stray == 0 && ints == 2 && floats == 2 && xs == 2 && ys == 2;
    say("dxil tiles gate lookup found: lookups=%zu divisions int %d float %d (x %d y %d) left=%d stray=%d (%s) -> %s\n",
        t.lookups.size(), ints, floats, xs, ys, t.left, t.stray, t.why.c_str(), found ? "PASS" : "CHECK");
    check(found, "screen tiles: both lookup forms found by what they do (pixel / 16 into tile(y) x stride + tile(x))");

    const dxil::Options o = twin_options();
    const dxil::Result r = dxil::rewrite(ps.data(), ps.size(), o);
    dxil::Options off = o;
    off.screenTiles = false;
    const dxil::Result c = dxil::rewrite(ps.data(), ps.size(), off);
    const std::string ir =
        r.container.empty() ? std::string() : dxil::disassemble(r.container.data(), r.container.size());
    const size_t selects = count_of(ir, "%sq.ts"),
                 cIr = c.container.empty()
                           ? 0
                           : count_of(dxil::disassemble(c.container.data(), c.container.size()), "%sq.ts");
    const bool ok = r.error.empty() && r.validated && r.tileLookups == 2 && r.tileLeft == 0 && selects >= 4;
    say("dxil tiles gate lookup rewrite: validated=%d lookups=%d left=%d scaled values=%zu (%s%s) -> %s\n",
        r.validated ? 1 : 0, r.tileLookups, r.tileLeft, selects, r.error.c_str(), r.notes.c_str(),
        ok ? "PASS" : "CHECK");
    say("dxil tiles gate lookup rewrite control: the rule off, lookups=%d scaled values=%zu -> %s\n", c.tileLookups,
        cIr, c.tileLookups == 0 && cIr == 0 ? "FAIL as it must" : "CHECK (rewritten anyway)");
    check(ok && c.error.empty() && c.tileLookups == 0 && cIr == 0,
          "screen tiles: the focus twin's lookups at the live tile (validated); the rule off leaves them");

    // Stray pixel / 16 values (a 16-pixel block's own value): counted as stray, nothing rewritten. A lookup whose tile
    // value feeds something else: left whole. No tile: nothing at all.
    const auto dither = compile(kDitherPs, L"ps_6_5"), plain = compile(kPlainPs, L"ps_6_5"),
               shared = compile(kSharedPs, L"ps_6_5");
    const dxil::Result d = dxil::rewrite(dither.data(), dither.size(), o);
    const dxil::Result p = dxil::rewrite(plain.data(), plain.size(), o);
    const dxil::Result sh = dxil::rewrite(shared.data(), shared.size(), o);
    const bool dOk = d.error.empty() && d.tileLookups == 0 && d.tileLeft == 0 && d.tileStray == 2;
    const bool pOk = p.error.empty() && p.tileLookups == 0 && p.tileLeft == 0 && p.tileStray == 0;
    const bool sOk = sh.error.empty() && sh.tileLookups == 0 && sh.tileLeft == 1 &&
                     sh.tileWhy.find("feeds something other") != std::string::npos;
    say("dxil tiles gate looked alike: dither lookups=%d left=%d stray=%d; plain %d/%d/%d; tile value used elsewhere "
        "lookups=%d left=%d (%s) -> %s\n",
        d.tileLookups, d.tileLeft, d.tileStray, p.tileLookups, p.tileLeft, p.tileStray, sh.tileLookups, sh.tileLeft,
        sh.tileWhy.c_str(), dOk && pOk && sOk ? "PASS" : "CHECK");
    check(dOk && pOk && sOk,
          "screen tiles: a stray pixel / 16 is counted apart; a lookup whose tile feeds more is left whole");
}

// The live tile as the twin computes it (the GPU's fp32 mapping, then L = (v x live + floor(frac x live)) / launch,
// at most live - 1) against the exact one: floor(p x live / launch / 16), p the mapped position taken exactly
// (double), over realistic sizes and densities 1-4, both eyes, three box centres a way. The old formula (the
// truncated pixel x the share) is the control. Also: at the launch size v itself; a box over the eye's edge stays in
// the live grid.
struct TileCount {
    uint64_t pixels = 0, wrong = 0, oldWrong = 0, geometryWrong = 0, past = 0;
};
uint32_t shipped_live(float m, uint32_t v, uint32_t launch, uint32_t live) {
    const float f = m - std::floor(m);
    const uint32_t frac = static_cast<uint32_t>(f * static_cast<float>(live));
    return std::min((v * live + frac) / launch, live - 1);
}
void tile_count(uint32_t launchW, uint32_t live, double density, double centre, bool overEdge, TileCount& c) {
    const double box = 0.3;
    const uint32_t focusW = std::max(2u, static_cast<uint32_t>(std::lround(launchW * box * density / 2)) * 2);
    for (int e = 0; e < 2; ++e) {
        // (rows 2-5 as remap_rows writes them, fp32; the GPU's map: eo + (p - fo) x inv, each step fp32)
        const double eoD = e * static_cast<double>(launchW) + launchW / 2.0 * (centre + 1 - box);
        const double invD = launchW * box / focusW;
        const float fo = static_cast<float>(e * focusW), eo = static_cast<float>(eoD), inv = static_cast<float>(invD);
        for (uint32_t i = 0; i < focusW; ++i) {
            const float px = static_cast<float>(e * focusW + i) + 0.5f;
            const float m = eo + (px - fo) * inv;
            if (m < 0) continue;
            const double exact = static_cast<double>(m) - static_cast<double>(e) * launchW;  // (this pixel's position)
            const double geometry = eoD + (e * focusW + i + 0.5 - e * static_cast<double>(focusW)) * invD -
                                    static_cast<double>(e) * launchW;
            const uint32_t v = static_cast<uint32_t>(m) - static_cast<uint32_t>(e) * launchW;
            if (!overEdge && exact >= launchW) continue;
            const uint32_t want =
                static_cast<uint32_t>(std::min<double>(std::floor(exact * live / launchW), live - 1)) >> 4;
            const uint32_t got = shipped_live(m, v, launchW, live) >> 4;
            const float k = static_cast<float>(1.0 - static_cast<double>(live) / launchW);
            const uint32_t old = static_cast<uint32_t>(static_cast<float>(v) - static_cast<float>(v) * k) >> 4;
            ++c.pixels;
            c.wrong += got == want ? 0 : 1;
            c.oldWrong += old == want ? 0 : 1;
            c.past += got > live / 16 - 1 ? 1 : 0;
            if (!overEdge)
                c.geometryWrong += got == (static_cast<uint32_t>(std::floor(geometry * live / launchW)) >> 4) ? 0 : 1;
        }
    }
}
void share_checks() {
    struct Launch {
        uint32_t w;
        std::vector<uint32_t> live;
    };
    const Launch launches[] = {{1248, {1120, 992, 864, 736, 688, 672, 640, 624, 496, 320}},
                               {1344, {1200, 1072, 928, 784, 736, 720, 688, 672, 528, 336}},  // (its height)
                               {2074, {1824, 1504, 1040, 528}},
                               {1667, {1456, 1184, 832, 432}}};
    TileCount c;
    int sizes = 0;
    for (const Launch& l : launches)
        for (const uint32_t live : l.live)
            for (const double density : {1.0, 1.5, 2.0, 2.5, 3.0, 4.0})
                for (const double centre : {-0.55, 0.0, 0.43}) {
                    tile_count(l.w, live, density, centre, false, c);
                    ++sizes;
                }
    // At the launch size the row is 0: the select keeps v; here the formula itself at live = launch gives v too.
    uint64_t launchChanged = 0;
    for (const uint32_t w : {1248u, 1344u, 2074u, 1667u})
        for (uint32_t v = 0; v < w; ++v)
            for (const float f : {0.0f, 0.25f, 0.5f, 0.999f})
                launchChanged += shipped_live(static_cast<float>(v) + f, v, w, w) == v ? 0 : 1;
    TileCount edge;  // a box over the eye's right and bottom edge (centres up to 2 are allowed)
    for (const double centre : {0.9, 1.3})
        for (const double density : {1.0, 3.0}) tile_count(1248, 640, density, centre, true, edge);
    const bool ok = c.wrong == 0 && c.past == 0 && launchChanged == 0 && edge.past == 0 && edge.pixels > 0;
    say("dxil tiles gate share maths: %d sizes x densities x centres, focus pixels %llu: in the wrong tile %llu (by "
        "the "
        "exact geometry instead of the mapped position: %llu), past the last tile %llu; at the launch size changed "
        "%llu; box over the edge %llu pixels, past the last tile %llu -> %s\n",
        sizes, static_cast<unsigned long long>(c.pixels), static_cast<unsigned long long>(c.wrong),
        static_cast<unsigned long long>(c.geometryWrong), static_cast<unsigned long long>(c.past),
        static_cast<unsigned long long>(launchChanged), static_cast<unsigned long long>(edge.pixels),
        static_cast<unsigned long long>(edge.past), ok ? "PASS" : "CHECK");
    say("dxil tiles gate share maths control: the truncated pixel x the share (the first fix), in the wrong tile "
        "%llu of %llu -> %s\n",
        static_cast<unsigned long long>(c.oldWrong), static_cast<unsigned long long>(c.pixels),
        c.oldWrong > 0 ? "FAIL as it must" : "CHECK");
    check(ok && c.oldWrong > 0, "screen tiles: every focus pixel in its exact live tile, none past the grid");
}

void writer_checks() {
    const auto cs = compile(kWriterCs, L"cs_6_5"), other = compile(kNotWriterCs, L"cs_6_5");
    const dxil::TileWriter w = dxil::tile_writer(dxil::disassemble(cs.data(), cs.size()));
    const dxil::TileWriter n = dxil::tile_writer(dxil::disassemble(other.data(), other.size()));
    const bool ok = w.found && w.cbSpace == 0 && w.cbReg == 0 && w.row == 12 && w.comp == 0 && w.strideFloat &&
                    w.shift == 4 && w.uavs.size() == 2 && w.threads[0] == 8 && w.threads[1] == 8;
    say("dxil tiles gate writer: found=%d stride b%u space%u row %u.%u float=%d shift %u lists %zu threads %ux%u (%s) "
        "-> %s\n",
        w.found ? 1 : 0, w.cbReg, w.cbSpace, w.row, w.comp, w.strideFloat ? 1 : 0, w.shift, w.uavs.size(), w.threads[0],
        w.threads[1], w.why.c_str(), ok ? "PASS" : "CHECK");
    say("dxil tiles gate writer control: stores at the thread's index, found=%d (%s) -> %s\n", n.found ? 1 : 0,
        n.why.c_str(), n.found ? "CHECK (taken)" : "FAIL as it must");
    check(ok && !n.found, "screen tiles: a tile list's writer found by its stores; not a store at the thread's index");
}

// Screen reads (Options::screenReads), as a deferred renderer's water and glass read the scene behind them: a texture
// by its index in the frame's constants at pos / size, at pos / size minus a refraction offset, at a select of the
// refracted and the plain UV (the plain one when the refracted leaves the screen), and with an explicit mip; beside
// them reads that look alike and must be left: a material texture at its texcoord through the same index, a screen
// read through a fixed binding, of a 3D texture, at the view's UV ((pos - offset) / size), at pos x a literal.
constexpr char kReadsPs[] = R"(
cbuffer Frame : register(b1) { float4 pad0[3]; float4 screen; float4 refr; uint4 idx; float4 view; };
Texture2D<float4> bindless[] : register(t0, space1);
Texture3D<float4> volumes[] : register(t0, space2);
Texture2D<float4> fixedTex : register(t0);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, float2 tc : TEXCOORD0, float3 n : NORMAL) : SV_Target {
    const float2 uv = pos.xy / screen.xy;
    const float4 plain = bindless[NonUniformResourceIndex(idx.x)].SampleLevel(s, uv, 0);
    const float2 off = n.xy * refr.xy / max(n.z, 1.0);
    const float4 bent = bindless[NonUniformResourceIndex(idx.y)].SampleLevel(s, uv - off, refr.w);
    float2 r = uv - refr.zw * n.xy;
    if (any(r <= 0) || any(r >= 1)) r = uv;
    const float4 water = bindless[NonUniformResourceIndex(idx.x)].SampleLevel(s, r, 0);
    const float4 material = bindless[NonUniformResourceIndex(idx.x)].Sample(s, tc);
    const float4 fixedRead = fixedTex.SampleLevel(s, uv, 0);
    const float4 fog = volumes[NonUniformResourceIndex(idx.z)].SampleLevel(s, float3(uv, n.z), 0);
    const float4 sky = bindless[NonUniformResourceIndex(idx.w)].SampleLevel(s, (pos.xy - view.xy) / view.zw, 0);
    const float4 dither = bindless[NonUniformResourceIndex(idx.w)].SampleLevel(s, pos.xy * 0.125, 0);
    return plain + bent * 0.5 + water * 0.25 + material * 0.125 + fixedRead + fog + sky + dither;
}
)";

void read_checks() {
    const auto ps = compile(kReadsPs, L"ps_6_5");
    dxil::Options o = twin_options();
    o.screenTiles = false;
    o.screenReads = true;
    const dxil::Result r = dxil::rewrite(ps.data(), ps.size(), o);
    dxil::Options off = o;
    off.screenReads = false;
    const dxil::Result c = dxil::rewrite(ps.data(), ps.size(), off);
    const std::string ir =
        r.container.empty() ? std::string() : dxil::disassemble(r.container.data(), r.container.size());
    const std::string cIr =
        c.container.empty() ? std::string() : dxil::disassemble(c.container.data(), c.container.size());
    // (each read's x and y through one select of ours; the index where the buffer holds it, b1's register 5)
    const size_t selects = count_of(ir, "%sq.rn"), cSelects = count_of(cIr, "%sq.rn");
    bool where = r.readsAt.size() == 3;
    for (const dxil::MaskRead& m : r.readsAt) where = where && m.cbReg == 1 && m.reg == 5 && m.comp <= 1;
    const bool ok = r.error.empty() && r.validated && r.readsLive == 3 && r.readsMoved == 2 && r.readsLeft == 0 &&
                    r.readsAlike == 4 && r.readsNotAtPos == 1 && selects >= 6 && where;
    say("dxil reads gate screen reads: validated=%d rewritten=%d (moved %d) left=%d looked alike=%d not at the "
        "position=%d selects=%zu indexes at b1 5.x/y=%d (%s%s) -> %s\n",
        r.validated ? 1 : 0, r.readsLive, r.readsMoved, r.readsLeft, r.readsAlike, r.readsNotAtPos, selects,
        where ? 1 : 0, r.error.c_str(), r.notes.c_str(), ok ? "PASS" : "CHECK");
    say("dxil reads gate screen reads control: the rule off, rewritten=%d selects=%zu -> %s\n", c.readsLive, cSelects,
        c.error.empty() && c.readsLive == 0 && cSelects == 0 ? "FAIL as it must" : "CHECK (rewritten anyway)");
    check(ok, "screen reads: plain, offset and select reads by an index rewritten (validated); the look-alikes left");
    check(c.error.empty() && c.readsLive == 0 && cSelects == 0, "screen reads: the rule off leaves every read");
}

// Every container of a folder: the pixel shaders' lookups through the twin's real rewrite (with the masks' and the
// mip bias's rules, as the core makes twins), the compute shaders' writers. Names each shader whose lookups were left.
int tile_corpus(const char* folder) {
    int ps = 0, withLookups = 0, lookups = 0, leftShaders = 0, left = 0, stray = 0, refused = 0, unvalidated = 0,
        cs = 0, writers = 0;
    int withReads = 0, reads = 0, readsMoved = 0, readsLeft = 0, readsAlike = 0, readsNotAtPos = 0;
    std::string leftNames, writerNames, refusedNames, readNames;
    std::map<std::string, int> readsAt;  // b<reg> <row>.<comp> -> reads rewritten through an index there
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        if (entry.path().extension() != ".dxil") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string ir = dxil::disassemble(b.data(), b.size());
        const std::string digest = entry.path().stem().string();
        char hash[24];
        std::snprintf(hash, sizeof(hash), "%016llx",
                      static_cast<unsigned long long>(mv::live_hash(b.data(), b.size())));
        if (ir.find("!{!\"cs\", i32 6") != std::string::npos) {
            ++cs;
            const dxil::TileWriter w = dxil::tile_writer(ir);
            if (w.found) {
                ++writers;
                writerNames += " " + digest.substr(0, 8) + " (cs " + hash + ", lists " + std::to_string(w.uavs.size()) +
                               ", shift " + std::to_string(w.shift) + ")";
            }
            continue;
        }
        if (ir.find("!{!\"ps\", i32 6") == std::string::npos) continue;
        ++ps;
        dxil::Options o = twin_options();
        o.screenMasks = o.mipBias = o.screenReads = true;
        const dxil::Result r = dxil::rewrite(b.data(), b.size(), o);
        if (!r.error.empty()) {
            ++refused;
            if (refusedNames.size() < 2000)
                refusedNames += "\n     refused " + digest + " (ps " + hash + "): " + r.error;
            continue;
        }
        if (r.changed && !r.validated) ++unvalidated;
        if (r.tileLookups) ++withLookups;
        lookups += r.tileLookups;
        stray += r.tileStray;
        withReads += r.readsLive ? 1 : 0;
        reads += r.readsLive;
        readsMoved += r.readsMoved;
        readsLeft += r.readsLeft;
        readsAlike += r.readsAlike;
        readsNotAtPos += r.readsNotAtPos;
        for (const dxil::MaskRead& m : r.readsAt)
            ++readsAt["b" + std::to_string(m.cbReg) + " " + std::to_string(m.reg) + "." + "xyzw"[m.comp & 3]];
        if (r.readsLive || r.readsLeft)
            readNames += "\n     reads " + digest + " (ps " + hash + "): " + std::to_string(r.readsLive) + " (moved " +
                         std::to_string(r.readsMoved) + "), left " + std::to_string(r.readsLeft) + ", alike " +
                         std::to_string(r.readsAlike) + ", not at the position " + std::to_string(r.readsNotAtPos) +
                         (r.readsWhy.empty() ? std::string() : " (" + r.readsWhy + ")");
        if (r.tileLeft) {
            ++leftShaders;
            left += r.tileLeft;
            leftNames +=
                "\n     left " + digest + " (ps " + hash + "): " + std::to_string(r.tileLeft) + " (" + r.tileWhy + ")";
        }
    }
    say("tile corpus: %d pixel shaders: %d look up screen tiles, %d lookup(s) rewritten, %d lookup(s) left (in %d "
        "shader(s)), %d stray pixel / 16 value(s), %d twin(s) refused for other reasons, %d not validated%s%s\n",
        ps, withLookups, lookups, left, leftShaders, stray, refused, unvalidated, leftNames.c_str(),
        refusedNames.c_str());
    say("tile corpus: %d compute shaders: %d tile list writer(s):%s\n", cs, writers, writerNames.c_str());
    std::string at;
    for (const auto& [k, v] : readsAt) at += " " + k + " x" + std::to_string(v);
    say("read corpus: %d pixel shaders: %d with screen reads, %d read(s) rewritten (%d past pos / size), %d left, %d "
        "looked alike, %d not at the position; indexes:%s%s\n",
        ps, withReads, reads, readsMoved, readsLeft, readsAlike, readsNotAtPos, at.c_str(),
        GetEnvironmentVariableA("SIM_QVFR_READ_NAMES", nullptr, 0) ? readNames.c_str() : "");
    return ps ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!dxil::dxc_load().compiler) {
        check(false, "screen tiles: dxcompiler.dll loaded (the checks need it)");
        return test_result();
    }
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--tile-corpus") == 0) return tile_corpus(argv[i + 1]);
    char out[512] = {};
    if (GetEnvironmentVariableA("SIM_QVFR_TILE_REPORT", out, sizeof(out)) && out[0] && fopen_s(&report, out, "w"))
        report = nullptr;
    lookup_checks();
    share_checks();
    writer_checks();
    read_checks();
    char corpus[512] = {};
    if (GetEnvironmentVariableA("SIM_QVFR_TILE_CORPUS", corpus, sizeof(corpus)) && corpus[0])
        check(tile_corpus(corpus) == 0, "screen tiles: the corpus read");
    if (report) {
        std::fprintf(report, "failures %d\n", failures);
        std::fclose(report);
    }
    return test_result();
}
