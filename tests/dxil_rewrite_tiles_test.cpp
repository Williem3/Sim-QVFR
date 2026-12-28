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
    const bool found = t.lookups == 2 && t.left == 0 && ints == 2 && floats == 2 && xs == 2 && ys == 2;
    say("dxil tiles gate lookup found: lookups=%d divisions int %d float %d (x %d y %d) left=%d (%s) -> %s\n",
        t.lookups, ints, floats, xs, ys, t.left, t.why.c_str(), found ? "PASS" : "CHECK");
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
          "screen tiles: the focus twin's lookups at the live share (validated); the rule off leaves them");

    // Looked alike (a 16-pixel dither): left, named, nothing rewritten. No tile: nothing at all.
    const auto dither = compile(kDitherPs, L"ps_6_5"), plain = compile(kPlainPs, L"ps_6_5");
    const dxil::Result d = dxil::rewrite(dither.data(), dither.size(), o);
    const dxil::Result p = dxil::rewrite(plain.data(), plain.size(), o);
    const bool dOk = d.error.empty() && d.tileLookups == 0 && d.tileLeft == 2 &&
                     d.tileWhy.find("not on its way into") != std::string::npos;
    const bool pOk = p.error.empty() && p.tileLookups == 0 && p.tileLeft == 0;
    say("dxil tiles gate looked alike: dither lookups=%d left=%d (%s); plain lookups=%d left=%d -> %s\n", d.tileLookups,
        d.tileLeft, d.tileWhy.c_str(), p.tileLookups, p.tileLeft, dOk && pOk ? "PASS" : "CHECK");
    check(dOk && pOk, "screen tiles: a pixel / 16 that meets no stride is left and named; a plain shader untouched");
}

// The share's maths as the twin runs it (fp32, with and without a fused multiply-add): at share 1 the pixel itself;
// live, every launch pixel's tile inside the grid the region's whole 16-pixel blocks write.
void share_checks() {
    struct Eye {
        uint32_t w, h;
    };
    int bad1 = 0, past = 0, sizes = 0, farOff = 0;
    for (const Eye eye : {Eye{1248, 1344}, Eye{2074, 1667}, Eye{1556, 1248}, Eye{64, 64}, Eye{1816, 1458}})
        for (const uint32_t launch : {eye.w, eye.h}) {
            for (uint32_t e = 0; e < launch; ++e) {  // share 1: row 15 is 0
                const float v = static_cast<float>(e), r = v - v * 0.0f;
                bad1 += static_cast<uint32_t>(r) == e ? 0 : 1;
            }
            for (uint32_t live = mv::kLiveEyeBlock; live < launch; live += mv::kLiveEyeBlock) {
                if (live < launch / 4) continue;  // (the region never under a quarter)
                ++sizes;
                const float k = static_cast<float>(1.0 - static_cast<double>(live) / launch);
                const uint32_t lastTile = live / 16 - 1;
                for (uint32_t e = 0; e < launch; ++e) {
                    const float v = static_cast<float>(e);
                    const float plain = v - v * k, fused = std::fmaf(-v, k, v);
                    for (const float c : {plain, fused}) {
                        const uint32_t px = static_cast<uint32_t>(c);
                        past += px / 16 > lastTile ? 1 : 0;
                        const double exact = static_cast<double>(e) * live / launch;
                        farOff += std::fabs(c - exact) > 0.01 ? 1 : 0;
                    }
                }
            }
        }
    const bool ok = bad1 == 0 && past == 0 && farOff == 0 && sizes > 100;
    say("dxil tiles gate share maths: launch-size pixels changed=%d; live sizes %d, pixels past the last tile=%d, off "
        "the exact share by > 0.01 px=%d -> %s\n",
        bad1, sizes, past, farOff, ok ? "PASS" : "CHECK");
    // Control: the launch layout's tile (no scale) reaches past the live grid.
    int controlPast = 0;
    for (uint32_t e = 0; e < 1248; ++e) controlPast += e / 16 > 624 / 16 - 1 ? 1 : 0;
    say("dxil tiles gate share maths control: unscaled at 50%% of 1248, pixels past the last tile=%d -> %s\n",
        controlPast, controlPast > 0 ? "FAIL as it must" : "CHECK");
    check(ok && controlPast > 0, "screen tiles: share 1 is the pixel itself; live never past the region's last tile");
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

// Every container of a folder: the pixel shaders' lookups through the twin's real rewrite (with the masks' and the
// mip bias's rules, as the core makes twins), the compute shaders' writers. Names each shader whose lookups were left.
int tile_corpus(const char* folder) {
    int ps = 0, withLookups = 0, lookups = 0, leftShaders = 0, left = 0, refused = 0, unvalidated = 0, cs = 0,
        writers = 0;
    std::string leftNames, writerNames, refusedNames;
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
        o.screenMasks = o.mipBias = true;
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
        if (r.tileLeft) {
            ++leftShaders;
            left += r.tileLeft;
            leftNames +=
                "\n     left " + digest + " (ps " + hash + "): " + std::to_string(r.tileLeft) + " (" + r.tileWhy + ")";
        }
    }
    say("tile corpus: %d pixel shaders: %d look up screen tiles, %d lookup(s) rewritten, %d looked alike but left (in "
        "%d shader(s)), %d twin(s) refused for other reasons, %d not validated%s%s\n",
        ps, withLookups, lookups, left, leftShaders, refused, unvalidated, leftNames.c_str(), refusedNames.c_str());
    say("tile corpus: %d compute shaders: %d tile list writer(s):%s\n", cs, writers, writerNames.c_str());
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
    char corpus[512] = {};
    if (GetEnvironmentVariableA("SIM_QVFR_TILE_CORPUS", corpus, sizeof(corpus)) && corpus[0])
        check(tile_corpus(corpus) == 0, "screen tiles: the corpus read");
    if (report) {
        std::fprintf(report, "failures %d\n", failures);
        std::fclose(report);
    }
    return test_result();
}
