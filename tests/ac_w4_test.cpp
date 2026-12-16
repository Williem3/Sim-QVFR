// Assetto Corsa's mod, stage W4's pure parts (src/games/ac/mod_w4_logic.h): the shaders' names and the role table
// (ac_w4_shaders), the chain's rule, the probe's affine maps, the replay check's rule, the split and the verdict.
#include <cmath>
#include <cstring>
#include <string>

#include "games/ac/mod_w4_logic.h"
#include "mod_api/mod_multi_view.hpp"
#include "test_util.h"

using namespace acmod;

int SIM_QVFR_TEST_MAIN() {
    // The service's name of a shader and back (sqvfr::multi_view_shader_name's text).
    uint64_t h = 0;
    check(w4_hash_of("3f4044ecdbbfb7c2", h), "a 16-digit name parses");
    char name[17];
    sqvfr::multi_view_shader_name(h, name);
    check(std::string(name) == "3f4044ecdbbfb7c2" && w4_name_of(h) == "3f4044ecdbbfb7c2",
          "the name round-trips through the service's own naming");
    check(!w4_hash_of("3f4044ecdbbfb7c", h) && !w4_hash_of("3f4044ecdbbfb7cz", h), "a wrong name is refused");

    // The game's table: five roles, each by its capture's hash.
    std::vector<W4Shader> t = w4_default_shaders();
    check(t.size() == 5, "the game's five passes");
    uint64_t tone = 0, resolve = 0;
    w4_hash_of("3f4044ecdbbfb7c2", tone);
    w4_hash_of("2852c53ef0bde843", resolve);
    check(w4_role_of(t, tone) == static_cast<int>(W4Role::Tone) && w4_role_of(t, resolve) == static_cast<int>(W4Role::Resolve) &&
              w4_role_of(t, 12345) == -1,
          "the roles by hash");
    // ac_w4_shaders: a role named replaces the game's for it (variants allowed); a bad entry leaves the table.
    std::string why;
    check(w4_parse_shaders("tone=0123456789abcdef, tone=fedcba9876543210", t, &why) && t.size() == 6 &&
              w4_role_of(t, tone) == -1 && w4_role_of(t, resolve) == static_cast<int>(W4Role::Resolve),
          "ac_w4_shaders: two tone variants replace the game's tone");
    const size_t before = t.size();
    check(!w4_parse_shaders("tone=xyz", t, &why) && t.size() == before && why.find("tone=xyz") != std::string::npos,
          "ac_w4_shaders: a bad entry refused, the table kept");
    check(!w4_parse_shaders("glare=0123456789abcdef", t, &why), "an unknown role refused");
    check(w4_parse_shaders("", t, &why) && t.size() == before, "empty: nothing changes");

    // The chain: required roles, order, links.
    W4ChainSeen c;
    for (int r = 0; r < kW4Roles; ++r) {
        c.seen[r] = c.linked[r] = true;
        c.order[r] = r * 10;
    }
    check(w4_chain_ok(c, W4Role::Final, &why), "the whole chain");
    W4ChainSeen d = c;
    d.seen[static_cast<int>(W4Role::Brightness)] = false;
    check(w4_chain_ok(d, W4Role::Final, &why), "the brightness pass is optional (a Custom Shaders Patch setting)");
    d = c;
    d.seen[static_cast<int>(W4Role::Resolve)] = false;
    check(!w4_chain_ok(d, W4Role::Tone, &why) && why == "no resolve pass seen", "no resolve: said");
    d = c;
    d.linked[static_cast<int>(W4Role::Input)] = false;
    check(!w4_chain_ok(d, W4Role::Tone, &why) && why.find("input pass doesn't read the output") != std::string::npos,
          "a broken link: said");
    d = c;
    d.order[static_cast<int>(W4Role::Tone)] = 5;
    check(!w4_chain_ok(d, W4Role::Tone, &why) && why.find("came before") != std::string::npos, "out of order: said");
    d = c;
    d.seen[static_cast<int>(W4Role::Final)] = false;
    check(w4_chain_ok(d, W4Role::Tone, &why) && !w4_chain_ok(d, W4Role::Final, &why), "the final only needed for the final");

    // The probe: an interpolant affine in the eye UV comes back exactly from its three texels.
    const auto f = [](float u, float v, float (&o)[2]) {
        o[0] = 0.3f + 2.0f * u - 0.5f * v;
        o[1] = -1.0f + 0.25f * u + 3.0f * v;
    };
    float p00[2], p10[2], p01[2], at[2], want[2];
    f(0.25f, 0.25f, p00);
    f(0.75f, 0.25f, p10);
    f(0.25f, 0.75f, p01);
    w4_probe_at(p00, p10, p01, 0.6f, 0.1f, at);
    f(0.6f, 0.1f, want);
    check(close_to(at[0], want[0], 1e-5) && close_to(at[1], want[1], 1e-5), "the probe's map reproduces the interpolant");
    w4_probe_at(p00, p10, p01, 2.0f, -1.0f, at);
    f(2.0f, -1.0f, want);
    check(close_to(at[0], want[0], 1e-4) && close_to(at[1], want[1], 1e-4), "... beyond the eye too (the big triangle)");

    // The replay check's rule.
    W3Measure m;
    m.cells = 500;
    m.mean = 0.1;
    m.p95 = 1.0;
    m.seamMeasured = true;
    m.rimDiff = 0.3;
    check(w4_check_pass(m, &why), "a replay within rounding PASSES");
    m.mean = 0.8;
    check(!w4_check_pass(m, &why) && why.find("mean") != std::string::npos, "a replay 0.8 steps off FAILS");
    m.mean = 0.1;
    m.seamMeasured = false;
    check(w4_check_pass(m, &why) && !w4_check_pass(m, &why, true) && why.find("rim not measured") != std::string::npos,
          "a chain with extra passes: the rim must be measured too");

    // The split names the largest part.
    W4Split s;
    s.judge = s.check = s.scene = true;
    s.judgeM.mean = 2.0;
    s.checkM.mean = 0.05;
    s.sceneM.mean = 1.5;
    check(w4_split_text(s).find("the largest part: the scene's density") != std::string::npos, "the split's reading");

    // The verdict.
    W4Tally v;
    v.views = 1200;
    v.replayed = 1199;
    v.check.pass = 4;
    v.judge.pass = 8;
    v.chain = "resolve a -> tone b";
    bool pass = false;
    std::string line = w4_verdict(v, pass);
    check(pass && line.find("-> PASS") != std::string::npos, "the verdict PASS");
    v.replayed = 1000;
    line = w4_verdict(v, pass);
    check(!pass && line.find("by W3's transfer (over 1%)") != std::string::npos, "too many fall-backs: CHECK");
    v.replayed = 1199;
    v.judge.fail = 1;
    line = w4_verdict(v, pass);
    check(!pass && line.find("W3 focus compares failed: 1") != std::string::npos, "a failed judge: CHECK");
    W4Settings w = w4_settings(-1);
    check(w.on && !w4_settings(0).on && w4_settings(1, "x").shaders == "x", "ac_w4 on by default (0.9.0), 0 turns it off");
    return test_result();
}
