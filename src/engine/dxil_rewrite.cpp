// DXIL edits by signature semantics (dxil_rewrite.h). The IR is DXC's disassembly: LLVM 3.7 text with the signatures,
// resources and shader flags as metadata (DxilMetadataHelper.cpp's layouts). Our values are named %sq.* so the
// module's numbered values keep their numbers; the edits add lines and rewrite metadata nodes, nothing else.
#include "engine/dxil_rewrite.h"

#include <windows.h>
#include <ole2.h>  // (IUnknown, IStream, BSTR: WIN32_LEAN_AND_MEAN leaves them out)
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <iterator>
#include <optional>
#include <set>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <string>
#include <tuple>

#include "log.h"

using Microsoft::WRL::ComPtr;

namespace simqvfr::dxil {
namespace {

// ---- text helpers ----

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r");
    return s.substr(a, b - a + 1);
}

bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

// Splits at the commas outside brackets and strings: one metadata tuple's or one call's operands.
std::vector<std::string> split_top(const std::string& s) {
    std::vector<std::string> out;
    int depth = 0;
    bool quoted = false;
    size_t from = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"') quoted = !quoted;
        if (quoted) continue;
        if (c == '{' || c == '[' || c == '(' || c == '<')
            ++depth;
        else if (c == '}' || c == ']' || c == ')' || c == '>')
            --depth;
        else if (c == ',' && depth == 0) {
            out.push_back(trim(s.substr(from, i - from)));
            from = i + 1;
        }
    }
    if (!trim(s.substr(from)).empty()) out.push_back(trim(s.substr(from)));
    return out;
}

// "i32 12" -> 12; nullopt for a value that isn't a constant integer.
std::optional<long long> int_of(const std::string& op) {
    const size_t sp = op.find(' ');
    const std::string v = sp == std::string::npos ? op : op.substr(sp + 1);
    if (v.empty()) return std::nullopt;
    char* end = nullptr;
    const long long n = std::strtoll(v.c_str(), &end, 10);
    if (!end || *end != 0) return std::nullopt;
    return n;
}

// "float %483" -> "%483"
std::string value_of(const std::string& op) {
    const size_t sp = op.find(' ');
    return sp == std::string::npos ? op : op.substr(sp + 1);
}

int ref_of(const std::string& op) {  // "!14" -> 14, "null" -> -1, anything else -2
    if (op == "null") return -1;
    if (op.size() > 1 && op[0] == '!' && std::isdigit(static_cast<unsigned char>(op[1])))
        return std::atoi(op.c_str() + 1);
    return -2;
}

// ---- the module's metadata ----

struct Tuple {
    std::string prefix;  // "distinct " or ""
    std::vector<std::string> ops;
};

std::optional<Tuple> parse_tuple(const std::string& rhs) {
    Tuple t;
    std::string r = rhs;
    if (starts_with(r, "distinct ")) {
        t.prefix = "distinct ";
        r = r.substr(9);
    }
    if (!starts_with(r, "!{") || r.back() != '}') return std::nullopt;
    t.ops = split_top(r.substr(2, r.size() - 3));
    return t;
}

std::string print_tuple(const Tuple& t) {
    std::string s = t.prefix + "!{";
    for (size_t i = 0; i < t.ops.size(); ++i) s += (i ? ", " : "") + t.ops[i];
    return s + "}";
}

struct Element {
    int node = -1;
    int id = 0;
    std::string name;
    int comp = 0, kind = 0, interp = 0, rows = 0, cols = 0, row = -1, col = -1;
};

// DXIL semantic kinds (DxilConstants.h SemanticKind) and component types (ComponentType)
constexpr int kKindInstanceId = 2, kKindPosition = 3, kKindRenderTargetArrayIndex = 4, kKindViewportIndex = 5;
constexpr int kFlagRow = 6;  // dxil_rewrite.h: row 6.x the focus pass flag
constexpr const char* kViewSemantic = "SQVFR_VIEW";
constexpr int kCompU32 = 5;
constexpr int kInterpConstant = 1;
constexpr uint64_t kFlagViewportAndRtIndex = 0x200;  // DxilShaderFlags: SV_ViewportArrayIndex from a non-GS stage
constexpr uint64_t kFlagViewId = 0x200000;           // DxilShaderFlags: reads SV_ViewID (view instancing)
constexpr int kTagShaderFlags = 0;

struct Module {
    std::vector<std::string> lines;
    std::map<int, size_t> md;             // numbered node -> line
    std::map<std::string, size_t> named;  // "dx.entryPoints" -> line
    int nextMd = 0;
    std::vector<std::string> added;  // new metadata lines (appended at the end)

    bool load(const std::string& text) {
        size_t from = 0;
        while (from <= text.size()) {
            size_t to = text.find('\n', from);
            if (to == std::string::npos) to = text.size();
            std::string line = text.substr(from, to - from);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
            from = to + 1;
        }
        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string& l = lines[i];
            if (l.size() < 2 || l[0] != '!') continue;
            const size_t eq = l.find(" = ");
            if (eq == std::string::npos) continue;
            const std::string key = l.substr(1, eq - 1);
            if (std::isdigit(static_cast<unsigned char>(key[0]))) {
                const int id = std::atoi(key.c_str());
                md[id] = i;
                nextMd = std::max(nextMd, id + 1);
            } else {
                named[key] = i;
            }
        }
        return true;
    }
    std::map<int, size_t> addedAt;  // a new node -> its index in `added`

    std::optional<Tuple> node(int id) const {
        const std::string* l = nullptr;
        if (const auto it = md.find(id); it != md.end())
            l = &lines[it->second];
        else if (const auto a = addedAt.find(id); a != addedAt.end())
            l = &added[a->second];
        if (!l) return std::nullopt;
        return parse_tuple(l->substr(l->find(" = ") + 3));
    }
    std::optional<Tuple> named_tuple(const char* name) const {
        const auto it = named.find(name);
        if (it == named.end()) return std::nullopt;
        const std::string& l = lines[it->second];
        return parse_tuple(l.substr(l.find(" = ") + 3));
    }
    void set_node(int id, const Tuple& t) {
        const std::string line = "!" + std::to_string(id) + " = " + print_tuple(t);
        if (const auto it = md.find(id); it != md.end())
            lines[it->second] = line;
        else if (const auto a = addedAt.find(id); a != addedAt.end())
            added[a->second] = line;
    }
    int add_node(const std::vector<std::string>& ops) {
        const int id = nextMd++;
        addedAt[id] = added.size();
        added.push_back("!" + std::to_string(id) + " = " + print_tuple(Tuple{"", ops}));
        return id;
    }
    bool has(const char* text) const {
        for (const std::string& l : lines)
            if (l.find(text) != std::string::npos) return true;
        return false;
    }
};

std::optional<Element> parse_element(const Module& m, int node) {
    const auto t = m.node(node);
    if (!t || t->ops.size() < 10) return std::nullopt;
    Element e;
    e.node = node;
    const auto id = int_of(t->ops[0]), comp = int_of(t->ops[2]), kind = int_of(t->ops[3]), interp = int_of(t->ops[5]),
               rows = int_of(t->ops[6]), cols = int_of(t->ops[7]), row = int_of(t->ops[8]), col = int_of(t->ops[9]);
    if (!id || !comp || !kind || !interp || !rows || !cols || !row || !col) return std::nullopt;
    e.id = static_cast<int>(*id);
    e.name = t->ops[1].size() > 3 ? t->ops[1].substr(2, t->ops[1].size() - 3) : std::string();
    e.comp = static_cast<int>(*comp);
    e.kind = static_cast<int>(*kind);
    e.interp = static_cast<int>(*interp);
    e.rows = static_cast<int>(*rows);
    e.cols = static_cast<int>(*cols);
    e.row = static_cast<int>(*row);
    e.col = static_cast<int>(*col);
    return e;
}

// The entry point's pieces: function, signatures (in, out), resources and properties nodes.
struct Entry {
    int entryNode = -1;
    Tuple entry;
    int sigNode = -1;  // -1: none
    int inList = -1, outList = -1;
    std::vector<Element> in, out;
    std::string stage;
    int smMajor = 0, smMinor = 0;
};

bool read_list(const Module& m, int list, std::vector<Element>& out, std::string& error) {
    if (list < 0) return true;
    const auto t = m.node(list);
    if (!t) {
        error = "a signature list isn't a tuple";
        return false;
    }
    for (const std::string& op : t->ops) {
        const auto e = parse_element(m, ref_of(op));
        if (!e) {
            error = "a signature element isn't in the expected layout";
            return false;
        }
        out.push_back(*e);
    }
    return true;
}

bool read_entry(const Module& m, Entry& e, std::string& error) {
    const auto eps = m.named_tuple("dx.entryPoints");
    if (!eps || eps->ops.size() != 1) {
        error = "not one entry point (a library?)";
        return false;
    }
    e.entryNode = ref_of(eps->ops[0]);
    const auto entry = m.node(e.entryNode);
    if (!entry || entry->ops.size() != 5) {
        error = "the entry point isn't in the expected layout";
        return false;
    }
    e.entry = *entry;
    if (const auto sm = m.named_tuple("dx.shaderModel")) {
        const auto t = m.node(ref_of(sm->ops.empty() ? std::string() : sm->ops[0]));
        if (t && t->ops.size() == 3) {
            e.stage = t->ops[0].size() > 3 ? t->ops[0].substr(2, t->ops[0].size() - 3) : std::string();
            e.smMajor = static_cast<int>(int_of(t->ops[1]).value_or(0));
            e.smMinor = static_cast<int>(int_of(t->ops[2]).value_or(0));
        }
    }
    if (e.stage.empty()) {
        error = "no shader model";
        return false;
    }
    e.sigNode = ref_of(e.entry.ops[2]);
    if (e.sigNode >= 0) {
        const auto s = m.node(e.sigNode);
        if (!s || s->ops.size() != 3) {
            error = "the signatures node isn't in the expected layout";
            return false;
        }
        e.inList = ref_of(s->ops[0]);
        e.outList = ref_of(s->ops[1]);
    }
    return read_list(m, e.inList, e.in, error) && read_list(m, e.outList, e.out, error);
}

const Element* find_kind(const std::vector<Element>& list, int kind) {
    for (const Element& e : list)
        if (e.kind == kind) return &e;
    return nullptr;
}

int next_free_row(const std::vector<Element>& list) {
    int row = 0;
    for (const Element& e : list)
        if (e.row >= 0) row = std::max(row, e.row + e.rows);
    return row;
}

bool occupies(const std::vector<Element>& list, int row, int col) {
    for (const Element& e : list)
        if (e.row >= 0 && row >= e.row && row < e.row + e.rows && col >= e.col && col < e.col + e.cols) return true;
    return false;
}

// Appends a one-scalar uint element to a signature list (making the list when the shader had none).
void add_element(Module& m, Entry& e, bool input, const char* name, int kind, int interp, int row, int col,
                 int& newId) {
    std::vector<Element>& list = input ? e.in : e.out;
    newId = static_cast<int>(list.size());
    const int index = m.add_node({"i32 0"});
    const int usage = m.add_node({"i32 3", "i32 1"});
    const int node =
        m.add_node({"i32 " + std::to_string(newId), std::string("!\"") + name + "\"", "i8 " + std::to_string(kCompU32),
                    "i8 " + std::to_string(kind), "!" + std::to_string(index), "i8 " + std::to_string(interp), "i32 1",
                    "i8 1", "i32 " + std::to_string(row), "i8 " + std::to_string(col), "!" + std::to_string(usage)});
    int& listNode = input ? e.inList : e.outList;
    if (listNode >= 0) {
        Tuple t = *m.node(listNode);
        t.ops.push_back("!" + std::to_string(node));
        m.set_node(listNode, t);
    } else {
        listNode = m.add_node({"!" + std::to_string(node)});
        if (e.sigNode >= 0) {
            Tuple sig = *m.node(e.sigNode);
            sig.ops[input ? 0 : 1] = "!" + std::to_string(listNode);
            m.set_node(e.sigNode, sig);
        } else {
            std::vector<std::string> ops = {"null", "null", "null"};
            ops[input ? 0 : 1] = "!" + std::to_string(listNode);
            e.sigNode = m.add_node(ops);
            e.entry.ops[2] = "!" + std::to_string(e.sigNode);
            m.set_node(e.entryNode, e.entry);
        }
    }
    Element added;
    added.node = node;
    added.id = newId;
    added.name = name;
    added.comp = kCompU32;
    added.kind = kind;
    added.interp = interp;
    added.rows = added.cols = 1;
    added.row = row;
    added.col = col;
    list.push_back(added);
}

