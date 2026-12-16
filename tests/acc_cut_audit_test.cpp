// Audit on real data: ACC's own constant buffers from recorded dumps (tests/fixtures/acc-dumps: the post chain
// from the scene's end on, launch 2 FXAA capture 1522 and launch 3 FSR capture 1292), every buffer of a pass
// the cut works on (an eye's viewport at a level, or a compute pass binding an eye's View) taken through the cut's
// rewrite (api_focus_test_cut_floats: the value map, its pairs and the edge rule) at the recorded sizes, with
// acc_cut_uv_rewrite off and on. The output is scanned for any float still equal to an uncut eye quantity: the eye's
// edges within 4 px over the targets (each level 0..3), its sizes, right-eye start and centre in pixels, its inverses,
// its ratios to the targets and to the output. Every survivor is listed (pass, buffer, float, value, what it is). With
// the rewrite on, none may remain but those named in kExplained. (recon: acc/settings-resilience)
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "games/acc/api_focus.h"

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

struct Fixture {
    const char* file;
    int cutW, cutH, outW, outH;  // the cut (the ledger's cut=), the eye's size handed over (FSR: its output)
};
const Fixture kFixtures[] = {
    {"launch2-fxaa-1522.txt", 1038, 833, 3165, 2542},
    {"launch3-fsr-1292.txt", 696, 559, 4172, 3351},
};

// Survivors explained (pass kind and viewport, buffer, float): none so far.
const std::set<std::string> kExplained = {};

struct Quantity {
    double v;
    std::string what;
};

double halved(double v, int k) {
    for (int i = 0; i < k; ++i)
        v = std::ceil(v / 2);
    return v;
}
bool round_value(double v) {
    v = std::fabs(v);
    return (v <= 16 && std::fabs(v - std::round(v)) < 1e-7 * std::max(1.0, v)) || std::fabs(v - 0.5) < 1e-9 ||
           std::fabs(v - 0.25) < 1e-9 || std::fabs(v - 0.125) < 1e-9;
}

// The uncut eye quantities of eye `e` (its geometry w x h at x0 in bw x bh, its output ow x oh), each named; values that
// are also the cut's own (same number, cut geometry) left out: a match there says nothing.
std::vector<Quantity> uncut_quantities(int e, double w, double h, double x0, double bw, double bh, double ow, double oh, int cw,
                                       int ch) {
    std::vector<Quantity> q;
    const auto add = [&](double v, const std::string& what) {
        if (v > 0 && !round_value(v))
            q.push_back({v, what});
    };
    char t[96];
    for (int k = 0; k <= 3; ++k) {
        const double bwk = bw / (1 << k), bhk = bh / (1 << k), x0k = halved(x0, k), wk = halved(w, k), hk = halved(h, k);
        for (int d = -4; d <= 4; ++d) {
            if (e == 1) {
                std::snprintf(t, sizeof(t), "(X1%+d)/BW level %d", d, k);
                add((x0k + d) / bwk, t);
            }
            std::snprintf(t, sizeof(t), "(%sW%+d)/BW level %d", e ? "X1+" : "", d, k);
            add((x0k + wk + d) / bwk, t);
            std::snprintf(t, sizeof(t), "(H%+d)/BH level %d", d, k);
            add((hk + d) / bhk, t);
        }
        std::snprintf(t, sizeof(t), "W level %d (px)", k);
        add(wk, t);
        std::snprintf(t, sizeof(t), "H level %d (px)", k);
        add(hk, t);
        if (e == 1) {
            std::snprintf(t, sizeof(t), "X1 level %d (px)", k);
            add(x0k, t);
            std::snprintf(t, sizeof(t), "X1+W level %d (px)", k);
            add(x0k + wk, t);
        }
        std::snprintf(t, sizeof(t), "%sW/2 level %d (px, the centre)", e ? "X1+" : "", k);
        add(x0k + wk / 2, t);
        std::snprintf(t, sizeof(t), "1/W level %d", k);
        add(1 / wk, t);
        std::snprintf(t, sizeof(t), "1/H level %d", k);
        add(1 / hk, t);
    }
    if (std::fabs(ow - w) > 1.5) {
        add(w / ow, "W/O");
        add(h / oh, "H/O");
        add(std::fabs(0.5 * w / ow - 0.5), "0.5 W/O - 0.5");
        add(std::fabs(0.5 * h / oh - 0.5), "0.5 H/O - 0.5");
        add(0.5 * w / ow - 0.5 + x0, "0.5 W/O - 0.5 + X1");
        add(ow / w, "O/W");
        add(oh / h, "O/H");
    }
    // the cut's own values: a quantity equal to one of them is not a survivor
    std::vector<double> cut;
    for (int k = 0; k <= 3; ++k) {
        const double bwk = bw / (1 << k), bhk = bh / (1 << k), cx0 = e ? halved(cw + 2, k) : 0, cwk = halved(cw, k), chk = halved(ch, k);
        for (int d = -4; d <= 4; ++d) {
            cut.push_back((cx0 + d) / bwk);
            cut.push_back((cx0 + cwk + d) / bwk);
            cut.push_back((chk + d) / bhk);
        }
        for (const double v : {cwk, chk, cx0, cx0 + cwk, cx0 + cwk / 2, 1 / cwk, 1 / chk, 1 / bwk, 1 / bhk, bwk, bhk})
            cut.push_back(v);
        // the targets' own (the cut keeps them): (BW+d)/BW, (BH+d)/BH. ACC's tone passes hold 6338/6336 in both eyes, the
        // same number as the right eye's (X1+W+2)/BW at level 1 (3169/3168): not the eye's
        for (int d = -4; d <= 4; ++d) {
            cut.push_back((bwk + d) / bwk);
            cut.push_back((bhk + d) / bhk);
        }
    }
    std::vector<Quantity> out;
    for (const Quantity& x : q) {
        bool also = false;
        for (const double c : cut)
            also = also || std::fabs(c - x.v) <= 1e-6 * x.v;
        if (!also)
            out.push_back(x);
    }
    return out;
}

