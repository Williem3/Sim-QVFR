// [experiment] ace_multiview_leave_out's pure parts (engine/multiview/logic_leave_out.h): the key's text read, the
// frozen list's order the same whatever order the pipelines were seen in, every group of half:<i>/<n> together naming
// each entry exactly once, and a pipeline stream's outputs (blend, depth writes, targets).
#include "multiview/leave_out_logic.h"
#include "engine/multiview/logic_leave_out.h"
#include "multiview/logic_pure.h"

#include <cstdlib>
#include <random>

namespace mv12test {

uint64_t shader_hash(const std::vector<uint8_t>& code) {
    uint64_t h = 14695981039346656037ull;
    for (const uint8_t b : code) h = (h ^ b) * 1099511628211ull;
    return h;
}
std::string hash_key(const std::vector<uint8_t>& code) {
    char t[40];
    std::snprintf(t, sizeof(t), "hash:%016llx", static_cast<unsigned long long>(shader_hash(code)));
    return t;
}
InForce leave_in_force() {
    InForce f;
    f.line = log_last("d3d12 multiview: leave out: in force: set ");
    const size_t at = f.line.find("in force: set ");
    if (at == std::string::npos) return f;
    f.set = std::atoi(f.line.c_str() + at + 14);
    const size_t colon = f.line.find("): frame ", at);
    const size_t of = colon == std::string::npos ? std::string::npos : f.line.find(": ", colon + 9);
    if (of != std::string::npos &&
        sscanf_s(f.line.c_str() + of, ": %lld draws and %lld dispatches", &f.draws, &f.dispatches) != 2)
        f.draws = f.dispatches = -1;
    return f;
}

int leave_list_number(uint64_t hash) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    char hex[24];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    int n = -1;
    for (std::string line; std::getline(f, line);) {
        const size_t at = line.find("leave out: list #");
        if (at != std::string::npos && line.find(hex) != std::string::npos) n = std::atoi(line.c_str() + at + 17);
    }
    return n;
}