void or_shader_flags(Module& m, Entry& e, uint64_t flags) {
    const int props = ref_of(e.entry.ops[4]);
    if (props >= 0) {
        Tuple t = *m.node(props);
        for (size_t i = 0; i + 1 < t.ops.size(); i += 2) {
            if (int_of(t.ops[i]).value_or(-1) == kTagShaderFlags) {
                const unsigned long long old = std::strtoull(value_of(t.ops[i + 1]).c_str(), nullptr, 10);
                t.ops[i + 1] = "i64 " + std::to_string(old | flags);
                m.set_node(props, t);
                return;
            }
        }
        t.ops.insert(t.ops.begin(), {"i32 0", "i64 " + std::to_string(flags)});
        m.set_node(props, t);
        return;
    }
    e.entry.ops[4] = "!" + std::to_string(m.add_node({"i32 0", "i64 " + std::to_string(flags)}));
    m.set_node(e.entryNode, e.entry);
}

// Declares the remap constant buffer (b<reg> space<space>) in the module's resources; its range id for createHandle.
bool add_remap_cbuffer(Module& m, Entry& e, const Options& o, int& rangeId, std::string& error) {
    int res = ref_of(e.entry.ops[3]);
    Tuple lists;
    if (res >= 0) {
        lists = *m.node(res);
        if (lists.ops.size() != 4) {
            error = "the resources node isn't in the expected layout";
            return false;
        }
        for (const std::string& list : lists.ops) {  // our space must be free
            const int l = ref_of(list);
            const auto node = l >= 0 ? m.node(l) : std::nullopt;  // (held: a temporary's ops would dangle)
            if (!node) continue;
            for (const std::string& r : node->ops) {
                const auto t = m.node(ref_of(r));
                if (t && t->ops.size() > 3 && int_of(t->ops[3]).value_or(-1) == o.space) {
                    error = "register space " + std::to_string(o.space) + " is already used";
                    return false;
                }
            }
        }
    } else {
        lists.ops = {"null", "null", "null", "null"};
    }
    int cbvList = ref_of(lists.ops[2]);
    Tuple cbvs;
    if (cbvList >= 0) cbvs = *m.node(cbvList);
    rangeId = static_cast<int>(cbvs.ops.size());
    const int cbv =
        m.add_node({"i32 " + std::to_string(rangeId), "%sq.QuadRemap* undef", "!\"\"", "i32 " + std::to_string(o.space),
                    "i32 " + std::to_string(o.reg), "i32 1", "i32 " + std::to_string(kRemapBytes), "null"});
    cbvs.ops.push_back("!" + std::to_string(cbv));
    if (cbvList >= 0) {
        m.set_node(cbvList, cbvs);
        return true;
    }
    cbvList = m.add_node(cbvs.ops);
    lists.ops[2] = "!" + std::to_string(cbvList);
    if (res >= 0) {
        m.set_node(res, lists);
        return true;
    }
    res = m.add_node(lists.ops);
    e.entry.ops[3] = "!" + std::to_string(res);
    m.set_node(e.entryNode, e.entry);
    m.added.push_back("!dx.resources = !{!" + std::to_string(res) + "}");
    return true;
}

// ---- the function body ----

struct Call {
    std::string lhs;  // "%5", empty for a void call
    std::string fn;   // "dx.op.storeOutput.f32"
    std::vector<std::string> args;
    std::string indent, tail;  // what follows the closing parenthesis (metadata attachments, the comment)
};

std::optional<Call> parse_call(const std::string& line, const char* fnPrefix) {
    const size_t at = line.find(std::string("@") + fnPrefix);
    if (at == std::string::npos) return std::nullopt;
    Call c;
    c.indent = line.substr(0, line.find_first_not_of(' '));
    const std::string t = trim(line);
    if (t[0] == '%') c.lhs = t.substr(0, t.find(" = "));
    const size_t open = line.find('(', at);
    if (open == std::string::npos) return std::nullopt;
    c.fn = line.substr(at + 1, open - at - 1);
    int depth = 0;
    size_t close = open;
    for (; close < line.size(); ++close) {
        if (line[close] == '(')
            ++depth;
        else if (line[close] == ')' && --depth == 0)
            break;
    }
    if (close >= line.size()) return std::nullopt;
    c.args = split_top(line.substr(open + 1, close - open - 1));
    c.tail = line.substr(close + 1);
    return c;
}

bool is_terminator(const std::string& line) {
    const std::string t = trim(line);
    return starts_with(t, "ret ") || t == "ret" || starts_with(t, "br ") || starts_with(t, "switch ") ||
           starts_with(t, "unreachable") || starts_with(t, "indirectbr ");
}

struct Edit {  // the body's edits, by original line
    std::map<size_t, std::vector<std::string>> before, after;
    std::map<size_t, std::optional<std::string>> replace;  // nullopt: the line goes
};

class Builder {
  public:
    explicit Builder(std::vector<std::string>& out) : out_(out) {}
    std::string tmp(const char* what) { return "%sq." + std::string(what) + std::to_string(n_++); }
    std::string emit(const char* what, const std::string& rhs) {
        const std::string v = tmp(what);
        out_.push_back("  " + v + " = " + rhs);
        return v;
    }

  private:
    std::vector<std::string>& out_;
    int n_ = 0;
};

// Loads the remap rows `rows` into named floats: rowN.{x,y,z,w}.
struct Rows {
    std::string v[kRemapRows][4];
};

void emit_cbuffer(Builder& b, const Entry& e, const Options& o, int rangeId, const std::vector<int>& rows, Rows& out) {
    std::string handle;
    if (e.smMajor > 6 || (e.smMajor == 6 && e.smMinor >= 6)) {
        const std::string bind =
            b.emit("cbb", "call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                              std::to_string(o.reg) + ", i32 " + std::to_string(o.reg) + ", i32 " +
                              std::to_string(o.space) + ", i8 2 }, i32 " + std::to_string(o.reg) + ", i1 false)");
        handle =
            b.emit("cb", "call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + bind +
                             ", %dx.types.ResourceProperties { i32 13, i32 " + std::to_string(kRemapBytes) + " })");
    } else {
        handle = b.emit("cb", "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(rangeId) +
                                  ", i32 " + std::to_string(o.reg) + ", i1 false)");
    }
    for (const int r : rows) {
        const std::string row =
            b.emit("row", "call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle " + handle +
                              ", i32 " + std::to_string(r) + ")");
        for (int c = 0; c < 4; ++c)
            out.v[r][c] = b.emit("r", "extractvalue %dx.types.CBufRet.f32 " + row + ", " + std::to_string(c));
    }
}

// The types and dx.op declarations the edits use, added when the module lacks them.
void add_declarations(Module& m, const Entry& e, bool loadI32, bool loadF32, bool storeI32, bool storeF32,
                      bool viewId = false) {
    std::vector<std::string> types, decls;
    types.push_back("%sq.QuadRemap = type { [" + std::to_string(kRemapRows) + " x <4 x float>] }");
    if (!m.has("%dx.types.Handle = type")) types.push_back("%dx.types.Handle = type { i8* }");
    if (!m.has("%dx.types.CBufRet.f32 = type"))
        types.push_back("%dx.types.CBufRet.f32 = type { float, float, float, float }");
    const bool sm66 = e.smMajor > 6 || (e.smMajor == 6 && e.smMinor >= 6);
    if (sm66) {
        if (!m.has("%dx.types.ResBind = type")) types.push_back("%dx.types.ResBind = type { i32, i32, i32, i8 }");
        if (!m.has("%dx.types.ResourceProperties = type"))
            types.push_back("%dx.types.ResourceProperties = type { i32, i32 }");
        if (!m.has("@dx.op.createHandleFromBinding("))
            decls.push_back(
                "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) nounwind "
                "readnone");
        if (!m.has("@dx.op.annotateHandle("))
            decls.push_back(
                "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) "
                "nounwind readnone");
    } else if (!m.has("@dx.op.createHandle(")) {
        decls.push_back("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) nounwind readonly");
    }
    if (!m.has("@dx.op.cbufferLoadLegacy.f32("))
        decls.push_back(
            "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) nounwind readonly");
    if (loadI32 && !m.has("@dx.op.loadInput.i32("))
        decls.push_back("declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) nounwind readnone");
    if (loadF32 && !m.has("@dx.op.loadInput.f32("))
        decls.push_back("declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) nounwind readnone");
    if (storeI32 && !m.has("@dx.op.storeOutput.i32("))
        decls.push_back("declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) nounwind");
    if (storeF32 && !m.has("@dx.op.storeOutput.f32("))
        decls.push_back("declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) nounwind");
    if (viewId && !m.has("@dx.op.viewID.i32(")) decls.push_back("declare i32 @dx.op.viewID.i32(i32) nounwind readnone");
    // Types after the target triple, declarations before the first named metadata.
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (starts_with(m.lines[i], "target triple")) {
            m.lines.insert(m.lines.begin() + static_cast<std::ptrdiff_t>(i) + 1, types.begin(), types.end());
            break;
        }
    }
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (starts_with(m.lines[i], "!") || starts_with(m.lines[i], "attributes #")) {
            decls.push_back("");
            m.lines.insert(m.lines.begin() + static_cast<std::ptrdiff_t>(i), decls.begin(), decls.end());
            break;
        }
    }
}

struct Body {
    size_t begin = 0, end = 0;  // the lines after "define void @main() {" up to its "}"
};

// The entry point's function (named in dx.entryPoints: "main", or the entry the game compiled with, e.g. "VS").
bool find_body(const Module& m, const Entry& e, Body& body, std::string& error) {
    const size_t at = e.entry.ops[0].find('@');
    const std::string fn = at == std::string::npos ? std::string() : e.entry.ops[0].substr(at) + "(";
    int defines = 0;
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (!starts_with(m.lines[i], "define ")) continue;
        ++defines;
        if (fn.size() < 3 || m.lines[i].find(fn) == std::string::npos || m.lines[i].back() != '{') {
            error = "a function other than the entry point is defined";
            return false;
        }
        body.begin = i + 1;
        for (body.end = body.begin; body.end < m.lines.size() && m.lines[body.end] != "}"; ++body.end) {
        }
    }
    if (defines != 1 || body.end >= m.lines.size()) {
        error = defines ? "more than one function is defined" : "no entry point function";
        return false;
    }
    return true;
}

// SV_Position x and y stores remapped for focus views: each block's x/y stores move after its last position store,
// where its w is known. `remap(component, value, w)` returns the value to store.
template <typename Remap>
bool remap_position_stores(const Module& m, const Body& body, int posId, Edit& edit, Remap remap, int& remapped,
                           std::string& error) {
    struct Store {
        size_t line;
        int col;
        std::string value, indent, tail;
    };
    std::vector<Store> block;
    auto flush = [&]() -> bool {
        std::optional<std::string> w;
        size_t last = 0;
        bool xy = false;
        for (const Store& s : block) {
            last = std::max(last, s.line);
            if (s.col == 3) {
                if (w) {
                    error = "SV_Position.w is stored twice in one block";
                    return false;
                }
                w = s.value;
            }
            xy = xy || s.col < 2;
        }
        if (xy && !w) {
            error = "SV_Position.x/y stored in a block without its w";
            return false;
        }
        for (const Store& s : block) {
            if (s.col >= 2) continue;
            edit.replace[s.line] = std::nullopt;
            std::vector<std::string> lines;
            const std::string v = remap(lines, s.col, s.value, *w);
            lines.push_back(s.indent + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(posId) +
                            ", i32 0, i8 " + std::to_string(s.col) + ", float " + v + ")" + s.tail);
            auto& after = edit.after[last];
            after.insert(after.end(), lines.begin(), lines.end());
            ++remapped;
        }
        block.clear();
        return true;
    };
    for (size_t i = body.begin; i < body.end; ++i) {
        const std::string& l = m.lines[i];
        if (const auto c = parse_call(l, "dx.op.storeOutput.")) {
            if (c->args.size() != 5) continue;
            if (int_of(c->args[1]).value_or(-1) != posId) continue;
            const auto row = int_of(c->args[2]), col = int_of(c->args[3]);
            if (!row || *row != 0 || !col) {
                error = "SV_Position stored with a dynamic row or column";
                return false;
            }
            if (c->fn != "dx.op.storeOutput.f32") {
                error = "SV_Position stored as " + c->fn;
                return false;
            }
            block.push_back({i, static_cast<int>(*col), value_of(c->args[4]), c->indent, c->tail});
        }
        if (is_terminator(l) && !flush()) return false;
    }
    return flush();
}