struct Pass {
    std::string line;
    int eye = -1;
    bool compute = false;
    struct Cb {
        std::string name;
        std::vector<float> f;
    };
    std::vector<Cb> cbs;
    int viewEye = -1;
};

std::string field(const std::string& line, const char* key) {
    const size_t at = line.find(std::string(" ") + key + "=");
    if (at == std::string::npos)
        return "";
    const size_t from = at + std::strlen(key) + 2, end = line.find(' ', from);
    return line.substr(from, end == std::string::npos ? std::string::npos : end - from);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    for (const Fixture& fx : kFixtures) {
        const std::string path = std::string(SIM_QVFR_ACC_DUMP_FIXTURES) + "/" + fx.file;
        std::ifstream in(path, std::ios::binary);
        check(static_cast<bool>(in), std::string("the fixture ") + fx.file + " read");
        if (!in)
            continue;
        std::string line, context;
        std::vector<Pass> passes;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.rfind("context", 0) == 0) {
                context = line;
            } else if (line.rfind("pass ", 0) == 0) {
                Pass p;
                p.line = line;
                p.eye = std::atoi(field(line, "eye").c_str());
                p.compute = line.find("kind=CS") != std::string::npos;
                passes.push_back(p);
            } else if (line.rfind("  cb ", 0) == 0 && !passes.empty()) {
                Pass& p = passes.back();
                const size_t colon = line.find(" B:");
                const std::string name = line.substr(5, line.find(' ', 5) - 5);
                if (line.find("a View, rect ") != std::string::npos) {
                    const double rx = std::atof(line.c_str() + line.find("a View, rect ") + 13);
                    p.viewEye = rx > 0.5 ? 1 : 0;
                    continue;
                }
                if (colon == std::string::npos || line.find("floats)") == std::string::npos)
                    continue;
                Pass::Cb cb;
                cb.name = name;
                std::istringstream ss(line.substr(colon + 3));
                std::string tok;
                while (ss >> tok && tok[0] != '(')
                    cb.f.push_back(static_cast<float>(std::atof(tok.c_str())));
                p.cbs.push_back(cb);
            }
        }
        // the geometry: eyeBuffer=BWxBH eye0=0,0,WxH eye1=X1,0,WxH
        double bw = 0, bh = 0, w = 0, h = 0, x1 = 0;
        sscanf_s(field(context, "eyeBuffer").c_str(), "%lfx%lf", &bw, &bh);
        sscanf_s(field(context, "eye1").c_str(), "%lf,%*lf,%lfx%lf", &x1, &w, &h);
        std::printf("---- %s: eyes %gx%g, the right at %g, in %gx%g; the cut %dx%d; handed over at %dx%d; %zu dumped passes\n",
                    fx.file, w, h, x1, bw, bh, fx.cutW, fx.cutH, fx.outW, fx.outH, passes.size());
        check(bw > 0 && w > 0 && x1 > 0, std::string(fx.file) + ": its geometry read from the context line");
        acc::ApiFocusTestGeometry g;
        g.eyeW = static_cast<int>(w);
        g.eyeH = static_cast<int>(h);
        g.eyeX1 = static_cast<int>(x1);
        g.bufferW = static_cast<int>(bw);
        g.bufferH = static_cast<int>(bh);
        g.focusW = fx.cutW;
        g.focusH = fx.cutH;
        g.cut = true;
        for (const bool uv : {false, true}) {
            int survivors = 0, unexplained = 0, cutPasses = 0;
            std::map<std::string, int> notCut;
            for (const Pass& p : passes) {
                const int e = p.eye >= 0 ? p.eye : p.compute ? p.viewEye : -1;
                const std::string where = field(p.line, "i") + " " + field(p.line, "kind") + " vp=" + field(p.line, "vp") +
                                          " role=" + field(p.line, "role");
                if (e < 0) {
                    ++notCut[field(p.line, "kind") + " vp=" + field(p.line, "vp")];
                    continue;
                }
                ++cutPasses;
                const std::vector<Quantity> q =
                    uncut_quantities(e, w, h, e ? x1 : 0, bw, bh, fx.outW, fx.outH, fx.cutW, fx.cutH);
                for (const Pass::Cb& cb : p.cbs) {
                    std::vector<float> out(cb.f.size());
                    acc::api_focus_test_cut_floats(g, uv, fx.outW, fx.outH, e, cb.f.data(), out.data(), static_cast<int>(cb.f.size()));
                    for (size_t i = 0; i < out.size(); ++i)
                        for (const Quantity& x : q)
                            if (std::fabs(std::fabs(out[i]) - x.v) <= 2e-6 * x.v) {
                                const std::string key = where + " " + cb.name + "[" + std::to_string(i) + "]";
                                const bool ok = kExplained.count(key) != 0;
                                std::printf("     %s %s: %s = %.9g is the uncut %s (eye %d)%s\n", uv ? "AFTER " : "BEFORE", key.c_str(),
                                            cb.name.c_str(), out[i], x.what.c_str(), e, ok ? " (explained)" : "");
                                ++survivors;
                                unexplained += ok ? 0 : 1;
                                break;
                            }
                }
            }
            std::printf("     %s: %d passes the cut works on, %d survivors (%d unexplained)\n",
                        uv ? "acc_cut_uv_rewrite=1" : "acc_cut_uv_rewrite=0", cutPasses, survivors, unexplained);
            if (!uv) {
                check(survivors > 0, std::string(fx.file) + ": without the rewrite the audit finds uncut eye values (" +
                                         std::to_string(survivors) + ")");
            } else {
                check(unexplained == 0, std::string(fx.file) + ": with acc_cut_uv_rewrite no uncut eye value is left (" +
                                            std::to_string(unexplained) + " unexplained)");
                std::string nc;
                for (const auto& [k, n] : notCut)
                    nc += (nc.empty() ? "" : ", ") + k + " x" + std::to_string(n);
                std::printf("     passes the cut doesn't work on (no eye viewport, no eye View): %s\n", nc.empty() ? "none" : nc.c_str());
            }
        }
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
