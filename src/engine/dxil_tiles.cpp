// Screen-tile lists in DXIL (dxil_tiles.h): a value graph over DXC's disassembly. A pixel's position (SV_Position x or
// y) flows through conversions, offsets and selects to a division by 16 (the tile), the tiles through conversions and
// rounding into tile(y) x stride + tile(x): that sum is a lookup. The compute side reads a store's index back to
// (stride x groupId.y + groupId.x) << shift.
#include "engine/dxil_tiles.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>

namespace simqvfr::dxil {
namespace {

std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r"), e = s.find_last_not_of(" \t\r");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}
bool starts(const std::string& s, const char* p) {
    return s.compare(0, std::strlen(p), p) == 0;
}
std::vector<std::string> split_top(const std::string& s) {  // commas outside (), [], {}, <>
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (const char c : s) {
        if (c == '(' || c == '[' || c == '{' || c == '<') ++depth;
        if (c == ')' || c == ']' || c == '}' || c == '>') --depth;
        if (c == ',' && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}
std::string last_word(const std::string& a) {
    const std::string t = trim(a);
    const size_t k = t.rfind(' ');
    return k == std::string::npos ? t : t.substr(k + 1);
}

// One instruction: its operation, the type after it, the called function, its operands (last words).
struct Ins {
    std::string op, type, fn;
    std::vector<std::string> args;
};
Ins parse(const std::string& rhsIn) {
    Ins in;
    std::string rhs = trim(rhsIn.substr(0, rhsIn.find(';')));
    const size_t sp = rhs.find(' ');
    in.op = rhs.substr(0, sp);
    std::string rest = sp == std::string::npos ? std::string() : rhs.substr(sp + 1);
    if (in.op == "call") {
        const size_t at = rest.find('@'), open = at == std::string::npos ? at : rest.find('(', at);
        if (open == std::string::npos) return in;
        in.fn = rest.substr(at + 1, open - at - 1);
        int depth = 0;
        size_t close = open;
        for (; close < rest.size(); ++close) {
            if (rest[close] == '(') ++depth;
            if (rest[close] == ')' && --depth == 0) break;
        }
        for (const std::string& a : split_top(rest.substr(open + 1, close - open - 1))) in.args.push_back(last_word(a));
        return in;
    }
    if (const size_t md = rest.find(", !"); md != std::string::npos) rest = rest.substr(0, md);
    static const char* const kFlags[] = {"fast", "nnan",    "ninf", "nsz", "arcp", "contract",
                                         "afn",  "reassoc", "nuw",  "nsw", "exact"};
    for (bool again = true; again;) {
        again = false;
        for (const char* f : kFlags)
            if (starts(rest, (std::string(f) + " ").c_str())) {
                rest = rest.substr(std::strlen(f) + 1);
                again = true;
            }
    }
    if (in.op == "phi") {  // phi T [ v, label ], ...
        for (size_t at = rest.find('['); at != std::string::npos; at = rest.find('[', at + 1)) {
            const size_t comma = rest.find(',', at);
            if (comma == std::string::npos) break;
            in.args.push_back(trim(rest.substr(at + 1, comma - at - 1)));
        }
        return in;
    }
    const size_t tsp = rest.find(' ');
    in.type = rest.substr(0, tsp);
    if (const size_t to = rest.find(" to "); to != std::string::npos) {  // a cast: op T v to T2
        in.args.push_back(last_word(rest.substr(0, to)));
        return in;
    }
    for (const std::string& a : split_top(rest)) in.args.push_back(last_word(a));
    return in;
}
bool literal(const std::string& v) {
    return !v.empty() && v[0] != '%';
}
std::optional<double> float_literal(const std::string& v) {
    if (!literal(v)) return std::nullopt;
    if (starts(v, "0x") && v.size() == 18) {  // (DXC writes a float it can't print exactly as a double's bits)
        const uint64_t bits = std::strtoull(v.c_str() + 2, nullptr, 16);
        double d;
        std::memcpy(&d, &bits, sizeof(d));
        return d;
    }
    char* end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    if (!end || *end) return std::nullopt;
    return d;
}
std::optional<long long> int_literal(const std::string& v) {
    if (!literal(v)) return std::nullopt;
    char* end = nullptr;
    const long long n = std::strtoll(v.c_str(), &end, 10);
    if (!end || *end) return std::nullopt;
    return n;
}

struct Defs {
    std::map<std::string, std::pair<size_t, Ins>> at;  // value -> (line, instruction)
    std::vector<std::string> order;                    // the values in line order
    Defs(const std::vector<std::string>& lines, size_t begin, size_t end) {
        for (size_t i = begin; i < end && i < lines.size(); ++i) {
            const std::string t = trim(lines[i]);
            if (t.size() < 2 || t[0] != '%') continue;
            const size_t eq = t.find(" = ");
            if (eq == std::string::npos) continue;
            at[t.substr(0, eq)] = {i, parse(t.substr(eq + 3))};
            order.push_back(t.substr(0, eq));
        }
    }
    const Ins* of(const std::string& v) const {
        const auto it = at.find(v);
        return it == at.end() ? nullptr : &it->second.second;
    }
};

// The value bits: a pixel coordinate (x, y), a tile coordinate (x, y), a tile row's first entry (tile y x stride).
constexpr unsigned kPixelX = 1, kPixelY = 2, kPixels = 3, kTileX = 4, kTileY = 8, kTiles = 12, kRow = 16;

bool passes(const Ins& in) {  // operations a coordinate keeps its meaning through
    static const std::set<std::string> kCasts = {"fptoui", "fptosi", "uitofp",  "sitofp", "zext", "sext",
                                                 "trunc",  "fpext",  "fptrunc", "select", "phi"};
    if (kCasts.count(in.op)) return true;
    if (in.op != "call" || in.args.empty()) return false;
    const long long op = int_literal(in.args[0]).value_or(-1);
    // Round_ne/ni/pi/z (26-29), FMax/FMin/IMax/IMin/UMax/UMin (35-40)
    return (starts(in.fn, "dx.op.unary.") && op >= 26 && op <= 29) ||
           (starts(in.fn, "dx.op.binary.") && op >= 35 && op <= 40);
}
std::vector<std::string> inputs_of(const Ins& in) {
    if (in.op == "select" && in.args.size() == 3) return {in.args[1], in.args[2]};
    if (in.op == "call" && !in.args.empty()) return {in.args.begin() + 1, in.args.end()};
    return in.args;
}
// A division of `operand` by the tile size: lshr/ashr 4, udiv/sdiv 16, fmul by 1/16, fdiv by 16.
bool tile_division(const Ins& in, std::string& operand, bool& isFloat, bool& isSigned) {
    if (in.args.size() != 2) return false;
    isFloat = in.op == "fmul" || in.op == "fdiv";
    isSigned = in.op == "ashr" || in.op == "sdiv";
    if ((in.op == "lshr" || in.op == "ashr") && int_literal(in.args[1]).value_or(0) == 4 && !literal(in.args[0])) {
        operand = in.args[0];
        return true;
    }
    if ((in.op == "udiv" || in.op == "sdiv") && int_literal(in.args[1]).value_or(0) == 16 && !literal(in.args[0])) {
        operand = in.args[0];
        return true;
    }
    if (in.op == "fdiv" && float_literal(in.args[1]).value_or(0) == 16.0 && !literal(in.args[0])) {
        operand = in.args[0];
        return true;
    }
    if (in.op == "fmul") {
        for (int k = 0; k < 2; ++k)
            if (float_literal(in.args[k]).value_or(0) == 0.0625 && !literal(in.args[1 - k])) {
                operand = in.args[1 - k];
                return true;
            }
    }
    return false;
}

}  // namespace

TileLookups tile_lookups(const std::vector<std::string>& lines, size_t begin, size_t end, int posId) {
    TileLookups out;
    const Defs defs(lines, begin, end);
    std::map<std::string, unsigned> bits;
    const std::string pos = "dx.op.loadInput.f32";
    for (const auto& [v, d] : defs.at) {
        const Ins& in = d.second;
        if (in.fn == pos && in.args.size() == 5 && int_literal(in.args[1]).value_or(-1) == posId) {
            const long long col = int_literal(in.args[3]).value_or(-1);
            if (col == 0 || col == 1) bits[v] = col ? kPixelY : kPixelX;
        }
    }
    if (bits.empty()) return out;
    struct Cand {
        size_t line;
        TileDivision d;
        bool mixed;
    };
    std::map<std::string, Cand> divisions;  // a tile value -> its division
    struct Index {
        size_t line;
        std::string tileX, tileY;
    };
    std::vector<Index> indexes;
    std::set<std::string> indexed;
    for (int pass = 0; pass < 16; ++pass) {  // (phis read values defined later: to a fixed point)
        bool changed = false;
        for (const std::string& v : defs.order) {
            const auto& d = defs.at.at(v);
            const Ins& in = d.second;
            auto of = [&](const std::string& a) {
                const auto it = bits.find(a);
                return it == bits.end() ? 0u : it->second;
            };
            unsigned all = 0;
            for (const std::string& a : inputs_of(in)) all |= of(a);
            if (!all) continue;
            unsigned now = 0;
            std::string operand;
            bool isFloat = false, isSigned = false;
            if (tile_division(in, operand, isFloat, isSigned) && (of(operand) & kPixels) && !(of(operand) & ~kPixels)) {
                const unsigned p = of(operand);
                const bool mixed = p == kPixels;
                now = mixed ? 0 : (p == kPixelX ? kTileX : kTileY);
                if (!divisions.count(v))
                    divisions[v] = {d.first, {d.first, operand, p == kPixelY ? 1 : 0, isFloat, isSigned}, mixed};
            } else if (passes(in)) {
                now = all;
            } else if (in.op == "add" && in.args.size() == 2) {
                const unsigned a = of(in.args[0]), b = of(in.args[1]);
                if ((a == kRow && b == kTileX) || (a == kTileX && b == kRow)) {
                    if (indexed.insert(v).second) {
                        const std::string& row = a == kRow ? in.args[0] : in.args[1];
                        const Ins* mul = defs.of(row);
                        std::string ty;
                        for (const std::string& m : mul ? mul->args : std::vector<std::string>{})
                            if (of(m) == kTileY) ty = m;
                        indexes.push_back({d.first, a == kTileX ? in.args[0] : in.args[1], ty});
                    }
                } else {
                    now = all & kPixels;
                }
            } else if (in.op == "sub" || in.op == "fadd" || in.op == "fsub") {
                now = all & kPixels;
            } else if (in.op == "mul" && in.args.size() == 2) {
                const unsigned a = of(in.args[0]), b = of(in.args[1]);
                if ((a == kTileY && b == 0) || (a == 0 && b == kTileY)) now = kRow;
            }
            if (now && (bits[v] | now) != bits[v]) {
                bits[v] |= now;
                changed = true;
            }
        }
        if (!changed) break;
    }
    auto note = [&](int& count, const std::string& why) {
        ++count;
        if (out.why.size() < 300 && out.why.find(why) == std::string::npos)
            out.why += (out.why.empty() ? "" : "; ") + why;
    };
    // The divisions behind a tile value, and every value on the way: back through the operations a tile keeps its
    // meaning through.
    std::function<void(const std::string&, int, std::set<std::string>&, std::set<std::string>&)> behind;
    behind = [&](const std::string& v, int depth, std::set<std::string>& seen, std::set<std::string>& found) {
        if (depth > 24 || !seen.insert(v).second) return;
        if (divisions.count(v)) {
            found.insert(v);
            return;
        }
        const Ins* in = defs.of(v);
        if (!in || !passes(*in)) return;
        for (const std::string& a : inputs_of(*in))
            if (bits.count(a) && (bits[a] & kTiles)) behind(a, depth + 1, seen, found);
    };
    // Each value's users (the values whose instruction reads it; a use by a line that defines nothing: "").
    std::map<std::string, std::set<std::string>> users;
    for (size_t i = begin; i < end && i < lines.size(); ++i) {
        const std::string t = trim(lines[i].substr(0, lines[i].find(';')));
        if (t.empty()) continue;
        const size_t eq = t[0] == '%' ? t.find(" = ") : std::string::npos;
        const std::string self = eq == std::string::npos ? std::string() : t.substr(0, eq);
        for (size_t at = t.find('%', eq == std::string::npos ? 0 : eq); at != std::string::npos;
             at = t.find('%', at + 1)) {
            size_t e = at + 1;
            while (e < t.size() && (std::isalnum(static_cast<unsigned char>(t[e])) || t[e] == '.' || t[e] == '_')) ++e;
            const std::string v = t.substr(at, e - at);
            if (v != self && bits.count(v)) users[v].insert(self);
        }
    }
    struct Found {
        std::set<std::string> divisions, path;  // (path: the tile values from the divisions to the index's operands)
        std::string row, index;
        bool ok = true;
    };
    std::vector<Found> found;
    for (const Index& ix : indexes) {
        Found f;
        std::set<std::string> sx, sy, seenX, seenY;
        behind(ix.tileX, 0, seenX, sx);
        if (!ix.tileY.empty()) behind(ix.tileY, 0, seenY, sy);
        f.divisions = sx;
        f.divisions.insert(sy.begin(), sy.end());
        f.path = seenX;
        f.path.insert(seenY.begin(), seenY.end());
        f.index = defs.order.empty() ? std::string() : [&] {
            for (const auto& [v, d] : defs.at)
                if (d.first == ix.line) return v;
            return std::string();
        }();
        if (const Ins* in = defs.of(f.index); in && in->args.size() == 2)
            f.row = bits[in->args[0]] == kRow ? in->args[0] : in->args[1];
        if (sx.empty() || sy.empty()) {
            note(out.left, "a tile(y) x stride + tile(x) index whose divisions by 16 aren't all found");
            continue;
        }
        for (const std::string& v : f.divisions) {
            const Ins* src = defs.of(v);
            if (!src || src->type != (divisions[v].d.isFloat ? "float" : "i32")) f.ok = false;
        }
        if (!f.ok) {
            note(out.left, "a tile division of a type other than i32 or float");
            continue;
        }
        found.push_back(std::move(f));
    }
    // A lookup is rewritten whole and only when its tile values feed nothing but tile indexes: a value that also
    // feeds anything else (or a lookup left) leaves every lookup it is on the way of.
    for (bool again = true; again;) {
        again = false;
        std::set<std::string> path, rows, idx;
        for (const Found& f : found)
            if (f.ok) path.insert(f.path.begin(), f.path.end()), rows.insert(f.row), idx.insert(f.index);
        for (Found& f : found) {
            if (!f.ok) continue;
            bool clean = true;
            for (const std::string& v : f.path)
                for (const std::string& u : users[v]) clean = clean && (path.count(u) || rows.count(u) || idx.count(u));
            for (const std::string& u : users[f.row]) clean = clean && idx.count(u);
            for (const Found& o : found)  // (sharing a value with a lookup left)
                if (!o.ok)
                    for (const std::string& v : o.path) clean = clean && !f.path.count(v);
            if (!clean) {
                f.ok = false;
                again = true;
                note(out.left, "a tile value that also feeds something other than a tile index");
            }
        }
    }
    std::map<std::string, int> at;  // a division's value -> its place in out.divisions
    std::set<std::string> onLookup;
    for (const Found& f : found) {
        onLookup.insert(f.divisions.begin(), f.divisions.end());
        if (!f.ok) continue;
        TileLookup l;
        for (const std::string& v : f.divisions) {
            if (!at.count(v)) {
                at[v] = static_cast<int>(out.divisions.size());
                out.divisions.push_back(divisions[v].d);
            }
            l.divisions.push_back(at[v]);
        }
        out.lookups.push_back(std::move(l));
    }
    for (const auto& [v, c] : divisions)
        if (!onLookup.count(v) && !at.count(v))
            note(out.stray, c.mixed ? "a division by 16 of x and y mixed"
                                    : "a pixel coordinate / 16 not on its way into a tile(y) x stride + tile(x) index");
    return out;
}

// ---- the compute side: a tile list's writer ----
namespace {

struct Meta {
    std::map<int, std::vector<std::string>> nodes;  // !N -> its operands
    std::map<std::string, std::string> named;       // !dx.resources -> "!4"
    explicit Meta(const std::vector<std::string>& lines) {
        for (const std::string& l : lines) {
            if (l.size() < 3 || l[0] != '!') continue;
            const size_t eq = l.find(" = ");
            if (eq == std::string::npos) continue;
            const std::string name = l.substr(0, eq);
            std::string rhs = l.substr(eq + 3);
            if (starts(rhs, "distinct ")) rhs = rhs.substr(9);
            if (!starts(rhs, "!{") || rhs.back() != '}') continue;
            std::vector<std::string> ops = split_top(rhs.substr(2, rhs.size() - 3));
            if (std::isdigit(static_cast<unsigned char>(name[1]))) {
                nodes[std::atoi(name.c_str() + 1)] = std::move(ops);
            } else if (!ops.empty()) {
                named[name] = ops[0];
            }
        }
    }
    const std::vector<std::string>* node(const std::string& ref) const {
        if (ref.size() < 2 || ref[0] != '!' || !std::isdigit(static_cast<unsigned char>(ref[1]))) return nullptr;
        const auto it = nodes.find(std::atoi(ref.c_str() + 1));
        return it == nodes.end() ? nullptr : &it->second;
    }
};
long long op_int(const std::string& o) {
    return int_literal(last_word(o)).value_or(-1);
}

}  // namespace

TileWriter tile_writer(const std::string& ir) {
    TileWriter w;
    auto fail = [&w](const char* why) {
        w = TileWriter{};
        w.why = why;
        return w;
    };
    std::vector<std::string> lines;
    for (size_t at = 0; at < ir.size();) {
        const size_t nl = ir.find('\n', at);
        lines.push_back(ir.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
        if (nl == std::string::npos) break;
        at = nl + 1;
    }
    size_t begin = 0, end = 0;
    for (size_t i = 0; i < lines.size(); ++i)
        if (starts(lines[i], "define ") && !lines[i].empty() && lines[i].back() == '{') {
            begin = i + 1;
            for (end = begin; end < lines.size() && lines[end] != "}"; ++end) {
            }
            break;
        }
    if (!end) return fail("no entry function");
    if (ir.find("!{!\"cs\", i32 6") == std::string::npos) return fail("not a compute shader");
    const Meta meta(lines);
    // numthreads: the entry's properties, tag 4
    if (const auto ep = meta.named.find("!dx.entryPoints"); ep != meta.named.end())
        if (const auto* e = meta.node(ep->second); e && e->size() >= 5)
            if (const auto* props = meta.node((*e)[4]))
                for (size_t k = 0; k + 1 < props->size(); k += 2)
                    if (op_int((*props)[k]) == 4)
                        if (const auto* t = meta.node((*props)[k + 1]); t && t->size() == 3)
                            for (int c = 0; c < 3; ++c) w.threads[c] = static_cast<uint32_t>(op_int((*t)[c]));
    const auto resources = meta.named.find("!dx.resources");
    const auto* lists = resources == meta.named.end() ? nullptr : meta.node(resources->second);
    if (!lists || lists->size() != 4) return fail("no resources");
    // A range of class `cls` (1 UAV, 2 CBV) by id: its operands.
    auto range = [&](int cls, long long id) -> const std::vector<std::string>* {
        const auto* list = meta.node((*lists)[static_cast<size_t>(cls)]);
        for (const std::string& r : list ? *list : std::vector<std::string>{})
            if (const auto* t = meta.node(r); t && t->size() >= 7 && op_int((*t)[0]) == id) return t;
        return nullptr;
    };
    const Defs defs(lines, begin, end);
    auto handle = [&](const std::string& v, long long& cls, long long& id) {
        const Ins* h = defs.of(v);
        if (!h || h->fn != "dx.op.createHandle" || h->args.size() != 5 || !literal(h->args[3])) return false;
        cls = int_literal(h->args[1]).value_or(-1);
        id = int_literal(h->args[2]).value_or(-1);
        return true;
    };
    auto group = [&](const std::string& v) {  // groupId component, or -1
        const Ins* g = defs.of(v);
        return g && g->fn == "dx.op.groupId.i32" && g->args.size() == 2 ? int_literal(g->args[1]).value_or(-1) : -1;
    };
    // The stride: a constant-buffer value (uint, or a float made uint by fptoui).
    auto stride = [&](const std::string& v, TileWriter& s) {
        const Ins* in = defs.of(v);
        bool asFloat = false;
        if (in && in->op == "fptoui" && in->args.size() == 1) {
            asFloat = true;
            in = defs.of(in->args[0]);
        }
        if (!in || in->op != "extractvalue" || in->args.size() != 2) return false;
        const Ins* load = defs.of(in->args[0]);
        const char* want = asFloat ? "dx.op.cbufferLoadLegacy.f32" : "dx.op.cbufferLoadLegacy.i32";
        if (!load || load->fn != want || load->args.size() != 3 || !literal(load->args[2])) return false;
        long long cls = -1, id = -1;
        if (!handle(load->args[1], cls, id) || cls != 2) return false;
        const auto* cb = range(2, id);
        if (!cb) return false;
        s.cbSpace = static_cast<uint32_t>(op_int((*cb)[3]));
        s.cbReg = static_cast<uint32_t>(op_int((*cb)[4]));
        s.row = static_cast<uint32_t>(int_literal(load->args[2]).value_or(0));
        s.comp = static_cast<uint32_t>(int_literal(in->args[1]).value_or(0));
        s.strideFloat = asFloat;
        return true;
    };
    int stores = 0;
    for (size_t i = begin; i < end; ++i) {
        const std::string t = trim(lines[i]);
        if (!starts(t, "call void @dx.op.rawBufferStore.") && !starts(t, "call void @dx.op.bufferStore.")) continue;
        const Ins in = parse(t);
        ++stores;
        long long cls = -1, id = -1;
        if (in.args.size() < 4 || !handle(in.args[1], cls, id) || cls != 1)
            return fail("a store through a handle not fixed");
        const auto* uav = range(1, id);
        if (!uav || uav->size() < 11) return fail("a store's UAV range not found");
        const long long shape = op_int((*uav)[6]);
        bool raw = shape == 11;
        if (shape == 12) {  // (a structured buffer: 4-byte words only)
            const auto* tags = meta.node((*uav)[10]);
            if (!tags || tags->size() < 2 || op_int((*tags)[0]) != 1 || op_int((*tags)[1]) != 4)
                return fail("a structured buffer of other than 4-byte words");
        } else if (!raw) {
            return fail("a store into a typed buffer");
        }
        if (!raw && int_literal(in.args[3]).value_or(-1) != 0) return fail("a store at an element offset");
        // index = ((stride x gid.y + gid.x) << shift) [+ a word below 2^shift]
        std::string ix = in.args[2];
        TileWriter s;
        const Ins* top = defs.of(ix);
        if (top && top->op == "add" && top->args.size() == 2)
            for (int k = 0; k < 2; ++k)
                if (const Ins* a = defs.of(top->args[k]); a && a->op == "shl") {
                    ix = top->args[k];
                    break;
                }
        const Ins* shl = defs.of(ix);
        if (!shl || shl->op != "shl" || shl->args.size() != 2 || !int_literal(shl->args[1]))
            return fail("a store whose index isn't a tile's first word (<< a literal)");
        s.shift = static_cast<uint32_t>(*int_literal(shl->args[1]));
        const Ins* sum = defs.of(shl->args[0]);
        bool ok = false;
        if (sum && sum->op == "add" && sum->args.size() == 2)
            for (int k = 0; k < 2 && !ok; ++k) {
                if (group(sum->args[1 - k]) != 0) continue;
                const Ins* mul = defs.of(sum->args[k]);
                if (!mul || mul->op != "mul" || mul->args.size() != 2) continue;
                for (int m = 0; m < 2 && !ok; ++m) ok = group(mul->args[1 - m]) == 1 && stride(mul->args[m], s);
            }
        if (!ok) return fail("a store whose index isn't stride x groupId.y + groupId.x");
        if (s.shift < 1 || s.shift > 8) return fail("a tile of more than 256 words");
        if (w.found &&
            (s.cbSpace != w.cbSpace || s.cbReg != w.cbReg || s.row != w.row || s.comp != w.comp || s.shift != w.shift))
            return fail("stores with different strides or tile sizes");
        const TileWriterUav u{static_cast<uint32_t>(op_int((*uav)[3])), static_cast<uint32_t>(op_int((*uav)[4])), raw};
        s.uavs = w.uavs;
        if (std::none_of(s.uavs.begin(), s.uavs.end(),
                         [&](const TileWriterUav& o) { return o.space == u.space && o.reg == u.reg; }))
            s.uavs.push_back(u);
        std::memcpy(s.threads, w.threads, sizeof(s.threads));
        s.found = true;
        w = s;
    }
    if (!stores) w.why = "no UAV store";
    return w;
}

}  // namespace simqvfr::dxil