// Replaces every loadInput of signature element `sigId` (column 0) with `replacement` (an `or`/`fadd` keeping its name).
bool replace_loads(const Module& m, const Body& body, int sigId, const char* fn, Edit& edit,
                   const std::map<int, std::string>& byCol, int& count, std::string& error) {
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.loadInput.");
        if (!c || c->args.size() != 5 || int_of(c->args[1]).value_or(-1) != sigId) continue;
        const auto row = int_of(c->args[2]), col = int_of(c->args[3]);
        if (!row || *row != 0 || !col) {
            error = "an input read with a dynamic row or column";
            return false;
        }
        const auto it = byCol.find(static_cast<int>(*col));
        if (it == byCol.end()) continue;
        if (c->fn != fn || c->lhs.empty()) {
            error = "an input read as " + c->fn;
            return false;
        }
        edit.replace[i] = c->indent + c->lhs + " = " + it->second;
        ++count;
    }
    return true;
}

bool uses_eval_of(const Module& m, const Body& body, int sigId) {
    for (size_t i = body.begin; i < body.end; ++i) {
        for (const char* fn :
             {"dx.op.evalSnapped.", "dx.op.evalSampleIndex.", "dx.op.evalCentroid.", "dx.op.attributeAtVertex."}) {
            const auto c = parse_call(m.lines[i], fn);
            if (c && c->args.size() > 1 && int_of(c->args[1]).value_or(-1) == sigId) return true;
        }
    }
    return false;
}

std::string apply(const Module& m, const Body& body, const Edit& edit, const std::vector<std::string>& prologue) {
    std::string out;
    out.reserve(m.lines.size() * 80);
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (const auto b = edit.before.find(i); b != edit.before.end())
            for (const std::string& l : b->second) out += l + "\n";
        const auto r = edit.replace.find(i);
        if (r == edit.replace.end())
            out += m.lines[i] + "\n";
        else if (r->second)
            out += *r->second + "\n";
        if (i + 1 == body.begin)
            for (const std::string& l : prologue) out += l + "\n";
        if (const auto a = edit.after.find(i); a != edit.after.end())
            for (const std::string& l : a->second) out += l + "\n";
    }
    for (const std::string& l : m.added) out += l + "\n";
    return out;
}

std::string remap_component(std::vector<std::string>& lines, Builder& b, const std::string& focus,
                            const std::string& scale, const std::string& offset, const std::string& v,
                            const std::string& w) {
    const std::string m1 = b.tmp("pm"), m2 = b.tmp("po"), sum = b.tmp("ps"), sel = b.tmp("pv");
    lines.push_back("  " + m1 + " = fmul float " + v + ", " + scale);
    lines.push_back("  " + m2 + " = fmul float " + offset + ", " + w);
    lines.push_back("  " + sum + " = fadd float " + m1 + ", " + m2);
    lines.push_back("  " + sel + " = select i1 " + focus + ", float " + sum + ", float " + v);
    return sel;
}

// Validator version in the module (dx.valver) lowered to the validator's when asked.
bool check_valver(Module& m, const Options& o, std::string& notes, std::string& error) {
    const DxcStatus& dxc = dxc_load();
    const auto vv = m.named_tuple("dx.valver");
    if (!vv || vv->ops.empty() || !dxc.validator) return true;
    const int node = ref_of(vv->ops[0]);
    const auto t = m.node(node);
    if (!t || t->ops.size() != 2) return true;
    const uint32_t major = static_cast<uint32_t>(int_of(t->ops[0]).value_or(0)),
                   minor = static_cast<uint32_t>(int_of(t->ops[1]).value_or(0));
    if (major < dxc.validatorMajor || (major == dxc.validatorMajor && minor <= dxc.validatorMinor)) return true;
    char what[160];
    std::snprintf(what, sizeof(what), "the shader's validator version %u.%u is newer than dxil.dll's %u.%u", major,
                  minor, dxc.validatorMajor, dxc.validatorMinor);
    if (!o.lowerValidatorVersion) {
        error = std::string(what) + " (a newer DXC is needed)";
        return false;
    }
    m.set_node(node, Tuple{t->prefix,
                           {"i32 " + std::to_string(dxc.validatorMajor), "i32 " + std::to_string(dxc.validatorMinor)}});
    notes += std::string(what) + ": lowered; ";
    return true;
}

}  // namespace

// ---- the transforms on IR text ----

// ---- the projection pair: where a stereo vertex shader keeps the projection it draws with and one it doesn't ----

// A pixel shader writing motion vectors as the difference of two interpolated clip positions' NDC: SV_Target's x and y
// each k * (A.c / A.w - B.c / B.w) for two inputs A and B (c the component). Found by structure in the disassembly.
VelocityEncoding velocity_encoding(const std::string& ir) {
    VelocityEncoding out;
    std::map<std::string, std::string> defs;  // %name -> its instruction text
    std::map<int, std::string> inputName;     // input signature id -> semantic name (the first list: the inputs)
    int targetId = -1;
    std::vector<std::pair<int, std::string>> stores;  // (component, value) stored to SV_Target
    std::istringstream in(ir);
    std::string line;
    std::vector<std::string> storeLines;
    while (std::getline(in, line)) {
        const size_t b = line.find_first_not_of(' ');
        if (b == std::string::npos) continue;
        std::string t = line.substr(b);
        if (t[0] != '!') t = t.substr(0, t.find(';'));  // (the disassembler's comments)
        while (!t.empty() && t.back() == ' ') t.pop_back();
        if (t.empty()) continue;
        if (t[0] == '%') {
            const size_t eq = t.find(" = ");
            if (eq != std::string::npos) defs[t.substr(0, eq)] = t.substr(eq + 3);
        } else if (starts_with(t, "call void @dx.op.storeOutput.f32(")) {
            storeLines.push_back(t);
        } else if (t[0] == '!') {
            // !N = !{i32 ID, !"NAME", ...}
            const size_t a = t.find("!{i32 ");
            const size_t q = t.find("!\"");
            if (a == std::string::npos || q == std::string::npos || q < a) continue;
            const int id = std::atoi(t.c_str() + a + 6);
            const size_t q2 = t.find('"', q + 2);
            if (q2 == std::string::npos) continue;
            const std::string name = t.substr(q + 2, q2 - q - 2);
            if (name == "SV_Target") {
                if (targetId < 0) targetId = id;
            } else if (!inputName.count(id)) {
                inputName[id] = name;
            }
        }
    }
    if (targetId < 0) return out.why = "no SV_Target", out;
    for (const std::string& t : storeLines) {
        const auto a = split_top(t.substr(t.find('(') + 1, t.rfind(')') - t.find('(') - 1));
        if (a.size() != 5) continue;
        auto num = [](const std::string& s) { return std::atoi(s.substr(s.rfind(' ') + 1).c_str()); };
        if (num(a[1]) != targetId || num(a[2]) != 0) continue;
        stores.emplace_back(num(a[4 - 1]), a[4].substr(a[4].rfind(' ') + 1));
    }
    // value -> {k, minuend input, subtrahend input} for component c
    auto load_of = [&](const std::string& v, int& sig, int& comp) {
        const auto it = defs.find(v);
        if (it == defs.end() || it->second.find("@dx.op.loadInput.f32(i32 4, i32 ") == std::string::npos) return false;
        const std::string& d = it->second;
        const auto a = split_top(d.substr(d.find('(') + 1, d.rfind(')') - d.find('(') - 1));
        if (a.size() != 5) return false;
        auto num = [](const std::string& s) { return std::atoi(s.substr(s.rfind(' ') + 1).c_str()); };
        sig = num(a[1]);
        comp = num(a[3]);
        return num(a[2]) == 0;
    };
    auto ndc = [&](const std::string& v, int c, int& sig) {  // v = load(sig, c) / load(sig, 3)
        const auto it = defs.find(v);
        if (it == defs.end() || !starts_with(it->second, "fdiv ")) return false;
        const auto a = split_top(it->second.substr(it->second.find("float ") + 6));
        if (a.size() != 2) return false;
        int s0 = -1, c0 = -1, s1 = -1, c1 = -1;
        if (!load_of(a[0], s0, c0) || !load_of(a[1], s1, c1)) return false;
        sig = s0;
        return s0 == s1 && c0 == c && c1 == 3;
    };
    auto constant = [](const std::string& s, float& k) {
        char* end = nullptr;
        k = std::strtof(s.c_str(), &end);
        return end && *end == 0 && end != s.c_str();
    };
    int sigA[2] = {-1, -1}, sigB[2] = {-1, -1};
    float ks[2] = {0, 0};
    for (int c = 0; c < 2; ++c) {
        const auto st = std::find_if(stores.begin(), stores.end(), [&](const auto& x) { return x.first == c; });
        if (st == stores.end()) return out.why = "SV_Target's x or y not stored", out;
        std::string v = st->second;
        float k = 1;
        if (const auto it = defs.find(v); it != defs.end() && starts_with(it->second, "fmul ")) {
            const auto a = split_top(it->second.substr(it->second.find("float ") + 6));
            if (a.size() != 2) return out.why = "a product that isn't two values", out;
            if (constant(a[1], k))
                v = a[0];
            else if (constant(a[0], k))
                v = a[1];
            else
                return out.why = "a product with no constant factor", out;
        }
        const auto it = defs.find(v);
        if (it == defs.end() || !starts_with(it->second, "fsub ")) return out.why = "not a difference", out;
        const auto a = split_top(it->second.substr(it->second.find("float ") + 6));
        if (a.size() != 2 || !ndc(a[0], c, sigA[c]) || !ndc(a[1], c, sigB[c]))
            return out.why = "a difference that isn't of two clip positions' x/w (y/w)", out;
        ks[c] = k;
    }
    if (sigA[0] != sigA[1] || sigB[0] != sigB[1] || sigA[0] == sigB[0] || ks[0] != ks[1] || ks[0] == 0)
        return out.why = "x and y don't share their inputs and factor", out;
    out.found = true;
    out.k = ks[0];
    out.minuend = inputName.count(sigA[0]) ? inputName[sigA[0]] : "";
    out.subtrahend = inputName.count(sigB[0]) ? inputName[sigB[0]] : "";
    return out;
}

