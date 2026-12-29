// The sky's shared ray grid in DXIL (dxil_sky.h): a value graph over DXC's disassembly. Sums of products of constant
// rows are read back to which row and component each term takes (an eye's own where a branch or select on
// SV_InstanceID & 1 picks between two rows), the grid's ray to origin + id.x dx + id.y dy, the vertex shader's clip
// to its projection and view rows per eye, and its screen-UV output to clip / w x (0.5, -0.5) + 0.5.
#include "engine/dxil_sky.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <tuple>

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
std::optional<long long> int_literal(const std::string& v) {
    if (v.empty() || v[0] == '%') return std::nullopt;
    char* end = nullptr;
    const long long n = std::strtoll(v.c_str(), &end, 10);
    if (!end || *end) return std::nullopt;
    return n;
}
std::optional<double> float_literal(const std::string& v) {
    if (v.empty() || v[0] == '%') return std::nullopt;
    if (starts(v, "0x") && v.size() == 18) {  // (a float DXC can't print exactly, as a double's bits)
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

// One instruction: its operation, the called function and its operands (last words); a phi's values and blocks.
struct Ins {
    std::string op, fn;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> incoming;  // phi: (value, block)
    std::string full;                                           // the right-hand side (handles' bindings, predicates)
};
Ins parse(const std::string& rhsIn) {
    Ins in;
    std::string rhs = trim(rhsIn.substr(0, rhsIn.find(';')));
    in.full = rhs;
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
    if (in.op == "phi") {  // phi T [ v, %label ], ...
        for (size_t at = rest.find('['); at != std::string::npos; at = rest.find('[', at + 1)) {
            const size_t close = rest.find(']', at);
            if (close == std::string::npos) break;
            const auto two = split_top(rest.substr(at + 1, close - at - 1));
            if (two.size() == 2) in.incoming.push_back({two[0], two[1]});
        }
        return in;
    }
    if (in.op == "icmp" || in.op == "fcmp") {  // icmp pred T a, b
        const size_t ty = rest.find(' ');
        rest = ty == std::string::npos ? std::string() : rest.substr(ty + 1);
    }
    if (const size_t to = rest.find(" to "); to != std::string::npos) {  // a cast: op T v to T2
        in.args.push_back(last_word(rest.substr(0, to)));
        return in;
    }
    for (const std::string& a : split_top(rest)) in.args.push_back(last_word(a));
    return in;
}

// A signature element: its id, semantic name and kind, register row and first column.
struct Element {
    int id = -1, kind = 0, row = -1, col = -1;
    std::string name;
};

// The module: each value's instruction, each block's conditional branch, the numbered metadata's operands.
struct Ir {
    std::map<std::string, Ins> defs;
    std::map<std::string, std::tuple<std::string, std::string, std::string>> branchOf;  // block -> (cond, yes, no)
    std::map<std::string, std::vector<std::string>> meta;                               // "!5" -> operands
    std::vector<std::string> body;                                                      // main's lines
    explicit Ir(const std::string& text) {
        std::string block = "%0";
        bool inMain = false;
        size_t from = 0;
        while (from < text.size()) {
            size_t to = text.find('\n', from);
            if (to == std::string::npos) to = text.size();
            const std::string l = trim(text.substr(from, to - from));
            from = to + 1;
            if (starts(l, "define void @main(")) {
                inMain = true;
                continue;
            }
            if (inMain && l == "}") inMain = false;
            if (l.size() > 1 && l[0] == '!') {
                const size_t eq = l.find(" = ");
                const size_t open = eq == std::string::npos ? eq : l.find("!{", eq);
                if (open != std::string::npos && l.back() == '}')
                    meta[l.substr(0, eq)] = split_top(l.substr(open + 2, l.size() - open - 3));
                continue;
            }
            if (!inMain) continue;
            body.push_back(l);
            if (starts(l, "; <label>:")) {
                block = "%" + l.substr(10, l.find_first_of(" \t", 10) - 10);
                continue;
            }
            if (starts(l, "br i1 ")) {
                const auto a = split_top(l.substr(3));
                if (a.size() >= 3) branchOf[block] = {last_word(a[0]), last_word(a[1]), last_word(a[2])};
                continue;
            }
            if (l.size() < 2 || l[0] != '%') continue;
            const size_t eq = l.find(" = ");
            if (eq != std::string::npos) defs[l.substr(0, eq)] = parse(l.substr(eq + 3));
        }
    }
    const Ins* of(const std::string& v) const {
        const auto it = defs.find(v);
        return it == defs.end() ? nullptr : &it->second;
    }
    const std::vector<std::string>* node(const std::string& ref) const {
        const auto it = meta.find(trim(ref));
        return it == meta.end() ? nullptr : &it->second;
    }
    // The entry point's signature list `which` (0 inputs, 1 outputs).
    std::vector<Element> signature(int which) const {
        std::vector<Element> out;
        const auto eps = node("!dx.entryPoints");
        const auto entry = eps && eps->size() == 1 ? node((*eps)[0]) : nullptr;
        const auto sigs = entry && entry->size() == 5 ? node((*entry)[2]) : nullptr;
        const auto list = sigs && sigs->size() == 3 ? node((*sigs)[which]) : nullptr;
        if (!list) return out;
        for (const std::string& r : *list) {
            const auto e = node(r);
            if (!e || e->size() < 10) continue;
            Element el;
            el.id = static_cast<int>(int_literal(last_word((*e)[0])).value_or(-1));
            const std::string& n = (*e)[1];
            el.name = n.size() > 3 ? n.substr(2, n.size() - 3) : std::string();
            el.kind = static_cast<int>(int_literal(last_word((*e)[3])).value_or(0));
            el.row = static_cast<int>(int_literal(last_word((*e)[8])).value_or(-1));
            el.col = static_cast<int>(int_literal(last_word((*e)[9])).value_or(-1));
            out.push_back(el);
        }
        return out;
    }
    // A constant buffer handle's binding (space, register).
    bool cb_binding(const std::string& handle, uint32_t& space, uint32_t& reg) const {
        const Ins* h = of(handle);
        for (int hops = 0; h && h->fn == "dx.op.annotateHandle" && h->args.size() >= 2 && hops < 4; ++hops)
            h = of(h->args[1]);
        if (!h) return false;
        if (h->fn == "dx.op.createHandleFromBinding") {
            const size_t open = h->full.find("ResBind {"), close = h->full.find('}', open);
            if (open == std::string::npos || close == std::string::npos) return false;
            const auto f = split_top(h->full.substr(open + 9, close - open - 9));
            if (f.size() != 4 || int_literal(last_word(f[3])).value_or(-1) != 2) return false;
            space = static_cast<uint32_t>(int_literal(last_word(f[2])).value_or(0));
            reg = static_cast<uint32_t>(int_literal(last_word(f[0])).value_or(0));
            return true;
        }
        if (h->fn != "dx.op.createHandle" || h->args.size() < 4 || int_literal(h->args[1]).value_or(-1) != 2)
            return false;
        const long long range = int_literal(h->args[2]).value_or(-1);
        const auto res = node("!dx.resources");
        const auto lists = res && res->size() == 1 ? node((*res)[0]) : nullptr;
        const auto cbs = lists && lists->size() == 4 ? node((*lists)[2]) : nullptr;
        if (!cbs) return false;
        for (const std::string& r : *cbs) {
            const auto t = node(r);
            if (!t || t->size() < 5 || int_literal(last_word((*t)[0])).value_or(-2) != range) continue;
            space = static_cast<uint32_t>(int_literal(last_word((*t)[3])).value_or(0));
            reg = static_cast<uint32_t>(int_literal(h->args[3]).value_or(int_literal(last_word((*t)[4])).value_or(0)));
            return true;
        }
        return false;
    }
};

// A constant: register space, register, row and component, for each eye (the same for both when not per eye).
struct Cb {
    uint32_t space = 0, reg = 0;
    int row[2] = {-1, -1}, comp[2] = {-1, -1};
    bool perEye = false;
};
std::optional<Cb> plain_cb(const Ir& ir, const std::string& v) {
    const Ins* e = ir.of(v);
    if (!e || e->op != "extractvalue" || e->args.size() != 2) return std::nullopt;
    const Ins* ld = ir.of(e->args[0]);
    if (!ld || ld->fn != "dx.op.cbufferLoadLegacy.f32" || ld->args.size() != 3) return std::nullopt;
    Cb c;
    if (!ir.cb_binding(ld->args[1], c.space, c.reg)) return std::nullopt;
    c.row[0] = c.row[1] = static_cast<int>(int_literal(ld->args[2]).value_or(-1));
    c.comp[0] = c.comp[1] = static_cast<int>(int_literal(e->args[1]).value_or(-1));
    if (c.row[0] < 0 || c.comp[0] < 0) return std::nullopt;
    return c;
}

// Which eye a condition is true for: 1 the right (SV_InstanceID & 1 is 1), 0 the left, -1 not an eye test.
int right_when_true(const Ir& ir, const std::string& cond, int instId) {
    const Ins* c = ir.of(cond);
    if (!c || c->op != "icmp" || c->args.size() != 2) return -1;
    const bool eq = starts(c->full, "icmp eq "), ne = starts(c->full, "icmp ne ");
    if (!eq && !ne) return -1;
    std::string v = c->args[0], k = c->args[1];
    if (v.empty() || v[0] != '%') std::swap(v, k);
    const auto kv = int_literal(k);
    const Ins* a = ir.of(v);
    if (!kv || (*kv != 0 && *kv != 1) || !a || a->op != "and" || a->args.size() != 2) return -1;
    std::string x = a->args[0], one = a->args[1];
    if (x.empty() || x[0] != '%') std::swap(x, one);
    const Ins* load = ir.of(x);
    if (one != "1" || !load || load->fn != "dx.op.loadInput.i32" || load->args.size() < 2 ||
        int_literal(load->args[1]).value_or(-1) != instId)
        return -1;
    return (eq ? *kv == 1 : *kv == 0) ? 1 : 0;
}

// A constant read per eye: a plain one, or a phi (of the two arms of an eye branch) or a select of two.
std::optional<Cb> eye_cb(const Ir& ir, const std::string& v, int instId) {
    if (auto c = plain_cb(ir, v)) return c;
    const Ins* in = ir.of(v);
    if (!in || instId < 0) return std::nullopt;
    std::string val[2];  // [eye]
    if (in->op == "select" && in->args.size() == 3) {
        const int r = right_when_true(ir, in->args[0], instId);
        if (r < 0) return std::nullopt;
        val[r] = in->args[1], val[1 - r] = in->args[2];
    } else if (in->op == "phi" && in->incoming.size() == 2) {
        bool found = false;
        for (const auto& [block, br] : ir.branchOf) {
            const auto& [cond, yes, no] = br;
            const int arm = yes == in->incoming[0].second && no == in->incoming[1].second   ? 0
                            : yes == in->incoming[1].second && no == in->incoming[0].second ? 1
                                                                                            : -1;
            const int r = arm < 0 ? -1 : right_when_true(ir, cond, instId);
            if (r < 0) continue;
            val[r] = in->incoming[arm].first, val[1 - r] = in->incoming[1 - arm].first;
            found = true;
            break;
        }
        if (!found) return std::nullopt;
    } else {
        return std::nullopt;
    }
    const auto a = plain_cb(ir, val[0]), b = plain_cb(ir, val[1]);
    if (!a || !b || a->space != b->space || a->reg != b->reg) return std::nullopt;
    Cb c = *a;
    c.row[1] = b->row[0], c.comp[1] = b->comp[0];
    c.perEye = true;
    return c;
}

// A sum of products: each term a constant times a factor (a value; empty: 1). Literal zero products are left out.
struct Term {
    Cb cb;
    std::string factor;
};
bool zero(const std::string& v) {
    const auto f = float_literal(v);
    return f && *f == 0.0;
}
bool linear(const Ir& ir, const std::string& v, int instId, std::vector<Term>& out, int depth = 0) {
    if (depth > 64) return false;
    if (auto c = eye_cb(ir, v, instId)) return out.push_back({*c, ""}), true;
    const Ins* in = ir.of(v);
    if (!in) return false;
    auto product = [&](const std::string& a, const std::string& b) {
        if (zero(a) || zero(b)) return true;
        if (auto c = eye_cb(ir, a, instId)) return out.push_back({*c, b}), true;
        if (auto c = eye_cb(ir, b, instId)) return out.push_back({*c, a}), true;
        return false;
    };
    if (in->op == "fadd" && in->args.size() == 2)
        return linear(ir, in->args[0], instId, out, depth + 1) && linear(ir, in->args[1], instId, out, depth + 1);
    if (in->op == "fmul" && in->args.size() == 2) return product(in->args[0], in->args[1]);
    if (in->fn == "dx.op.tertiary.f32" && in->args.size() == 4 && int_literal(in->args[0]).value_or(-1) == 46)
        return product(in->args[1], in->args[2]) &&
               (zero(in->args[3]) || linear(ir, in->args[3], instId, out, depth + 1));
    // Dot2, Dot3, Dot4 (54-56): a sum of the products of their halves
    const long long op = in->fn == "dx.op.dot2.f32" || in->fn == "dx.op.dot3.f32" || in->fn == "dx.op.dot4.f32"
                             ? int_literal(in->args.empty() ? std::string() : in->args[0]).value_or(-1)
                             : -1;
    if (op >= 54 && op <= 56 && in->args.size() == static_cast<size_t>(1 + 2 * (op - 52))) {
        const size_t n = static_cast<size_t>(op - 52);
        for (size_t i = 0; i < n; ++i)
            if (!product(in->args[1 + i], in->args[1 + n + i])) return false;
        return true;
    }
    return false;
}

}  // namespace

RayGridShape ray_grid_shape(const std::string& text) {
    RayGridShape out;
    const Ir ir(text);
    std::string id[2];
    for (const auto& [v, in] : ir.defs)
        if (in.fn == "dx.op.threadId.i32" && in.args.size() == 2) {
            const long long a = int_literal(in.args[1]).value_or(-1);
            if (a == 0 || a == 1) id[a] = v;
        }
    if (id[0].empty() || id[1].empty()) return out.why = "no thread id x and y", out;
    std::string fid[2];  // (the ids as floats)
    for (const auto& [v, in] : ir.defs)
        if (in.op == "uitofp" && in.args.size() == 1)
            for (int a = 0; a < 2; ++a)
                if (in.args[0] == id[a]) fid[a] = v;
    if (fid[0].empty() || fid[1].empty()) return out.why = "the thread ids aren't made floats", out;
    // Each component's ray: origin.c + id.x dx.c + id.y dy.c, three terms of one buffer, each row's component c.
    std::string ray[3];
    int rows[3] = {-1, -1, -1};
    uint32_t space = 0, reg = 0;
    for (const auto& [v, in] : ir.defs) {
        if (in.op != "fadd" && in.fn != "dx.op.tertiary.f32") continue;
        std::vector<Term> t;
        if (!linear(ir, v, -1, t) || t.size() != 3) continue;
        int r[3] = {-1, -1, -1}, comp = -1;
        bool ok = true;
        for (const Term& term : t) {
            const int k = term.factor.empty() ? 0 : term.factor == fid[0] ? 1 : term.factor == fid[1] ? 2 : -1;
            if (k < 0 || r[k] >= 0 || (comp >= 0 && term.cb.comp[0] != comp) || term.cb.space != t[0].cb.space ||
                term.cb.reg != t[0].cb.reg) {
                ok = false;
                break;
            }
            r[k] = term.cb.row[0], comp = term.cb.comp[0];
        }
        if (!ok || comp < 0 || comp > 2 || r[0] == r[1] || r[1] == r[2] || r[0] == r[2]) continue;
        if (rows[0] >= 0 &&
            (rows[0] != r[0] || rows[1] != r[1] || rows[2] != r[2] || space != t[0].cb.space || reg != t[0].cb.reg))
            continue;
        rows[0] = r[0], rows[1] = r[1], rows[2] = r[2];
        space = t[0].cb.space, reg = t[0].cb.reg;
        ray[comp] = v;
    }
    if (ray[0].empty() || ray[1].empty() || ray[2].empty())
        return out.why = "no ray origin + id.x dx + id.y dy in x, y and z of one buffer's rows", out;
    // Normalized: a dot of the ray with itself (the ray, or a phi that takes it, in each place) under a rsqrt.
    auto is_ray = [&](const std::string& v, int c) {
        if (v == ray[c]) return true;
        const Ins* p = ir.of(v);
        if (!p || p->op != "phi") return false;
        for (const auto& [val, block] : p->incoming)
            if (val == ray[c]) return true;
        return false;
    };
    bool normalized = false;
    for (const auto& [v, in] : ir.defs) {
        if (in.fn != "dx.op.dot3.f32" || in.args.size() != 7) continue;
        bool ok = true;
        for (int c = 0; c < 3; ++c) ok = ok && is_ray(in.args[1 + c], c) && in.args[1 + c] == in.args[4 + c];
        if (!ok) continue;
        for (const auto& [u, use] : ir.defs)
            normalized = normalized || (use.fn == "dx.op.unary.f32" && use.args.size() == 2 &&
                                        int_literal(use.args[0]).value_or(-1) == 25 && use.args[1] == v);
    }
    if (!normalized) return out.why = "the ray isn't normalized (no dot with itself under a rsqrt)", out;
    // A branch around it: a phi takes the ray from one block, its branch's condition a constant compared with 0.
    for (const auto& [v, in] : ir.defs) {
        if (in.op != "phi" || out.switched) continue;
        for (const auto& [val, block] : in.incoming) {
            if (val != ray[0]) continue;
            for (const auto& [b, br] : ir.branchOf) {
                const auto& [cond, yes, no] = br;
                if (yes != block && no != block) continue;
                const Ins* c = ir.of(cond);
                if (!c || c->op != "fcmp" || c->args.size() != 2) continue;
                const bool une = starts(c->full, "fcmp fast une ") || starts(c->full, "fcmp une ") ||
                                 c->full.find(" une ") != std::string::npos,
                           oeq = c->full.find(" oeq ") != std::string::npos;
                int k = zero(c->args[1]) ? 0 : zero(c->args[0]) ? 1 : -1;
                const auto cb = k < 0 ? std::nullopt : plain_cb(ir, c->args[k]);
                if (!cb || (!une && !oeq)) continue;
                // (une: true where the constant isn't 0; the ray on the arm `block`)
                const bool rayOnTrue = yes == block;
                out.rayWhenZero = une ? !rayOnTrue : rayOnTrue;
                out.switched = true;
                out.switchRow = cb->row[0], out.switchComp = cb->comp[0];
            }
        }
    }
    out.found = true;
    out.cbSpace = space, out.cbReg = reg;
    out.originRow = rows[0], out.dxRow = rows[1], out.dyRow = rows[2];
    return out;
}

namespace {

// The value v stored as k (num / w) + 0.5: the fdiv's value and k (0 when it isn't of that form).
std::string uv_of(const Ir& ir, const std::string& v, double& k) {
    k = 0;
    const Ins* in = ir.of(v);
    if (!in) return {};
    std::string scaled;
    double sign = 1;
    if (in->op == "fadd" && in->args.size() == 2) {
        for (int s = 0; s < 2 && scaled.empty(); ++s)
            if (float_literal(in->args[s]).value_or(0) == 0.5) scaled = in->args[1 - s];
    } else if (in->op == "fsub" && in->args.size() == 2 && float_literal(in->args[0]).value_or(0) == 0.5) {
        scaled = in->args[1];
        sign = -1;
    } else if (in->fn == "dx.op.tertiary.f32" && in->args.size() == 4 && int_literal(in->args[0]).value_or(-1) == 46 &&
               float_literal(in->args[3]).value_or(0) == 0.5) {
        for (int s = 1; s <= 2; ++s)
            if (const auto f = float_literal(in->args[s])) {
                k = *f;
                return in->args[3 - s];
            }
        return {};
    }
    const Ins* m = scaled.empty() ? nullptr : ir.of(scaled);
    if (!m || m->op != "fmul" || m->args.size() != 2) return {};
    for (int s = 0; s < 2; ++s)
        if (const auto f = float_literal(m->args[s])) {
            k = sign * *f;
            return m->args[1 - s];
        }
    return {};
}

}  // namespace

EyeUvShape eye_uv_shape(const std::string& text) {
    EyeUvShape out;
    const Ir ir(text);
    const auto outs = ir.signature(1), ins = ir.signature(0);
    int posId = -1, instId = -1, posIn = -1;
    for (const Element& e : outs)
        if (e.kind == 3) posId = e.id;
    for (const Element& e : ins) {
        if (e.kind == 2) instId = e.id;
        if (e.kind == 0 && e.name == "POSITION") posIn = e.id;
    }
    if (posId < 0) return out.why = "no SV_Position output", out;
    if (instId < 0) return out.why = "no SV_InstanceID input (not a stereo vertex shader)", out;
    if (posIn < 0) return out.why = "no POSITION input", out;
    // The values stored: (element, component) -> value; one store each.
    std::map<std::pair<int, int>, std::string> stored;
    std::set<std::pair<int, int>> twice;
    for (const std::string& l : ir.body) {
        if (!starts(l, "call void @dx.op.storeOutput.f32(")) continue;
        const Ins in = parse(l);
        if (in.args.size() != 5) continue;
        const std::pair<int, int> at{static_cast<int>(int_literal(in.args[1]).value_or(-1)),
                                     static_cast<int>(int_literal(in.args[3]).value_or(-1))};
        if (stored.count(at)) twice.insert(at);
        stored[at] = in.args[4];
    }
    const int posComp[3] = {0, 1, 3};
    std::string clip[3];
    for (int c = 0; c < 3; ++c) {
        const std::pair<int, int> at{posId, posComp[c]};
        if (!stored.count(at) || twice.count(at))
            return out.why = "SV_Position's x, y and w aren't stored once each", out;
        clip[c] = stored[at];
    }
    auto divides = [&](const std::string& v, const std::string& num) {
        const Ins* d = ir.of(v);
        return d && d->op == "fdiv" && d->args.size() == 2 && d->args[0] == num && d->args[1] == clip[2];
    };
    bool uv = false;
    for (const Element& e : outs) {
        if (e.id == posId || e.kind != 0 || uv) continue;
        for (int cx = 0; cx < 4 && !uv; ++cx)
            for (int cy = 0; cy < 4 && !uv; ++cy) {
                if (cx == cy || !stored.count({e.id, cx}) || !stored.count({e.id, cy})) continue;
                double kx = 0, ky = 0;
                const std::string dx = uv_of(ir, stored[{e.id, cx}], kx), dy = uv_of(ir, stored[{e.id, cy}], ky);
                if (dx.empty() || dy.empty() || !divides(dx, clip[0]) || !divides(dy, clip[1])) continue;
                if (kx != 0.5 || ky != -0.5) {
                    out.why = "a screen UV of another convention (x " + std::to_string(kx) + ", y " +
                              std::to_string(ky) + "; 0.5 and -0.5 read)";
                    continue;
                }
                uv = true;
                out.name = e.name, out.row = e.row, out.col = e.col, out.compX = cx, out.compY = cy;
            }
    }
    if (!uv) {
        if (out.why.empty()) out.why = "no output is the eye's screen UV of SV_Position (clip / w x 0.5 + 0.5)";
        return out;
    }
    // The clip: the sum over k of projection component k times view value v_k; v_k a row's x, y, z times the
    // position's own components.
    auto view_of = [&](const std::string& v, int (&row)[2], std::string& why) {
        std::vector<Term> t;
        if (!linear(ir, v, instId, t) || t.empty())
            return why = "a view value isn't a sum of rows times the position", false;
        row[0] = t[0].cb.row[0], row[1] = t[0].cb.row[1];
        for (const Term& term : t) {
            const Ins* p = ir.of(term.factor);
            const bool position = p && p->fn == "dx.op.loadInput.f32" && p->args.size() == 5 &&
                                  int_literal(p->args[1]).value_or(-1) == posIn &&
                                  int_literal(p->args[3]).value_or(-1) == term.cb.comp[0] &&
                                  term.cb.comp[0] == term.cb.comp[1];
            if (!position) return why = "a view value's term isn't a position component times a row's", false;
            if (term.cb.row[0] != row[0] || term.cb.row[1] != row[1] || term.cb.space != t[0].cb.space ||
                term.cb.reg != t[0].cb.reg)
                return why = "a view value reads more than one row an eye", false;
        }
        return true;
    };
    int perEye = 0;
    bool bufferSet = false;
    for (int c = 0; c < 3; ++c) {
        std::vector<Term> t;
        if (!linear(ir, clip[c], instId, t) || t.empty())
            return out.why = std::string("SV_Position.") + "xyw"[c] + " isn't a sum of rows times view values", out;
        int prow[2] = {t[0].cb.row[0], t[0].cb.row[1]};
        for (const Term& term : t) {
            if (term.cb.row[0] != prow[0] || term.cb.row[1] != prow[1] || term.cb.comp[0] != term.cb.comp[1])
                return out.why = "a clip component reads more than one projection row an eye", out;
            if (bufferSet && (term.cb.space != out.cbSpace || term.cb.reg != out.cbReg))
                return out.why = "the eyes' rows aren't in one constant buffer", out;
            out.cbSpace = term.cb.space, out.cbReg = term.cb.reg, bufferSet = true;
            const int k = term.cb.comp[0];
            int vr[2];
            std::string why;
            if (k < 0 || k > 3 || !view_of(term.factor, vr, why)) return out.why = why.empty() ? "bad comp" : why, out;
            for (int eye = 0; eye < 2; ++eye) {
                if (out.view[eye][k] >= 0 && out.view[eye][k] != vr[eye])
                    return out.why = "the projection's components meet other view rows in x, y and w", out;
                out.view[eye][k] = vr[eye];
            }
            perEye += term.cb.perEye ? 1 : 0;
        }
        out.proj[0][c] = prow[0], out.proj[1][c] = prow[1];
    }
    out.eyeOrder = perEye ? "from SV_InstanceID & 1" : "one projection for both eyes";
    out.found = true;
    return out;
}

EyeUvSamples eye_uv_samples(const std::vector<std::string>& lines, size_t begin, size_t end, int inputId, int compX,
                            int compY) {
    EyeUvSamples out;
    std::set<std::string> at[2];
    for (size_t i = begin; i < end && i < lines.size(); ++i) {
        const std::string t = trim(lines[i]);
        const size_t eq = t.find(" = ");
        if (t.empty() || t[0] != '%' || eq == std::string::npos) continue;
        const Ins in = parse(t.substr(eq + 3));
        if (in.fn != "dx.op.loadInput.f32" || in.args.size() != 5 || int_literal(in.args[1]).value_or(-1) != inputId)
            continue;
        const long long c = int_literal(in.args[3]).value_or(-1);
        if (c == compX) at[0].insert(t.substr(0, eq));
        if (c == compY) at[1].insert(t.substr(0, eq));
    }
    if (at[0].empty() || at[1].empty()) return out;
    for (size_t i = begin; i < end && i < lines.size(); ++i) {
        const std::string t = trim(lines[i]);
        const size_t eq = t.find(" = ");
        if (t.empty() || t[0] != '%' || eq == std::string::npos) continue;
        const Ins in = parse(t.substr(eq + 3));
        // Sample, SampleBias, SampleLevel, SampleGrad (60-63): coordinates at 3 and 4, a 2D texture's third undef.
        const long long op = in.op == "call" && !in.args.empty() ? int_literal(in.args[0]).value_or(-1) : -1;
        const bool sample = starts(in.fn, "dx.op.sample") && op >= 60 && op <= 63 && in.args.size() >= 7;
        if (sample && at[0].count(in.args[3]) && at[1].count(in.args[4]) && in.args[5] == "undef") {
            out.lines.push_back(i);
            continue;
        }
        for (const std::string& a : in.args) out.otherUses += at[0].count(a) || at[1].count(a) ? 1 : 0;
        for (const auto& [v, block] : in.incoming) out.otherUses += at[0].count(v) || at[1].count(v) ? 1 : 0;
    }
    return out;
}

EyeUvSamples eye_uv_reads(const std::string& psIr, const EyeUvShape& uv) {
    const Ir ir(psIr);
    for (const Element& e : ir.signature(0))
        if (e.name == uv.name && e.row == uv.row && e.col == uv.col)
            return eye_uv_samples(ir.body, 0, ir.body.size(), e.id, uv.compX, uv.compY);
    return {};
}

namespace {

// An integer or float constant: buffer, row, component (a cbufferLoadLegacy's extractvalue).
std::optional<Cb> any_cb(const Ir& ir, const std::string& v) {
    const Ins* e = ir.of(v);
    if (!e || e->op != "extractvalue" || e->args.size() != 2) return std::nullopt;
    const Ins* ld = ir.of(e->args[0]);
    if (!ld || (ld->fn != "dx.op.cbufferLoadLegacy.f32" && ld->fn != "dx.op.cbufferLoadLegacy.i32") ||
        ld->args.size() != 3)
        return std::nullopt;
    Cb c;
    if (!ir.cb_binding(ld->args[1], c.space, c.reg)) return std::nullopt;
    c.row[0] = c.row[1] = static_cast<int>(int_literal(ld->args[2]).value_or(-1));
    c.comp[0] = c.comp[1] = static_cast<int>(int_literal(e->args[1]).value_or(-1));
    if (c.row[0] < 0 || c.comp[0] < 0) return std::nullopt;
    return c;
}

// A sample's texture handle traced: createHandle(SRV, range, index); the index through an add of 0 and a bound select
// (index < N ? index : default) to a constant.
EyeUvSource source_of(const Ir& ir, const std::string& handle) {
    EyeUvSource out;
    const Ins* h = ir.of(handle);
    for (int hops = 0; h && h->fn == "dx.op.annotateHandle" && h->args.size() >= 2 && hops < 4; ++hops)
        h = ir.of(h->args[1]);
    if (!h || h->fn != "dx.op.createHandle" || h->args.size() < 4 || int_literal(h->args[1]).value_or(-1) != 0)
        return out;
    const long long range = int_literal(h->args[2]).value_or(-1);
    const auto res = ir.node("!dx.resources");
    const auto lists = res && res->size() == 1 ? ir.node((*res)[0]) : nullptr;
    const auto srvs = lists && lists->size() == 4 ? ir.node((*lists)[0]) : nullptr;
    long long count = 1;
    for (const std::string& r : srvs ? *srvs : std::vector<std::string>{}) {
        const auto t = ir.node(r);
        if (!t || t->size() < 6 || int_literal(last_word((*t)[0])).value_or(-2) != range) continue;
        out.srvSpace = static_cast<uint32_t>(int_literal(last_word((*t)[3])).value_or(0));
        out.srvReg = static_cast<uint32_t>(int_literal(last_word((*t)[4])).value_or(0));
        count = int_literal(last_word((*t)[5])).value_or(1);
        out.known = true;
    }
    if (!out.known) return out;
    if (const auto lit = int_literal(h->args[3])) {
        out.srvReg = static_cast<uint32_t>(*lit);
        return out;
    }
    out.bindless = count != 1;
    std::string v = h->args[3];
    for (int step = 0; step < 8; ++step) {
        if (const auto c = any_cb(ir, v)) {
            out.cbSpace = c->space, out.cbReg = c->reg, out.row = c->row[0], out.comp = c->comp[0];
            return out;
        }
        const Ins* in = ir.of(v);
        if (!in) break;
        if (in->op == "add" && in->args.size() == 2 && int_literal(in->args[1]).value_or(-1) == 0)
            v = in->args[0];
        else if (in->op == "select" && in->args.size() == 3)
            v = int_literal(in->args[1]) ? in->args[2] : in->args[1];
        else
            break;
    }
    out.known = false;
    return out;
}

}  // namespace

std::vector<EyeUvSource> eye_uv_sources(const std::string& psIr, const EyeUvShape& uv) {
    std::vector<EyeUvSource> out;
    const Ir ir(psIr);
    const EyeUvSamples at = eye_uv_reads(psIr, uv);
    for (const size_t i : at.lines) {
        const Ins in = parse(ir.body[i].substr(ir.body[i].find(" = ") + 3));
        out.push_back(in.args.size() > 1 ? source_of(ir, in.args[1]) : EyeUvSource{});
    }
    return out;
}

ScreenUvShape screen_uv_shape(const std::string& psIr) {
    ScreenUvShape out;
    const Ir ir(psIr);
    int posId = -1;
    for (const Element& e : ir.signature(0))
        if (e.kind == 3) posId = e.id;
    if (posId < 0) return out.why = "no SV_Position input", out;
    // (pos.a - row.a) / row.(a + 2), both axes of one row
    std::set<std::string> uvs;
    for (const auto& [v, in] : ir.defs) {
        if (in.op != "fdiv" || in.args.size() != 2) continue;
        const Ins* d = ir.of(in.args[0]);
        const auto size = any_cb(ir, in.args[1]);
        if (!d || d->op != "fsub" || d->args.size() != 2 || !size) continue;
        const auto off = any_cb(ir, d->args[1]);
        const Ins* p = ir.of(d->args[0]);
        if (!off || !p || p->fn != "dx.op.loadInput.f32" || int_literal(p->args[1]).value_or(-1) != posId) continue;
        const long long a = int_literal(p->args[3]).value_or(-1);
        if ((a != 0 && a != 1) || off->comp[0] != a || size->comp[0] != a + 2 || off->row[0] != size->row[0]) continue;
        if (out.offsetRow >= 0 && out.offsetRow != off->row[0]) continue;
        out.offsetRow = off->row[0], out.cbSpace = off->space, out.cbReg = off->reg;
        uvs.insert(v);
    }
    if (out.offsetRow < 0) return out.why = "no read at (SV_Position - c.xy) / c.zw", out;
    // (the size compared with another constant: c.z == row.k)
    for (const auto& [v, in] : ir.defs) {
        if (in.op != "fcmp" || in.args.size() != 2) continue;
        const auto a = any_cb(ir, in.args[0]), b = any_cb(ir, in.args[1]);
        if (!a || !b) continue;
        const Cb& other = a->row[0] == out.offsetRow && a->comp[0] == 2 ? *b : *a;
        if ((a->row[0] == out.offsetRow && a->comp[0] == 2) || (b->row[0] == out.offsetRow && b->comp[0] == 2)) {
            out.compareRow = other.row[0], out.compareComp = other.comp[0];
            break;
        }
    }
    // (samples whose coordinates are those values, or a select or phi taking them)
    std::set<std::string> reach = uvs;
    for (const auto& [v, in] : ir.defs) {
        if (in.op == "select" && in.args.size() == 3 && (reach.count(in.args[1]) || reach.count(in.args[2])))
            reach.insert(v);
        if (in.op == "phi")
            for (const auto& [val, block] : in.incoming)
                if (reach.count(val)) reach.insert(v);
    }
    for (const auto& [v, in] : ir.defs) {
        const long long op = in.op == "call" && !in.args.empty() ? int_literal(in.args[0]).value_or(-1) : -1;
        if (starts(in.fn, "dx.op.sample") && op >= 60 && op <= 66 && in.args.size() >= 5 && reach.count(in.args[3]))
            ++out.samples, out.sources.push_back(source_of(ir, in.args[1]));
    }
    out.found = true;
    return out;
}

}  // namespace simqvfr::dxil