void leave_out_logic_checks() {
    // The key's texts: each kind, case and spaces as a person types them; anything else nothing.
    using A = mv::LeaveOutAsk;
    struct Case {
        const char* text;
        A::Kind kind;
    } cases[] = {{"", A::kNone},
                 {"   ", A::kNone},
                 {"list", A::kList},
                 {" LIST ", A::kList},
                 {"half:1/4", A::kHalf},
                 {"HALF: 0 / 2", A::kHalf},
                 {"list:3-5,9", A::kNumbers},
                 {"list: 7", A::kNumbers},
                 {"hash:0xABC, def", A::kHash},
                 {"half:4/4", A::kBad},
                 {"half:x/2", A::kBad},
                 {"half:0/0", A::kBad},
                 {"list:5-3", A::kBad},
                 {"list:", A::kBad},
                 {"hash:0", A::kBad},
                 {"hash:zz", A::kBad},
                 {"foo", A::kBad},
                 {"other:1", A::kBad}};
    int wrong = 0;
    for (const Case& c : cases) {
        const A a = mv::parse_leave_out(c.text);
        if (a.kind != c.kind) {
            ++wrong;
            std::printf("     leave out parse: '%s' read as %d, not %d (%s)\n", c.text, a.kind, c.kind, a.why.c_str());
        }
    }
    const A half = mv::parse_leave_out("HALF: 0 / 2"), nums = mv::parse_leave_out("list:3-5,9"),
            hashes = mv::parse_leave_out("hash:0xABC, def,abc"), one = mv::parse_leave_out("list:7"),
            oneHash = mv::parse_leave_out("hash:b24b91ea");
    const bool values = half.group == 0 && half.groups == 2 && nums.numbers.size() == 2 && nums.numbers[0].first == 3 &&
                        nums.numbers[0].second == 5 && nums.numbers[1].first == 9 && hashes.hashes.size() == 2 &&
                        hashes.hashes[0] == 0xabc && hashes.hashes[1] == 0xdef && one.names_one() &&
                        oneHash.names_one() && !nums.names_one() && !half.names_one() &&
                        mv::leave_out_hash_index(hashes, 0, 0xdef) == 1 && mv::leave_out_hash_index(hashes, 0, 0) < 0 &&
                        mv::leave_out_names_index(nums, 4, 20) && !mv::leave_out_names_index(nums, 6, 20) &&
                        mv::leave_out_names_index(nums, 9, 20) && !mv::leave_out_names_index(nums, 9, 9);
    const bool parsed = wrong == 0 && values;
    std::printf("d3d12 multiview gate leave out parse: cases=%zu wrong=%d values=%d -> %s\n", std::size(cases), wrong,
                values ? 1 : 0, parsed ? "PASS" : "CHECK (see the lines above)");
    check(parsed, "leave out: the key's texts read as their kind, the rest nothing");

    // half:<i>/<n>: the groups of one n cover each entry of the list exactly once, contiguous, for any size. Control:
    // groups that end one entry late name some twice.
    int gaps = 0, twice = 0, ctlTwice = 0, runs = 0;
    for (const uint32_t size : {0u, 1u, 2u, 7u, 100u, 203u, 4097u})
        for (const uint32_t n : {1u, 2u, 3u, 4u, 16u, 250u, 4096u}) {
            std::vector<int> seen(size, 0), ctl(size, 0);
            A a;
            a.kind = A::kHalf;
            a.groups = n;
            for (uint32_t i = 0; i < n; ++i) {
                a.group = i;
                for (uint32_t e = 0; e < size; ++e) seen[e] += mv::leave_out_names_index(a, e, size) ? 1 : 0;
                const auto g = mv::leave_out_group(i, n, size);
                for (uint32_t e = g.first; e < std::min(size, g.second + 1); ++e) ++ctl[e];
            }
            for (uint32_t e = 0; e < size; ++e) {
                gaps += seen[e] == 0;
                twice += seen[e] > 1;
                ctlTwice += ctl[e] > 1;
            }
            ++runs;
        }
    const bool cover = gaps == 0 && twice == 0;
    std::printf("d3d12 multiview gate leave out groups: %d size x n runs, entries missed=%d named twice=%d -> %s\n",
                runs, gaps, twice, cover ? "PASS" : "CHECK");
    std::printf("d3d12 multiview gate leave out groups control: groups one entry longer, named twice=%d -> %s\n",
                ctlTwice, ctlTwice > 0 ? "FAIL as it must" : "CHECK");
    check(cover && ctlTwice > 0, "leave out: every group of half:<i>/<n> together names each entry exactly once");

    // The frozen list's order: the same whatever order its pipelines were first seen in (sorted by their hashes,
    // then outputs). Control: the order first seen differs between the two runs.
    std::vector<mv::LeaveOutKey> keys;
    std::mt19937_64 rnd(7);
    for (int i = 0; i < 300; ++i) keys.push_back({rnd(), i % 3 ? rnd() : 0, static_cast<uint64_t>(i % 5)});
    keys.push_back({keys[0].a, keys[0].b, keys[0].outputs + 1});  // (the same shaders, other outputs: its own entry)
    std::vector<mv::LeaveOutKey> other = keys;
    std::shuffle(other.begin(), other.end(), rnd);
    const bool firstDiffers = !(other == keys);
    auto frozen = [](std::vector<mv::LeaveOutKey> v) {
        std::map<mv::LeaveOutKey, int> m;
        for (const mv::LeaveOutKey& k : v) m.emplace(k, 0);
        std::vector<mv::LeaveOutKey> out;
        for (const auto& [k, x] : m) out.push_back(k);
        return out;
    };
    const std::vector<mv::LeaveOutKey> f1 = frozen(keys), f2 = frozen(other);
    const bool same = f1 == f2 && f1.size() == keys.size();
    std::printf("d3d12 multiview gate leave out order: %zu pipelines, two first-seen orders, lists same=%d -> %s\n",
                f1.size(), same ? 1 : 0, same ? "PASS" : "CHECK");
    std::printf("d3d12 multiview gate leave out order control: the first-seen orders differ=%d -> %s\n",
                firstDiffers ? 1 : 0, firstDiffers ? "FAIL as it must" : "CHECK");
    check(same && firstDiffers, "leave out: the frozen list's order is the hashes', not the order first seen");

    // A stream's outputs: target 0 blend off (overwrites), target 1 blend on, depth written; then no depth writes.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.BlendState.IndependentBlendEnable = TRUE;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.BlendState.RenderTarget[1].BlendEnable = TRUE;
    d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.DepthStencilState.DepthEnable = TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 2;
    d.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count = 1;
    const std::vector<uint8_t> s1 = mv::stream_of_desc(d);
    mv::PipeOutputs o1, o2;
    const bool read1 = mv::pipe_outputs(s1.data(), s1.size(), o1);
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    const std::vector<uint8_t> s2 = mv::stream_of_desc(d);
    const bool read2 = mv::pipe_outputs(s2.data(), s2.size(), o2);
    const std::string t1 = mv::pipe_outputs_text(o1), t2 = mv::pipe_outputs_text(o2);
    const bool outs = read1 && read2 && o1.rtN == 2 && !o1.blend[0] && o1.blend[1] && o1.depthWrite && !o2.depthWrite &&
                      t1.find("fmt 10 blend off (overwrites)") != std::string::npos &&
                      t1.find("fmt 28 blend on") != std::string::npos && t1.find("written") != std::string::npos &&
                      t2.find("not written") != std::string::npos && o1.signature() != o2.signature();
    std::printf("d3d12 multiview gate leave out outputs: '%s' / '%s' -> %s\n", t1.c_str(), t2.c_str(),
                outs ? "PASS" : "CHECK");
    check(outs, "leave out: a stream's targets, blending and depth writes read for the list lines");
}

}  // namespace mv12test