// A compute shader that makes camera motion from depth (a game's motion-vector packing pass): for a pixel whose
// motion texel is zero, its position rebuilt from the depth with one 4-register block of its constant buffer (the
// inverse), projected with two more (the current and the previous projection), and k x (current - previous) NDC
// written where the texel's own (signed) value would be. Found by structure in the disassembly.
CameraMotionEncoding camera_motion_encoding(const std::string& ir) {
    CameraMotionEncoding out;
    std::map<std::string, std::string> defs;
    std::istringstream in(ir);
    std::string line;
    std::vector<std::string> meta;
    while (std::getline(in, line)) {
        const size_t b = line.find_first_not_of(' ');
        if (b == std::string::npos) continue;
        std::string t = line.substr(b);
        if (t[0] == '!') {
            meta.push_back(t);
            continue;
        }
        t = t.substr(0, t.find(';'));
        while (!t.empty() && t.back() == ' ') t.pop_back();
        if (t.empty() || t[0] != '%') continue;
        const size_t eq = t.find(" = ");
        if (eq != std::string::npos) defs[t.substr(0, eq)] = t.substr(eq + 3);
    }
    auto args_of = [](const std::string& d) {
        const size_t o = d.find('('), c = d.rfind(')');
        return o == std::string::npos || c == std::string::npos || c < o ? std::vector<std::string>{}
                                                                         : split_top(d.substr(o + 1, c - o - 1));
    };
    auto last_word = [](const std::string& s) { return s.substr(s.rfind(' ') + 1); };
    auto vars_of = [](const std::string& d) {
        std::vector<std::string> v;
        for (size_t i = 0; (i = d.find('%', i)) != std::string::npos;) {
            size_t j = i + 1;
            while (j < d.size() && (std::isalnum(static_cast<unsigned char>(d[j])) || d[j] == '.' || d[j] == '_')) ++j;
            const std::string name = d.substr(i, j - i);
            if (name.rfind("%dx.", 0) != 0 && name.rfind("%hostlayout", 0) != 0 && name.rfind("%class", 0) != 0)
                v.push_back(name);
            i = j;
        }
        return v;
    };
    // constant-buffer reads: value -> register * 4 + component (one buffer handle)
    std::string cbHandle;
    std::map<std::string, int> cbLoadReg;  // the CBufRet value -> register
    for (const auto& [v, d] : defs)
        if (d.find("@dx.op.cbufferLoadLegacy.f32(") != std::string::npos) {
            const auto a = args_of(d);
            if (a.size() != 3) continue;
            const std::string reg = last_word(a[2]);
            if (reg.empty() || reg[0] == '%') continue;
            const std::string h = last_word(a[1]);
            if (!cbHandle.empty() && h != cbHandle) return out.why = "more than one constant buffer", out;
            cbHandle = h;
            cbLoadReg[v] = std::atoi(reg.c_str());
        }
    if (cbHandle.empty()) return out.why = "no constant buffer read", out;
    std::map<std::string, std::set<int>> memo;
    std::function<const std::set<int>&(const std::string&)> rows = [&](const std::string& v) -> const std::set<int>& {
        if (const auto it = memo.find(v); it != memo.end()) return it->second;
        std::set<int>& r = memo[v];
        const auto d = defs.find(v);
        if (d == defs.end()) return r;
        if (starts_with(d->second, "extractvalue ")) {
            const auto a = split_top(d->second.substr(13));
            if (a.size() == 2) {
                const std::string base = last_word(a[0]);
                if (const auto c = cbLoadReg.find(base); c != cbLoadReg.end()) {
                    r.insert(c->second * 4 + std::atoi(a[1].c_str()));
                    return r;
                }
            }
        }
        if (cbLoadReg.count(v)) return r;
        for (const std::string& x : vars_of(d->second)) {
            const std::set<int> sub = rows(x);  // (a copy: the map may grow)
            r.insert(sub.begin(), sub.end());
        }
        return memo[v];
    };
    auto regs = [](const std::set<int>& s) {
        std::set<int> r;
        for (int x : s) r.insert(x / 4);
        return r;
    };
    auto run4 = [](const std::set<int>& s) {  // the first of 4 consecutive registers in s (-1: none)
        for (int x : s)
            if (s.count(x + 1) && s.count(x + 2) && s.count(x + 3)) return x;
        return -1;
    };
    auto comps_in = [&](const std::string& v, int b0) {  // components of a block's rows a value reads
        std::set<int> c;
        for (int x : rows(v))
            if (x / 4 >= b0 && x / 4 <= b0 + 3) c.insert(x % 4);
        return c;
    };
    auto fdiv_ops = [&](const std::string& v, std::string& n, std::string& d) {
        const auto it = defs.find(v);
        if (it == defs.end() || !starts_with(it->second, "fdiv ")) return false;
        const auto a = split_top(it->second.substr(it->second.find("float ") + 6));
        if (a.size() != 2) return false;
        n = a[0], d = a[1];
        return true;
    };
    // the differences of two projected NDC components, x (c 0) and y (c 1)
    struct Diff {
        std::string v;
        int a0 = -1, b0 = -1, c0 = -1;
    } diff[2];
    for (const auto& [v, d] : defs) {
        if (!starts_with(d, "fsub ")) continue;
        const auto a = split_top(d.substr(d.find("float ") + 6));
        if (a.size() != 2) continue;
        std::string n1, d1, n2, d2;
        if (!fdiv_ops(a[0], n1, d1) || !fdiv_ops(a[1], n2, d2)) continue;
        const std::set<int> ra = regs(rows(a[0])), rb = regs(rows(a[1]));
        std::set<int> shared, onlyA, onlyB;
        for (int x : ra) (rb.count(x) ? shared : onlyA).insert(x);
        for (int x : rb)
            if (!ra.count(x)) onlyB.insert(x);
        const int a0 = run4(shared), b0 = run4(onlyA), c0 = run4(onlyB);
        if (a0 < 0 || b0 < 0 || c0 < 0 || onlyA.size() != 4 || onlyB.size() != 4) continue;
        const std::set<int> cn = comps_in(n1, b0), cd = comps_in(d1, b0), cn2 = comps_in(n2, c0),
                            cd2 = comps_in(d2, c0);
        if (cn.size() != 1 || cn != cn2 || cd != std::set<int>{3} || cd2 != std::set<int>{3}) continue;
        const int c = *cn.begin();
        if (c > 1) continue;
        diff[c] = {v, a0, b0, c0};
    }
    if (diff[0].v.empty() || diff[1].v.empty())
        return out.why = "no difference of two projections of a rebuilt position", out;
    if (diff[0].a0 != diff[1].a0 || diff[0].b0 != diff[1].b0 || diff[0].c0 != diff[1].c0)
        return out.why = "x and y don't share their matrices", out;
    // users, for the walk forward
    std::map<std::string, std::vector<std::string>> users;
    for (const auto& [v, d] : defs)
        for (const std::string& x : vars_of(d)) users[x].push_back(v);
    auto constant = [](const std::string& s, float& k) {
        const std::string w = s.substr(s.rfind(' ') + 1);
        char* end = nullptr;
        k = std::strtof(w.c_str(), &end);
        return end && *end == 0 && end != w.c_str() && w[0] != '%';
    };
    // the texel's own value: a select or phi merging the camera value with a (signed) texture component
    auto texel_of = [&](std::string v, int& comp, float& sign) {
        sign = 1;
        for (int step = 0; step < 6; ++step) {
            const auto it = defs.find(v);
            if (it == defs.end()) return false;
            const std::string& d = it->second;
            if (starts_with(d, "fsub ") && d.find("-0.000000e+00,") != std::string::npos) {
                sign = -sign;
                v = last_word(d);
            } else if (starts_with(d, "select ")) {
                const auto a = split_top(d.substr(7));
                if (a.size() != 3) return false;
                float k = 0;
                if (constant(a[1], k) && k == 0)
                    v = last_word(a[2]);
                else if (constant(a[2], k) && k == 0)
                    v = last_word(a[1]);
                else
                    return false;
            } else if (starts_with(d, "extractvalue ") && d.find("ResRet") != std::string::npos) {
                const auto a = split_top(d.substr(13));
                const auto base = defs.find(last_word(a[0]));
                if (a.size() != 2 || base == defs.end() || base->second.find("@dx.op.textureLoad") == std::string::npos)
                    return false;
                comp = std::atoi(a[1].c_str());
                return true;
            } else {
                return false;
            }
        }
        return false;
    };
    for (int c = 0; c < 2; ++c) {
        // forward to the constant factor (through clamps)
        std::string v = diff[c].v, kv;
        float k = 0;
        for (int step = 0; step < 8 && kv.empty(); ++step) {
            std::string next;
            for (const std::string& u : users[v]) {
                const std::string& d = defs[u];
                if (starts_with(d, "fmul ")) {
                    const auto a = split_top(d.substr(d.find("float ") + 6));
                    if (a.size() == 2 &&
                        ((last_word(a[0]) == v && constant(a[1], k)) || (last_word(a[1]) == v && constant(a[0], k)))) {
                        kv = u;
                        break;
                    }
                }
                if (starts_with(d, "select ") || d.find("@dx.op.binary.f32(i32 35,") != std::string::npos ||
                    d.find("@dx.op.binary.f32(i32 36,") != std::string::npos)
                    next = u;
            }
            if (kv.empty()) {
                if (next.empty()) break;
                v = next;
            }
        }
        if (kv.empty() || k == 0) return out.why = "no constant factor on the camera motion", out;
        // forward to where it meets the texel's own value
        v = kv;
        bool met = false;
        for (int step = 0; step < 6 && !met; ++step) {
            std::string next;
            for (const std::string& u : users[v]) {
                const std::string& d = defs[u];
                if (starts_with(d, "phi ")) next = u;
                if (!starts_with(d, "select ")) continue;
                const auto a = split_top(d.substr(7));
                if (a.size() != 3) continue;
                const std::string other = last_word(a[1]) == v ? last_word(a[2]) : last_word(a[1]);
                int comp = -1;
                float sign = 1;
                if (texel_of(other, comp, sign) && comp == c) {
                    out.factor[c] = k / sign;
                    met = true;
                    break;
                }
                next = u;
            }
            if (!met) {
                if (next.empty()) break;
                v = next;
            }
        }
        if (!met) return out.why = "the camera motion doesn't stand in for the texel's own value", out;
    }
    out.inverse = diff[0].a0, out.current = diff[0].b0, out.previous = diff[0].c0;
    // the rebuilt position's y input (the inverse's second register times it): negated NDC y (y up from a top-down
    // texel) or not
    const int a1 = out.inverse + 1;
    bool yKnown = false;
    for (const auto& [v, d] : defs) {
        if (yKnown) break;
        std::vector<std::string> ops;
        if (d.find("@dx.op.tertiary.f32(i32 46,") != std::string::npos) {
            const auto a = args_of(d);
            if (a.size() == 4) ops = {last_word(a[1]), last_word(a[2])};
        } else if (starts_with(d, "fmul ")) {
            const auto a = split_top(d.substr(d.find("float ") + 6));
            if (a.size() == 2) ops = {last_word(a[0]), last_word(a[1])};
        }
        if (ops.size() != 2) continue;
        for (int i = 0; i < 2 && !yKnown; ++i) {
            const auto ed = defs.find(ops[i]);
            if (ed == defs.end() || !starts_with(ed->second, "extractvalue ")) continue;
            const auto a = split_top(ed->second.substr(13));
            const auto c = cbLoadReg.find(last_word(a[0]));
            if (a.size() != 2 || c == cbLoadReg.end() || c->second != a1 || std::atoi(a[1].c_str()) != 0) continue;
            const auto yd = defs.find(ops[1 - i]);
            if (yd == defs.end()) continue;
            out.yNegated = starts_with(yd->second, "fsub ") && yd->second.find("-0.000000e+00,") != std::string::npos;
            yKnown = true;
        }
    }
    if (!yKnown) return out.why = "the rebuilt position's y input not found", out;
    // the texel each thread reads: its thread id plus a constant-buffer row (the eye's pixel offset)
    for (const auto& [v, d] : defs) {
        if (d.find("@dx.op.textureLoad.f32(") == std::string::npos) continue;
        const auto a = args_of(d);
        if (a.size() < 4) continue;
        const auto x = defs.find(last_word(a[3]));
        if (x == defs.end() || !starts_with(x->second, "fptoui ")) continue;
        const auto xv = vars_of(x->second);
        const auto f = xv.empty() ? defs.end() : defs.find(xv[0]);
        if (f == defs.end() || !starts_with(f->second, "fadd ")) continue;
        const auto fa = split_top(f->second.substr(f->second.find("float ") + 6));
        for (const std::string& o : fa) {
            const auto ed = defs.find(last_word(o));
            if (ed == defs.end() || !starts_with(ed->second, "extractvalue ")) continue;
            const auto ea = split_top(ed->second.substr(13));
            const auto c = cbLoadReg.find(last_word(ea[0]));
            if (ea.size() == 2 && c != cbLoadReg.end() && std::atoi(ea[1].c_str()) == 0) out.pixelOffsetRow = c->second;
        }
        if (out.pixelOffsetRow >= 0) break;
    }
    if (out.pixelOffsetRow < 0) return out.why = "no pixel offset row (each eye's dispatch can't be told apart)", out;
    // its constant buffer's binding: the handle's range in the resources' CBV list
    const auto hd = defs.find(cbHandle);
    if (hd == defs.end() || hd->second.find("@dx.op.createHandle(i32 57, i8 2,") == std::string::npos)
        return out.why = "its constant buffer isn't bound by a plain handle", out;
    const int range = std::atoi(last_word(args_of(hd->second)[2]).c_str());
    std::map<std::string, std::string> metaOf;
    for (const std::string& m : meta) {
        const size_t eq = m.find(" = ");
        if (eq != std::string::npos) metaOf[m.substr(0, eq)] = m.substr(eq + 3);
    }
    std::string resources;
    for (const std::string& m : meta)
        if (starts_with(m, "!dx.resources = !{")) resources = m.substr(m.find('{') + 1, m.find('}') - m.find('{') - 1);
    const std::string all = metaOf[resources];
    const auto top = split_top(all.substr(all.find('{') + 1, all.rfind('}') - all.find('{') - 1));
    if (top.size() < 3 || top[2] == "null") return out.why = "no constant buffer binding in its metadata", out;
    const std::string cbList = metaOf[top[2]];
    for (const std::string& e :
         split_top(cbList.substr(cbList.find('{') + 1, cbList.rfind('}') - cbList.find('{') - 1))) {
        const std::string ent = metaOf[e];
        const auto f = split_top(ent.substr(ent.find('{') + 1, ent.rfind('}') - ent.find('{') - 1));
        if (f.size() < 5 || std::atoi(last_word(f[0]).c_str()) != range) continue;
        out.cbSpace = static_cast<uint32_t>(std::atoi(last_word(f[3]).c_str()));
        out.cbReg = static_cast<uint32_t>(std::atoi(last_word(f[4]).c_str()));
        out.found = true;
        return out;
    }
    return out.why = "its constant buffer's binding not found", out;
}

ProjectionPair projection_pair(const std::string& ir) {
    ProjectionPair out;
    Module m;
    m.load(ir);
    Entry e;
    std::string error;
    if (!read_entry(m, e, error)) {
        out.why = error;
        return out;
    }
    if (e.stage != "vs") {
        out.why = "not a vertex shader";
        return out;
    }
    const Element* pos = find_kind(e.out, kKindPosition);
    if (!pos) {
        out.why = "no SV_Position";
        return out;
    }
    // Constant buffers by range id: (space, lower bound).
    std::map<long long, std::pair<long long, long long>> cbRange;
    if (const int res = ref_of(e.entry.ops[3]); res >= 0)
        if (const auto lists = m.node(res); lists && lists->ops.size() == 4)
            if (const auto cbs = m.node(ref_of(lists->ops[2])))  // (held: its ops are walked below)
                for (const std::string& r : cbs->ops)
                    if (const auto t = m.node(ref_of(r)); t && t->ops.size() > 4)
                        cbRange[int_of(t->ops[0]).value_or(-1)] = {int_of(t->ops[3]).value_or(0),
                                                                   int_of(t->ops[4]).value_or(0)};
    // The body: each value's defining line; handles to their constant buffer (space, register); constant-row loads.
    using Row = std::tuple<long long, long long, long long>;  // space, register, row
    std::map<std::string, std::string> defs;
    std::map<std::string, std::pair<long long, long long>> cbOf;
    std::map<std::string, Row> loadOf;
    std::map<std::pair<int, int>, std::vector<std::string>> stores;  // (signature id, column) -> values stored
    // Each block's conditional branch (the eye's arm of a phi): label -> (condition, true label, false label).
    std::map<std::string, std::tuple<std::string, std::string, std::string>> branchOf;
    std::string block = "0";
    for (const std::string& raw : m.lines) {
        const std::string l = trim(raw);
        if (starts_with(l, "; <label>:")) {
            block = l.substr(10, l.find_first_of(" \t", 10) - 10);
            continue;
        }
        if (starts_with(l, "br i1 ")) {
            const auto a = split_top(l.substr(3));
            if (a.size() >= 3) branchOf[block] = {value_of(a[0]), value_of(a[1]).substr(1), value_of(a[2]).substr(1)};
            continue;
        }
        if (l.empty() || l[0] == ';' || l[0] == '!') continue;
        std::string lhs;
        if (l[0] == '%') {
            const size_t eq = l.find(" = ");
            if (eq == std::string::npos) continue;
            lhs = l.substr(0, eq);
            defs[lhs] = l.substr(eq + 3);
        }
        if (const auto c = parse_call(l, "dx.op.createHandle(")) {
            if (c->args.size() >= 4 && int_of(c->args[1]).value_or(-1) == 2) {
                const auto it = cbRange.find(int_of(c->args[2]).value_or(-1));
                if (it != cbRange.end()) cbOf[lhs] = {it->second.first, int_of(c->args[3]).value_or(it->second.second)};
            }
        } else if (const auto b = parse_call(l, "dx.op.createHandleFromBinding(")) {
            if (b->args.size() >= 2) {
                const size_t open = b->args[1].find('{'), close = b->args[1].rfind('}');
                if (open != std::string::npos && close != std::string::npos) {
                    const auto f = split_top(b->args[1].substr(open + 1, close - open - 1));
                    if (f.size() == 4 && int_of(f[3]).value_or(-1) == 2)  // (the index: the register itself)
                        cbOf[lhs] = {int_of(f[2]).value_or(0), int_of(b->args[2]).value_or(int_of(f[0]).value_or(0))};
                }
            }
        } else if (const auto a = parse_call(l, "dx.op.annotateHandle(")) {
            if (a->args.size() >= 2)
                if (const auto it = cbOf.find(value_of(a->args[1])); it != cbOf.end()) cbOf[lhs] = it->second;
        } else if (const auto ld = parse_call(l, "dx.op.cbufferLoadLegacy.f32(")) {
            if (ld->args.size() >= 3) {
                const auto it = cbOf.find(value_of(ld->args[1]));
                const auto row = int_of(ld->args[2]);
                if (it != cbOf.end() && row) loadOf[lhs] = {it->second.first, it->second.second, *row};
            }
        } else if (const auto st = parse_call(l, "dx.op.storeOutput.f32(")) {
            if (st->args.size() >= 5)
                stores[{static_cast<int>(int_of(st->args[1]).value_or(-1)),
                        static_cast<int>(int_of(st->args[3]).value_or(-1))}]
                    .push_back(value_of(st->args[4]));
        }
    }
    // The constant rows each value is made from (memoised; iterative: a long chain of operations is common; a loop's
    // phi meets a value still being walked: that edge is left out).
    std::map<std::string, std::set<Row>> memo;
    std::set<std::string> walking;
    auto uses_of = [&](const std::string& v) {
        std::vector<std::string> uses;
        const auto d = defs.find(v);
        if (d == defs.end()) return uses;
        const std::string& rhs = d->second;
        for (size_t i = 0; i < rhs.size(); ++i) {
            if (rhs[i] != '%') continue;
            size_t j = i + 1;
            while (j < rhs.size() &&
                   (std::isalnum(static_cast<unsigned char>(rhs[j])) || rhs[j] == '.' || rhs[j] == '_'))
                ++j;
            const std::string u = rhs.substr(i, j - i);
            if (u != v && defs.count(u)) uses.push_back(u);
            i = j - 1;
        }
        return uses;
    };
    auto rows_of = [&](const std::string& root) -> const std::set<Row>& {
        std::vector<std::pair<std::string, bool>> stack{{root, false}};
        while (!stack.empty()) {
            const auto [v, expanded] = stack.back();
            stack.pop_back();
            if (!expanded) {
                if (memo.count(v) || walking.count(v)) continue;
                walking.insert(v);
                stack.push_back({v, true});
                for (const std::string& u : uses_of(v))
                    if (!memo.count(u) && !walking.count(u)) stack.push_back({u, false});
                continue;
            }
            std::set<Row> s;
            if (const auto lo = loadOf.find(v); lo != loadOf.end()) s.insert(lo->second);
            for (const std::string& u : uses_of(v))
                if (const auto it = memo.find(u); it != memo.end()) s.insert(it->second.begin(), it->second.end());
            walking.erase(v);
            memo[v] = std::move(s);
        }
        return memo[root];
    };
    auto component_rows = [&](int id, int col, std::set<Row>& s) {
        const auto it = stores.find({id, col});
        if (it == stores.end()) return false;
        for (const std::string& v : it->second) {
            const auto& r = rows_of(v);
            s.insert(r.begin(), r.end());
        }
        return true;
    };
    std::set<Row> p[3];
    const int kCols[3] = {0, 1, 3};
    for (int c = 0; c < 3; ++c)
        if (!component_rows(pos->id, kCols[c], p[c])) {
            out.why = "SV_Position's x, y or w isn't stored";
            return out;
        }
    int candidates = 0;
    size_t best = SIZE_MAX;
    for (const Element& o : e.out) {
        if (o.id == pos->id || o.cols < 4) continue;
        std::set<Row> q[3];
        bool ok = true;
        for (int c = 0; c < 3 && ok; ++c) ok = component_rows(o.id, kCols[c], q[c]);
        if (!ok) continue;
        // Every matrix shared but the last: per component the rows only SV_Position reads and the rows only the
        // other reads are one per eye (1 or 2 rows) in the same constant buffer, and they share others (the view).
        size_t n = 0, diff = 0;
        std::vector<Row> dp[3], dq[3];
        for (int c = 0; c < 3 && ok; ++c) {
            std::set_difference(p[c].begin(), p[c].end(), q[c].begin(), q[c].end(), std::back_inserter(dp[c]));
            std::set_difference(q[c].begin(), q[c].end(), p[c].begin(), p[c].end(), std::back_inserter(dq[c]));
            std::vector<Row> shared;
            std::set_intersection(p[c].begin(), p[c].end(), q[c].begin(), q[c].end(), std::back_inserter(shared));
            if (c == 0) n = dp[c].size();
            ok = !shared.empty() && (n == 1 || n == 2) && dp[c].size() == n && dq[c].size() == n;
            diff += dp[c].size() + dq[c].size();
        }
        if (!ok) continue;
        const long long space = std::get<0>(dp[0][0]), reg = std::get<1>(dp[0][0]);
        for (int c = 0; c < 3 && ok; ++c)
            for (const std::vector<Row>* d : {&dp[c], &dq[c]})
                for (const Row& r : *d) ok = ok && std::get<0>(r) == space && std::get<1>(r) == reg;
        if (!ok) continue;
        ++candidates;
        if (diff >= best) continue;
        best = diff;
        out.found = true;
        out.space = static_cast<uint32_t>(space);
        out.reg = static_cast<uint32_t>(reg);
        out.other = o.id;
        out.otherName = o.name;
        for (int c = 0; c < 3; ++c)  // (sorted: the lower row first; one row each: both eyes the same)
            for (int eye = 0; eye < 2; ++eye) {
                out.rows[eye][0][c] = static_cast<int>(std::get<2>(dp[c][n == 2 ? eye : 0]));
                out.rows[eye][1][c] = static_cast<int>(std::get<2>(dq[c][n == 2 ? eye : 0]));
            }
        out.eyes = static_cast<int>(n);
    }
    if (out.found) {
        // Which rows are which eye's: the phis and selects on SV_Position.x's chain whose arms read a row the other
        // doesn't, their condition traced to SV_InstanceID & 1 (eye = instance & 1). The view: SV_Position's rows of
        // that constant buffer the other output shares, by eye the same way.
        const Element* inst = find_kind(e.in, kKindInstanceId);
        const std::string instId = inst ? std::to_string(inst->id) : "-";
        // 1: the condition is true for the right eye, 0: for the left, -1: not known.
        auto right_when_true = [&](const std::string& c) -> int {
            const auto dc = defs.find(c);
            if (dc == defs.end()) return -1;
            const std::string& t = dc->second;
            bool eq;
            if (starts_with(t, "icmp eq i32 "))
                eq = true;
            else if (starts_with(t, "icmp ne i32 "))
                eq = false;
            else
                return -1;
            const auto a = split_top(t.substr(12));
            if (a.size() != 2) return -1;
            std::string m = a[0], k = a[1];
            if (m[0] != '%') std::swap(m, k);
            const auto kv = int_of("i32 " + k);
            const auto dm = defs.find(m);
            if (!kv || (*kv != 0 && *kv != 1) || dm == defs.end() || !starts_with(dm->second, "and i32 ")) return -1;
            const auto b = split_top(dm->second.substr(8));
            if (b.size() != 2) return -1;
            std::string v = b[0], one = b[1];
            if (v[0] != '%') std::swap(v, one);
            const auto dv = defs.find(v);
            if (one != "1" || dv == defs.end() ||
                dv->second.find("@dx.op.loadInput.i32(i32 4, i32 " + instId + ",") == std::string::npos)
                return -1;
            const bool trueIsOne = eq ? *kv == 1 : *kv == 0;
            return trueIsOne ? 1 : 0;
        };
        std::map<long long, int> eyeOfRow;  // this buffer's rows -> eye (-2: both arms disagree)
        auto note_arm = [&](const std::set<Row>& a, const std::set<Row>& b, int eyeA) {
            for (const Row& r : a)
                if (!b.count(r) && std::get<0>(r) == out.space && std::get<1>(r) == out.reg) {
                    const auto it = eyeOfRow.find(std::get<2>(r));
                    eyeOfRow[std::get<2>(r)] = it == eyeOfRow.end() || it->second == eyeA ? eyeA : -2;
                }
        };
        for (const auto& [v, t] : defs) {
            if (starts_with(t, "select i1 ")) {
                const auto a = split_top(t.substr(7));
                if (a.size() != 3) continue;
                const int r = right_when_true(value_of(a[0]));
                if (r < 0) continue;
                const auto& sa = rows_of(value_of(a[1]));
                const auto& sb = rows_of(value_of(a[2]));
                note_arm(sa, sb, r);
                note_arm(sb, sa, 1 - r);
            } else if (starts_with(t, "phi ")) {
                const auto a = split_top(t.substr(t.find('[')));
                if (a.size() != 2) continue;
                std::string val[2], lab[2];
                for (int i = 0; i < 2; ++i) {
                    const auto x = split_top(a[i].substr(1, a[i].size() - 2));
                    if (x.size() != 2) break;
                    val[i] = x[0], lab[i] = x[1].substr(1);
                }
                for (const auto& [b, br] : branchOf) {
                    const auto& [cond, yes, no] = br;
                    const int arm = (yes == lab[0] && no == lab[1]) ? 0 : (yes == lab[1] && no == lab[0]) ? 1 : -1;
                    if (arm < 0) continue;
                    const int r = right_when_true(cond);
                    if (r < 0) continue;
                    const auto& s0 = rows_of(val[arm]);  // the true arm's value
                    const auto& s1 = rows_of(val[1 - arm]);
                    note_arm(s0, s1, r);
                    note_arm(s1, s0, 1 - r);
                }
            }
        }
        const int e0 = eyeOfRow.count(out.rows[0][0][0]) ? eyeOfRow[out.rows[0][0][0]] : -1;
        const int e1 = eyeOfRow.count(out.rows[1][0][0]) ? eyeOfRow[out.rows[1][0][0]] : -1;
        if (out.eyes == 2 && e0 >= 0 && e1 >= 0 && e0 != e1) {
            out.eyeOrder = "from SV_InstanceID & 1";
            if (e0 == 1) std::swap(out.rows[0], out.rows[1]);
        } else if (out.eyes == 2) {
            out.eyeOrder = "assumed (the lower rows the left eye: no instance-id branch traced)";
        } else {
            out.eyeOrder = "one projection for both eyes";
        }
        std::set<Row> px;
        component_rows(pos->id, 0, px);
        for (int eye = 0; eye < 2; ++eye) {
            int k = 0;
            for (const Row& r : px) {
                if (std::get<0>(r) != out.space || std::get<1>(r) != out.reg || k >= 4) continue;
                const long long row = std::get<2>(r);
                bool proj = false;
                for (int e2 = 0; e2 < 2; ++e2)
                    for (int c = 0; c < 3; ++c) proj = proj || out.rows[e2][0][c] == row;
                const auto it = eyeOfRow.find(row);
                if (!proj && it != eyeOfRow.end() && it->second == eye) out.view[eye][k++] = static_cast<int>(row);
            }
            out.viewRows[eye] = k;
        }
    }
    out.candidates = candidates;
    if (!out.found) out.why = "no output shares SV_Position's matrices but the last";
    return out;
}

IrEdit transform_ir(const std::string& ir, const Options& o, const std::string& linkedVsIr) {
    IrEdit r;
    Module m;
    m.load(ir);
    Entry e;
    if (!read_entry(m, e, r.error)) return r;
    if (o.transform == Transform::kNone) {
        r.ir = ir;
        return r;
    }
    if (m.has("%sq.")) {
        r.error = "already rewritten (%sq. values present)";
        return r;
    }
    Body body;
    if (!find_body(m, e, body, r.error)) return r;
    const bool vs = e.stage == "vs", ps = e.stage == "ps";
    if ((o.transform == Transform::kPixelFocusToEye) != ps || (o.transform != Transform::kPixelFocusToEye && !vs)) {
        r.error = "a " + e.stage + " shader for this transform";
        return r;
    }
    if (m.has("@dx.op.viewID.")) {
        r.error = "the shader reads SV_ViewID (view instancing)";
        return r;
    }
    Edit edit;
    std::vector<std::string> prologue;
    Builder b(prologue);
    int rangeId = 0;
    Rows rows;

    const bool viewInst = o.transform == Transform::kStereoToQuadViewId;
    if (o.transform == Transform::kStereoToQuad || o.transform == Transform::kPerEyeToPair || viewInst) {
        const bool stereo = o.transform != Transform::kPerEyeToPair;
        if (viewInst && (o.focusFromFlag || o.arrayIndex)) {
            r.error =
                "view instancing takes the focus from SV_ViewID and the slice from the view instance location "
                "(focusFromFlag and arrayIndex don't apply)";
            return r;
        }
        if (viewInst && (e.smMajor < 6 || (e.smMajor == 6 && e.smMinor < 1))) {
            r.error = "SV_ViewID needs shader model 6.1 (the shader is " + std::to_string(e.smMajor) + "." +
                      std::to_string(e.smMinor) + ")";
            return r;
        }
        const Element* pos = find_kind(e.out, kKindPosition);
        const Element* vp = find_kind(e.out, kKindViewportIndex);
        const Element* inst = find_kind(e.in, kKindInstanceId);
        if (!pos) {
            r.error = "no SV_Position output";
            return r;
        }
        if (stereo && (!inst || !vp)) {
            r.error = !inst ? "not a stereo vertex shader: no SV_InstanceID input"
                            : "not a stereo vertex shader: no SV_ViewportArrayIndex output";
            return r;
        }
        if (!stereo && vp) {
            r.error = "writes SV_ViewportArrayIndex already (a stereo vertex shader?)";
            return r;
        }
        const int posId = pos->id;
        const int vpIdOld = vp ? vp->id : -1;
        int instId = inst ? inst->id : -1;
        if (!stereo && !inst && !o.focusFromFlag)
            add_element(m, e, true, "SV_InstanceID", kKindInstanceId, 0, next_free_row(e.in), 0, instId);
        int vpId = vpIdOld;
        if (!stereo) {
            add_element(m, e, false, "SV_ViewportArrayIndex", kKindViewportIndex, kInterpConstant, next_free_row(e.out),
                        0, vpId);
            or_shader_flags(m, e, kFlagViewportAndRtIndex);
        }
        int viewId = -1;
        // The view (0-3) as a plain output on a row free on both sides: the pixel shader reads it (view instancing:
        // none, the pixel shader reads SV_ViewID itself).
        if (o.viewOutput && !viewInst) {
            add_element(m, e, false, kViewSemantic, 0, kInterpConstant, std::max(o.viewRow, next_free_row(e.out)), 0,
                        viewId);
        }
        int rtId = -1;
        if (o.arrayIndex) {  // the focus views in the targets' second array slice
            if (find_kind(e.out, kKindRenderTargetArrayIndex)) {
                r.error = "writes SV_RenderTargetArrayIndex already";
                return r;
            }
            add_element(m, e, false, "SV_RenderTargetArrayIndex", kKindRenderTargetArrayIndex, kInterpConstant,
                        next_free_row(e.out), 0, rtId);
            or_shader_flags(m, e, kFlagViewportAndRtIndex);
        }
        if (!add_remap_cbuffer(m, e, o, rangeId, r.error)) return r;
        if (!check_valver(m, o, r.notes, r.error)) return r;

        std::vector<int> rowList = stereo ? std::vector<int>{0, 1} : std::vector<int>{0};
        if (o.focusFromFlag) rowList.push_back(kFlagRow);
        emit_cbuffer(b, e, o, rangeId, rowList, rows);
        // (the instance is read only where it says the eye or the original id: a per-eye shader with the focus from
        // the flag reads none, and an unused loadInput declaration fails validation)
        const bool readsInstance = instId >= 0 && (stereo || !o.focusFromFlag);
        const std::string raw = !readsInstance
                                    ? std::string()
                                    : b.emit("raw", "call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                                                        std::to_string(instId) + ", i32 0, i8 0, i32 undef)");
        std::string id, focusI, right, eyeI;
        if (viewInst) {  // view 1 = the focus views; the game's instances and its own code stay as they are
            const std::string vid = b.emit("vid", "call i32 @dx.op.viewID.i32(i32 138)");
            const std::string on = b.emit("on", "icmp ne i32 " + vid + ", 0");
            focusI = b.emit("focusi", "zext i1 " + on + " to i32");
            eyeI = b.emit("eye", "and i32 " + raw + ", 1");
            right = b.emit("right", "icmp ne i32 " + eyeI + ", 0");
        } else if (o.focusFromFlag) {  // the draw is made twice: the pass says which; the instances stay the game's
            const std::string on = b.emit("on", "fcmp une float " + rows.v[kFlagRow][0] + ", 0.000000e+00");
            focusI = b.emit("focusi", "zext i1 " + on + " to i32");
            if (stereo) {
                eyeI = b.emit("eye", "and i32 " + raw + ", 1");
                right = b.emit("right", "icmp ne i32 " + eyeI + ", 0");
            }
        } else if (stereo) {
            // Instance doubling: focus in bit 0, the game's own id above it, so a per-instance element whose step rate
            // the twin's input layout doubles fetches what the game's instance fetched.
            id = b.emit("id", "lshr i32 " + raw + ", 1");
            focusI = b.emit("focusi", "and i32 " + raw + ", 1");
            eyeI = b.emit("eye", "and i32 " + id + ", 1");
            right = b.emit("right", "icmp ne i32 " + eyeI + ", 0");
        } else {
            id = b.emit("id", "lshr i32 " + raw + ", 1");
            focusI = b.emit("focusi", "and i32 " + raw + ", 1");
        }
        const std::string focus = b.emit("focus", "icmp ne i32 " + focusI + ", 0");
        std::string sel[4];  // scale.x, scale.y, offset.x, offset.y for this instance's eye
        for (int c = 0; c < 4; ++c)
            sel[c] = stereo
                         ? b.emit("sel", "select i1 " + right + ", float " + rows.v[1][c] + ", float " + rows.v[0][c])
                         : rows.v[0][c];

        int loads = 0;
        if (inst && !o.focusFromFlag && !viewInst &&
            !replace_loads(m, body, instId, "dx.op.loadInput.i32", edit, {{0, "or i32 " + id + ", 0"}}, loads, r.error))
            return r;
        if (viewId >= 0) {
            const std::string view =
                stereo ? b.emit("view", "or i32 " + b.emit("view", "shl i32 " + focusI + ", 1") + ", " + eyeI) : focusI;
            for (size_t i = body.begin; i < body.end; ++i)
                if (trim(m.lines[i]) == "ret void")
                    edit.before[i].push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(viewId) +
                                             ", i32 0, i8 0, i32 " + view + ")");
        }
        if (rtId >= 0)
            for (size_t i = body.begin; i < body.end; ++i)
                if (trim(m.lines[i]) == "ret void")
                    edit.before[i].push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(rtId) +
                                             ", i32 0, i8 0, i32 " + focusI + ")");
        int vpStores = 0;
        if (stereo) {
            const std::string add2 = viewInst ? std::string() : b.emit("vpadd", "shl i32 " + focusI + ", 1");
            for (size_t i = body.begin; i < body.end; ++i) {
                const auto c = parse_call(m.lines[i], "dx.op.storeOutput.");
                if (!c || c->args.size() != 5 || int_of(c->args[1]).value_or(-1) != vpId) continue;
                if (c->fn != "dx.op.storeOutput.i32") {
                    r.error = "SV_ViewportArrayIndex stored as " + c->fn;
                    return r;
                }
                if (viewInst) {  // (the view instance location adds the focus viewports' offset: left as stored)
                    ++vpStores;
                    continue;
                }
                const std::string v = b.tmp("vp");
                edit.replace[i] = c->indent + v + " = add i32 " + value_of(c->args[4]) + ", " + add2 + "\n" +
                                  c->indent + "call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(vpId) +
                                  ", i32 0, i8 0, i32 " + v + ")" + c->tail;
                ++vpStores;
            }
            if (!vpStores) {
                r.error = "SV_ViewportArrayIndex is never stored";
                return r;
            }
        } else {
            for (size_t i = body.begin; i < body.end; ++i) {
                if (trim(m.lines[i]) == "ret void") {
                    edit.before[i].push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(vpId) +
                                             ", i32 0, i8 0, i32 " + focusI + ")");
                    ++vpStores;
                }
            }
        }
        int remapped = 0;
        if (!remap_position_stores(
                m, body, posId, edit,
                [&](std::vector<std::string>& lines, int col, const std::string& v, const std::string& w) {
                    return remap_component(lines, b, focus, sel[col], sel[2 + col], v, w);
                },
                remapped, r.error))
            return r;
        if (!remapped) {
            r.error = "SV_Position.x/y are never stored";
            return r;
        }
        if (viewInst) or_shader_flags(m, e, kFlagViewId);
        add_declarations(m, e, readsInstance, false, true, true, viewInst);
        char notes[200];
        std::snprintf(notes, sizeof(notes),
                      "%s%s%s: instance reads %d, viewport stores %d, position stores remapped %d; ",
                      viewInst ? "stereo->quad by view instancing (focus = SV_ViewID)"
                      : stereo ? "stereo->quad"
                               : "per-eye->pair",
                      o.focusFromFlag ? " (focus from the pass flag)" : "",
                      rtId >= 0 ? " (focus in array slice 1)" : "", loads, vpStores, remapped);
        r.notes += notes;
    } else {  // kPixelFocusToEye
        const Element* pos = find_kind(e.in, kKindPosition);
        bool readsXy = false;
        if (pos) {
            for (size_t i = body.begin; i < body.end && !readsXy; ++i) {
                const auto c = parse_call(m.lines[i], "dx.op.loadInput.");
                readsXy = c && c->args.size() == 5 && int_of(c->args[1]).value_or(-1) == pos->id &&
                          int_of(c->args[3]).value_or(9) < 2;
            }
        }
        // The linked vertex shader reads SV_ViewID (a view-instanced twin): so does this one.
        const bool viewIdVs = linkedVsIr.find("@dx.op.viewID.") != std::string::npos;
        if (viewIdVs && (e.smMajor < 6 || (e.smMajor == 6 && e.smMinor < 1))) {
            r.error = "behind a view-instanced twin SV_ViewID is read, which needs shader model 6.1 (the shader is " +
                      std::to_string(e.smMajor) + "." + std::to_string(e.smMinor) + ")";
            return r;
        }
        if (!readsXy) {
            r.ir = ir;
            r.notes = "no SV_Position.xy read: unchanged";
            return r;
        }
        if (uses_eval_of(m, body, pos->id)) {
            r.error = "SV_Position read through an eval/attributeAtVertex op";
            return r;
        }
        const int posId = pos->id;
        const Element* vp = viewIdVs ? nullptr : find_kind(e.in, kKindViewportIndex);
        int vpId = vp ? vp->id : -1;
        bool viaView = false;
        if (!vp && !viewIdVs &&
            !linkedVsIr.empty()) {  // the linked twin's SQVFR_VIEW, at its row (its SV_ViewportArrayIndex's register
                                    // may hold a value the rasterizer makes in this pixel shader: SV_IsFrontFace)
            Module vm;
            vm.load(linkedVsIr);
            Entry ve;
            std::string err;
            if (read_entry(vm, ve, err)) {
                for (const Element& out : ve.out) {
                    if (out.name != kViewSemantic) continue;
                    if (occupies(e.in, out.row, out.col)) {
                        r.error =
                            "the pixel shader's input already uses the view's register " + std::to_string(out.row);
                        return r;
                    }
                    add_element(m, e, true, kViewSemantic, 0, kInterpConstant, out.row, out.col, vpId);
                    viaView = true;
                    break;
                }
            }
        }
        if (!vp && !viaView && !viewIdVs) {
            int row = next_free_row(e.in), col = 0;
            if (!linkedVsIr.empty()) {
                Module vm;
                vm.load(linkedVsIr);
                Entry ve;
                std::string err;
                if (!read_entry(vm, ve, err)) {
                    r.error = "the linked vertex shader: " + err;
                    return r;
                }
                const Element* out = find_kind(ve.out, kKindViewportIndex);
                if (!out) {
                    r.error = "the linked vertex shader writes no SV_ViewportArrayIndex";
                    return r;
                }
                row = out->row;
                col = out->col;
            }
            if (occupies(e.in, row, col)) {
                r.error = "the pixel shader's input already uses SV_ViewportArrayIndex's register " +
                          std::to_string(row) + "." + std::to_string(col);
                return r;
            }
            add_element(m, e, true, "SV_ViewportArrayIndex", kKindViewportIndex, kInterpConstant, row, col, vpId);
        }
        if (!add_remap_cbuffer(m, e, o, rangeId, r.error)) return r;
        if (!check_valver(m, o, r.notes, r.error)) return r;
        std::string focus, right;
        if (viewIdVs) {
            // Behind a view-instanced twin: view 1 (SV_ViewID != 0) is the focus views, the right one from row 3.z's x
            // on (its left edge in slice 1). No signature element added: the pixel shader's inputs stay the game's
            // (D3D12 refused a view-instanced pipeline whose pixel shader read an added SQVFR_VIEW, on WARP).
            emit_cbuffer(b, e, o, rangeId, {2, 3, 4, 5}, rows);
            const std::string vid = b.emit("vid", "call i32 @dx.op.viewID.i32(i32 138)");
            focus = b.emit("focus", "icmp ne i32 " + vid + ", 0");
            const std::string x = b.emit("px", "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(posId) +
                                                   ", i32 0, i8 0, i32 undef)");
            right = b.emit("right", "fcmp oge float " + x + ", " + rows.v[3][2]);
        } else {
            const std::string index = b.emit("vpi", "call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(vpId) +
                                                        ", i32 0, i8 0, i32 undef)");
            focus = b.emit("focus", "icmp uge i32 " + index + ", " + std::to_string(o.firstFocusViewport));
            const std::string eyeI = b.emit("eyei", "sub i32 " + index + ", " + std::to_string(o.firstFocusViewport));
            right = b.emit("right", "icmp eq i32 " + eyeI + ", 1");
            emit_cbuffer(b, e, o, rangeId, {2, 3, 4, 5}, rows);
        }
        std::map<int, std::string> byCol;
        for (int c = 0; c < 2; ++c) {
            const std::string p = b.emit("p", "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(posId) +
                                                  ", i32 0, i8 " + std::to_string(c) + ", i32 undef)");
            const std::string fo =
                b.emit("fo", "select i1 " + right + ", float " + rows.v[4][c] + ", float " + rows.v[2][c]);
            const std::string eo =
                b.emit("eo", "select i1 " + right + ", float " + rows.v[4][2 + c] + ", float " + rows.v[2][2 + c]);
            const std::string inv =
                b.emit("inv", "select i1 " + right + ", float " + rows.v[5][c] + ", float " + rows.v[3][c]);
            const std::string d = b.emit("d", "fsub float " + p + ", " + fo);
            const std::string s = b.emit("s", "fmul float " + d + ", " + inv);
            const std::string mapped = b.emit("m", "fadd float " + eo + ", " + s);
            const std::string v = b.emit("pos", "select i1 " + focus + ", float " + mapped + ", float " + p);
            byCol[c] = "fadd float " + v + ", -0.000000e+00";
        }
        int loads = 0;
        if (!replace_loads(m, body, posId, "dx.op.loadInput.f32", edit, byCol, loads, r.error)) return r;
        if (viewIdVs) or_shader_flags(m, e, kFlagViewId);
        add_declarations(m, e, !viewIdVs, true, false, false, viewIdVs);
        char notes[240];
        std::snprintf(notes, sizeof(notes), "pixel focus->eye: SV_Position.xy reads %d, view %s (element %d); ", loads,
                      viewIdVs  ? "from SV_ViewID, the eye from row 3.z"
                      : vp      ? "SV_ViewportArrayIndex read already"
                      : viaView ? "from the twin's SQVFR_VIEW"
                                : "SV_ViewportArrayIndex added",
                      vpId);
        r.notes += notes;
    }
    // add_declarations inserted lines above the body: shift the edits' line numbers to match.
    Body moved;
    if (!find_body(m, e, moved, r.error)) return r;
    const size_t shift = moved.begin - body.begin;
    Edit shifted;
    for (auto& [line, v] : edit.before) shifted.before[line + shift] = v;
    for (auto& [line, v] : edit.after) shifted.after[line + shift] = v;
    for (auto& [line, v] : edit.replace) shifted.replace[line + shift] = v;
    r.ir = apply(m, moved, shifted, prologue);
    r.changed = true;
    return r;
}

// ---- dxcompiler.dll and dxil.dll ----

namespace {

struct Dxc {
    std::once_flag once;
    DxcStatus status;
    HMODULE compiler = nullptr, validator = nullptr;
    DxcCreateInstanceProc compilerCreate = nullptr, validatorCreate = nullptr;
};
Dxc& dxc() {
    static Dxc d;
    return d;
}

std::wstring windows_sdk_bin() {
    wchar_t root[MAX_PATH] = {};
    DWORD size = sizeof(root);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10",
                     RRF_RT_REG_SZ, nullptr, root, &size) != ERROR_SUCCESS)
        return {};
    std::error_code ec;
    std::filesystem::path best;
    for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(root) / L"bin", ec)) {
        const std::filesystem::path x64 = entry.path() / L"x64";
        if (entry.path().filename().wstring().rfind(L"10.", 0) == 0 &&
            std::filesystem::exists(x64 / L"dxcompiler.dll", ec) &&
            (best.empty() || entry.path().filename().wstring() > best.parent_path().filename().wstring()))
            best = x64;
    }
    return best.wstring();
}

bool try_folder(Dxc& d, const std::wstring& folder) {
    if (folder.empty()) return false;
    const std::filesystem::path dir(folder);
    std::error_code ec;
    if (!std::filesystem::exists(dir / L"dxcompiler.dll", ec)) return false;
    // dxil.dll first, by its full path: dxcompiler then finds the one already loaded.
    if (std::filesystem::exists(dir / L"dxil.dll", ec))
        d.validator = LoadLibraryExW((dir / L"dxil.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    d.compiler = LoadLibraryExW((dir / L"dxcompiler.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!d.compiler) return false;
    d.compilerCreate = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(d.compiler, "DxcCreateInstance"));
    if (d.validator)
        d.validatorCreate = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(d.validator, "DxcCreateInstance"));
    d.status.folder = folder;
    return d.compilerCreate != nullptr;
}

std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}

ComPtr<IDxcBlobEncoding> blob_of(const void* data, size_t size, UINT codePage) {
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcBlobEncoding> blob;
    if (!dxc().compilerCreate || FAILED(dxc().compilerCreate(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
        FAILED(utils->CreateBlob(data, static_cast<UINT32>(size), codePage, &blob)))
        return nullptr;
    return blob;
}

std::string error_text(IDxcOperationResult* result) {
    ComPtr<IDxcBlobEncoding> errors;
    if (!result || FAILED(result->GetErrorBuffer(&errors)) || !errors || !errors->GetBufferSize()) return "?";
    std::string s(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
    while (!s.empty() && (s.back() == '\0' || s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

// Validates `container` (signing it in place when `sign`): empty on success, else the validator's message.
std::string validate(std::vector<uint8_t>& container, bool sign, bool& ran) {
    ran = false;
    Dxc& d = dxc();
    ComPtr<IDxcValidator> validator;
    if (!d.validatorCreate || FAILED(d.validatorCreate(CLSID_DxcValidator, IID_PPV_ARGS(&validator))))
        return "no dxil.dll validator";
    ComPtr<IDxcBlobEncoding> blob = blob_of(container.data(), container.size(), DXC_CP_ACP);
    if (!blob) return "no blob";
    ComPtr<IDxcOperationResult> result;
    HRESULT status = E_FAIL;
    if (FAILED(validator->Validate(blob.Get(), sign ? DxcValidatorFlags_InPlaceEdit : DxcValidatorFlags_Default,
                                   &result)) ||
        !result || FAILED(result->GetStatus(&status)))
        return "the validator didn't run";
    ran = true;
    if (FAILED(status)) return error_text(result.Get());
    if (sign) std::memcpy(container.data(), blob->GetBufferPointer(), container.size());
    return {};
}

// The DXIL part's bitcode (past its program and bitcode headers), null when the container has none.
const uint8_t* dxil_bitcode(const std::vector<uint8_t>& c, size_t& size) {
    uint32_t count = 0;
    if (c.size() < 32) return nullptr;
    std::memcpy(&count, c.data() + 28, 4);
    for (uint32_t i = 0; i < count && 32 + i * 4 + 4 <= c.size(); ++i) {
        uint32_t off = 0, partSize = 0, bcOffset = 0, bcSize = 0;
        std::memcpy(&off, c.data() + 32 + i * 4, 4);
        if (off + 8 + 24 > c.size() || std::memcmp(c.data() + off, "DXIL", 4) != 0) continue;
        std::memcpy(&partSize, c.data() + off + 4, 4);
        const size_t program = off + 8;  // DxilProgramHeader: version, size, then the bitcode header ("DXIL", ...)
        std::memcpy(&bcOffset, c.data() + program + 16, 4);
        std::memcpy(&bcSize, c.data() + program + 20, 4);
        if (program + 8 + bcOffset + bcSize > c.size() || 8 + bcOffset + bcSize > partSize) return nullptr;
        size = bcSize;
        return c.data() + program + 8 + bcOffset;
    }
    return nullptr;
}

// SV_ViewID's dependence tables (dx.viewIdState, which PSV0 carries to the runtime and the driver: the outputs that
// differ per view) computed again by DXC's own pass on the edited module, and the container assembled from it. Without
// it the tables keep the original shader's "no output depends on SV_ViewID".
bool refresh_view_id_state(std::vector<uint8_t>& container, std::string& error) {
    size_t size = 0;
    const uint8_t* bitcode = dxil_bitcode(container, size);
    ComPtr<IDxcOptimizer> optimizer;
    ComPtr<IDxcAssembler> assembler;
    if (!bitcode || FAILED(dxc().compilerCreate(CLSID_DxcOptimizer, IID_PPV_ARGS(&optimizer))) ||
        FAILED(dxc().compilerCreate(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler)))) {
        error = "no DXIL part, or no optimizer/assembler in dxcompiler.dll";
        return false;
    }
    ComPtr<IDxcBlobEncoding> in = blob_of(bitcode, size, DXC_CP_ACP);
    LPCWSTR passes[] = {L"-viewid-state", L"-hlsl-dxilemit"};
    ComPtr<IDxcBlob> module;
    ComPtr<IDxcBlobEncoding> text;
    if (!in || FAILED(optimizer->RunOptimizer(in.Get(), passes, 2, &module, &text)) || !module) {
        error = "DXC's viewid-state pass failed";
        return false;
    }
    ComPtr<IDxcOperationResult> assembled;
    HRESULT status = E_FAIL;
    ComPtr<IDxcBlob> out;
    if (FAILED(assembler->AssembleToContainer(module.Get(), &assembled)) || !assembled ||
        FAILED(assembled->GetStatus(&status)) || FAILED(status) || FAILED(assembled->GetResult(&out)) || !out) {
        error = "assembling after the viewid-state pass failed: " + error_text(assembled.Get());
        return false;
    }
    container.assign(static_cast<const uint8_t*>(out->GetBufferPointer()),
                     static_cast<const uint8_t*>(out->GetBufferPointer()) + out->GetBufferSize());
    return true;
}

}  // namespace

const DxcStatus& dxc_load(const wchar_t* folder) {
    Dxc& d = dxc();
    std::call_once(d.once, [&] {
        wchar_t env[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_DXC_DIR", env, MAX_PATH);
        const std::wstring tries[] = {folder ? std::wstring(folder) : std::wstring(),
                                      n && n < MAX_PATH ? std::wstring(env) : std::wstring(), core_directory(),
                                      windows_sdk_bin()};
        for (const std::wstring& t : tries)
            if (try_folder(d, t)) break;
        d.status.compiler = d.compilerCreate != nullptr;
        if (d.validatorCreate) {
            ComPtr<IDxcValidator> v;
            ComPtr<IDxcVersionInfo> info;
            if (SUCCEEDED(d.validatorCreate(CLSID_DxcValidator, IID_PPV_ARGS(&v))) && SUCCEEDED(v.As(&info))) {
                UINT32 major = 0, minor = 0;
                info->GetVersion(&major, &minor);
                d.status.validator = true;
                d.status.validatorMajor = major;
                d.status.validatorMinor = minor;
            }
        }
        if (!d.status.compiler) {
            d.status.error = "no dxcompiler.dll (SIM_QVFR_DXC_DIR, the core's folder, the Windows SDK)";
            log_line(
                "dxil rewrite: no dxcompiler.dll found (SIM_QVFR_DXC_DIR, the core's folder, the Windows SDK): "
                "rewrites off");
            return;
        }
        logf("dxil rewrite: dxcompiler.dll from %s; validator %s", narrow(d.status.folder).c_str(),
             d.status.validator ? ("dxil.dll " + std::to_string(d.status.validatorMajor) + "." +
                                   std::to_string(d.status.validatorMinor))
                                      .c_str()
                                : "none (only the BYPASS hash, unvalidated)");
    });
    return d.status;
}

bool signature_free_rows(const uint8_t* data, size_t size, int& inputs, int& outputs) {
    const std::string ir = disassemble(data, size);
    Module m;
    m.load(ir);
    Entry e;
    std::string error;
    if (ir.empty() || !read_entry(m, e, error)) return false;
    inputs = next_free_row(e.in);
    outputs = next_free_row(e.out);
    return true;
}

bool is_dxil_container(const uint8_t* data, size_t size) {
    if (!data || size < 32 || std::memcmp(data, "DXBC", 4) != 0) return false;
    uint32_t count = 0;
    std::memcpy(&count, data + 28, 4);
    for (uint32_t i = 0; i < count && 32 + i * 4 + 4 <= size; ++i) {
        uint32_t off = 0;
        std::memcpy(&off, data + 32 + i * 4, 4);
        if (off + 8 <= size && std::memcmp(data + off, "DXIL", 4) == 0) return true;
    }
    return false;
}

void stamp_bypass(std::vector<uint8_t>& container) {
    if (container.size() >= 20) std::memset(container.data() + 4, 0x01, 16);
}

std::string disassemble(const uint8_t* data, size_t size, std::string* error) {
    if (!dxc_load().compiler) {
        if (error) *error = dxc_load().error;
        return {};
    }
    ComPtr<IDxcCompiler> compiler;
    ComPtr<IDxcBlobEncoding> text;
    ComPtr<IDxcBlobEncoding> blob = blob_of(data, size, DXC_CP_ACP);
    if (!blob || FAILED(dxc().compilerCreate(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) ||
        FAILED(compiler->Disassemble(blob.Get(), &text)) || !text) {
        if (error) *error = "Disassemble failed";
        return {};
    }
    std::string s(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
    while (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}

Result rewrite(const uint8_t* data, size_t size, const Options& o) {
    Result r;
    if (!is_dxil_container(data, size)) {
        r.error = "not a DXIL container";
        return r;
    }
    const std::string ir = disassemble(data, size, &r.error);
    if (ir.empty()) return r;
    std::string linked;
    if (o.linkedVs && o.linkedVsSize) linked = disassemble(o.linkedVs, o.linkedVsSize, &r.error);
    IrEdit edit = transform_ir(ir, o, linked);
    {
        Module m;
        m.load(ir);
        Entry e;
        std::string ignored;
        if (read_entry(m, e, ignored)) r.stage = e.stage;
    }
    r.notes = edit.notes;
    if (!edit.error.empty()) {
        r.error = edit.error;
        logd("dxil rewrite: %s refused: %s", r.stage.c_str(), r.error.c_str());
        return r;
    }
    r.changed = edit.changed;
    if (o.transform != Transform::kNone && !edit.changed) {
        r.container.assign(data, data + size);
        return r;
    }
    ComPtr<IDxcAssembler> assembler;
    ComPtr<IDxcOperationResult> assembled;
    ComPtr<IDxcBlobEncoding> text = blob_of(edit.ir.data(), edit.ir.size(), DXC_CP_UTF8);
    HRESULT status = E_FAIL;
    ComPtr<IDxcBlob> out;
    if (!text || FAILED(dxc().compilerCreate(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler))) ||
        FAILED(assembler->AssembleToContainer(text.Get(), &assembled)) || !assembled ||
        FAILED(assembled->GetStatus(&status)) || FAILED(status) || FAILED(assembled->GetResult(&out)) || !out) {
        r.error = "assembling failed: " + error_text(assembled.Get());
        logd("dxil rewrite: %s assembling failed: %s", r.stage.c_str(), r.error.c_str());
        return r;
    }
    r.container.assign(static_cast<const uint8_t*>(out->GetBufferPointer()),
                       static_cast<const uint8_t*>(out->GetBufferPointer()) + out->GetBufferSize());
    // A shader that reads SV_ViewID now, or one linked behind it: its view-ID tables from the edited code.
    if ((o.transform == Transform::kStereoToQuadViewId ||
         (o.transform == Transform::kPixelFocusToEye && linked.find("@dx.op.viewID.") != std::string::npos)) &&
        !refresh_view_id_state(r.container, r.error)) {
        r.container.clear();
        logd("dxil rewrite: %s view-ID tables not computed: %s", r.stage.c_str(), r.error.c_str());
        return r;
    }
    if (o.transform == Transform::kStereoToQuadViewId) r.notes += "view-ID tables computed by DXC; ";
    bool ran = false;
    const std::string invalid = validate(r.container, o.hash == Hash::kValidator, ran);
    r.validated = ran && invalid.empty();
    if (o.hash == Hash::kValidator && !r.validated) {
        r.error = "validation: " + invalid;
        r.container.clear();
        logd("dxil rewrite: %s not valid: %s", r.stage.c_str(), r.error.c_str());
        return r;
    }
    if (o.hash == Hash::kBypass) {
        if (ran && !invalid.empty()) {
            r.error = "validation: " + invalid;
            r.container.clear();
            return r;
        }
        stamp_bypass(r.container);
    }
    logd("dxil rewrite: %s -> ok (%s, %zu -> %zu bytes): %s", r.stage.c_str(),
         r.validated ? (o.hash == Hash::kBypass ? "validated, BYPASS hash" : "validated and signed")
                     : "BYPASS hash, not validated",
         size, r.container.size(), r.notes.c_str());
    return r;
}

std::vector<uint8_t> compile_hlsl(const std::string& source, const std::vector<std::wstring>& args,
                                  std::string* error) {
    if (!dxc_load().compiler) {
        if (error) *error = dxc_load().error;
        return {};
    }
    ComPtr<IDxcCompiler3> compiler;
    if (FAILED(dxc().compilerCreate(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        if (error) *error = "no IDxcCompiler3";
        return {};
    }
    std::vector<LPCWSTR> argv;
    for (const std::wstring& a : args) argv.push_back(a.c_str());
    const DxcBuffer buffer{source.data(), source.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    HRESULT status = E_FAIL;
    ComPtr<IDxcBlob> object;
    if (FAILED(compiler->Compile(&buffer, argv.data(), static_cast<UINT32>(argv.size()), nullptr,
                                 IID_PPV_ARGS(&result))) ||
        !result || FAILED(result->GetStatus(&status)) || FAILED(status) || FAILED(result->GetResult(&object)) ||
        !object) {
        if (error) *error = error_text(result.Get());
        return {};
    }
    const auto* p = static_cast<const uint8_t*>(object->GetBufferPointer());
    return std::vector<uint8_t>(p, p + object->GetBufferSize());
}

}  // namespace simqvfr::dxil
