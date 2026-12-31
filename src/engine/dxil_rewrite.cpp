// DXIL edits by signature semantics (dxil_rewrite.h). The IR is DXC's disassembly: LLVM 3.7 text with the signatures,
// resources and shader flags as metadata (DxilMetadataHelper.cpp's layouts). Our values are named %sq.* so the
// module's numbered values keep their numbers; the edits add lines and rewrite metadata nodes, nothing else.
#include "engine/dxil_rewrite.h"
#include "engine/dxc_files.h"
#include "engine/dxil_sky.h"
#include "engine/dxil_tiles.h"

#include <windows.h>
#include <ole2.h>  // (IUnknown, IStream, BSTR: WIN32_LEAN_AND_MEAN leaves them out)
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <iterator>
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

// The remap rows a shader declares: row 7 too behind the focus screen masks' rules.
uint32_t declared_rows(const Options& o) {
    if (o.transform != Transform::kPixelFocusToEye) return kRemapRows;
    // (a producer: row 15.zw too; screen tiles: 15.xy)
    return o.screenMasks || o.maskProducer || o.screenTiles || o.screenReads || o.skyEye || o.volumeTaps ? kMaskRows
                                                                                                         : kRemapRows;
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
                    "i32 " + std::to_string(o.reg), "i32 1", "i32 " + std::to_string(declared_rows(o) * 16), "null"});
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
    std::string v[kMaskRows][4];  // (rows 7-15: the focus screen masks' only)
};

void emit_cbuffer(Builder& b, const Entry& e, const Options& o, int rangeId, const std::vector<int>& rows, Rows& out) {
    std::string handle;
    if (e.smMajor > 6 || (e.smMajor == 6 && e.smMinor >= 6)) {
        const std::string bind =
            b.emit("cbb", "call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                              std::to_string(o.reg) + ", i32 " + std::to_string(o.reg) + ", i32 " +
                              std::to_string(o.space) + ", i8 2 }, i32 " + std::to_string(o.reg) + ", i1 false)");
        handle = b.emit("cb", "call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + bind +
                                  ", %dx.types.ResourceProperties { i32 13, i32 " +
                                  std::to_string(declared_rows(o) * 16) + " })");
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
                      bool viewId = false, uint32_t remapRows = kRemapRows,
                      const std::vector<std::string>& moreTypes = {}, const std::vector<std::string>& moreDecls = {}) {
    std::vector<std::string> types = moreTypes, decls = moreDecls;
    types.insert(types.begin(), "%sq.QuadRemap = type { [" + std::to_string(remapRows) + " x <4 x float>] }");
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

// ---- focus screen masks: the function's values, traced by structure ----

// One instruction's right-hand side: its opcode (a call: "call" and its dx.op name) and its operands' values (the last
// word of each: "%12", "0", "undef", "2.000000e+00").
struct Inst {
    std::string op, fn;
    std::vector<std::string> args;
};
std::string last_word_of(const std::string& a) {
    const std::string t = trim(a);
    const size_t k = t.rfind(' ');
    return k == std::string::npos ? t : t.substr(k + 1);
}
Inst parse_inst(const std::string& rhsIn) {
    Inst in;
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
            if (rest[close] == '(')
                ++depth;
            else if (rest[close] == ')' && --depth == 0)
                break;
        }
        for (const std::string& a : split_top(rest.substr(open + 1, close - open - 1)))
            in.args.push_back(last_word_of(a));
        return in;
    }
    static const char* const kFlags[] = {"fast", "nnan",    "ninf", "nsz", "arcp", "contract",
                                         "afn",  "reassoc", "nuw",  "nsw", "exact"};
    for (bool again = true; again;) {
        again = false;
        for (const char* f : kFlags)
            if (starts_with(rest, (std::string(f) + " ").c_str())) {
                rest = rest.substr(std::strlen(f) + 1);
                again = true;
            }
    }
    if (const size_t md = rest.find(", !"); md != std::string::npos) rest = rest.substr(0, md);
    for (const std::string& a : split_top(rest)) in.args.push_back(last_word_of(a));
    return in;
}
bool is_literal(const std::string& v) {
    return !v.empty() && v[0] != '%';
}
bool float_is(const std::string& v, double x) {
    if (!is_literal(v)) return false;
    char* end = nullptr;
    const double d = v.rfind("0x", 0) == 0 ? std::nan("") : std::strtod(v.c_str(), &end);
    return end && *end == 0 && d == x;
}

// The entry function's values: each one's defining line.
struct Fn {
    const Module& m;
    std::map<std::string, size_t> def;
    Fn(const Module& mm, const Body& b) : m(mm) {
        for (size_t i = b.begin; i < b.end; ++i) {
            const std::string t = trim(m.lines[i]);
            if (t.size() < 2 || t[0] != '%') continue;
            const size_t eq = t.find(" = ");
            if (eq != std::string::npos) def[t.substr(0, eq)] = i;
        }
    }
    std::optional<Inst> inst(const std::string& v) const {
        const auto it = def.find(v);
        if (it == def.end()) return std::nullopt;
        const std::string t = trim(m.lines[it->second]);
        return parse_inst(t.substr(t.find(" = ") + 3));
    }
};

// A resource range's binding from the module's resources (class 0 SRV, 1 UAV, 2 CBV, 3 sampler; createHandle's ids).
bool range_binding(const Module& m, const Entry& e, int cls, long long rangeId, uint32_t& space, uint32_t& lower,
                   long long& count) {
    const int res = ref_of(e.entry.ops[3]);
    const auto lists = res >= 0 ? m.node(res) : std::nullopt;
    if (!lists || lists->ops.size() != 4) return false;
    const int l = ref_of(lists->ops[static_cast<size_t>(cls)]);
    const auto list = l >= 0 ? m.node(l) : std::nullopt;
    if (!list) return false;
    for (const std::string& r : list->ops) {
        const auto t = m.node(ref_of(r));
        if (!t || t->ops.size() < 6 || int_of(t->ops[0]).value_or(-1) != rangeId) continue;
        space = static_cast<uint32_t>(int_of(t->ops[3]).value_or(0));
        lower = static_cast<uint32_t>(int_of(t->ops[4]).value_or(0));
        count = int_of(t->ops[5]).value_or(0);
        return true;
    }
    return false;
}

// A handle made by createHandle (SM 6.5 and older): class, range, index (a literal or a value).
struct HandleOf {
    long long cls = -1, range = -1;
    std::string index;
};
std::optional<HandleOf> handle_of(const Fn& fn, const std::string& v) {
    const auto h = fn.inst(v);
    if (!h || h->fn != "dx.op.createHandle" || h->args.size() != 5) return std::nullopt;
    HandleOf o;
    o.cls = int_of("i " + h->args[1]).value_or(-1);
    o.range = int_of("i " + h->args[2]).value_or(-1);
    o.index = h->args[3];
    return o;
}

bool is_sample_op(int op) {  // Sample, SampleBias, SampleLevel, SampleGrad, SampleCmp, SampleCmpLevelZero
    return op >= 60 && op <= 65;
}

// The blocks' labels by body line ("%0" the unnamed entry block, "%N" a numbered one, "%name" a named one).
std::vector<std::string> block_labels(const Module& m, const Body& body) {
    std::vector<std::string> at(m.lines.size());
    std::string cur = "%0";
    for (size_t i = body.begin; i < body.end; ++i) {
        const std::string& l = m.lines[i];
        if (starts_with(l, "; <label>:")) {
            const std::string n = l.substr(10, l.find_first_not_of("0123456789", 10) - 10);
            cur = "%" + n;
        } else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l.find(':') != std::string::npos &&
                   l.find(" = ") == std::string::npos) {
            cur = "%" + l.substr(0, l.find(':'));
        }
        at[i] = cur;
    }
    return at;
}

// A read whose index comes from a constant buffer (the bindless handle of a screen-space mask) at SV_Position / k.
struct MaskSite {
    size_t line = 0;
    std::string result, overload;
    int opcode = 0;
    std::string sampler, compare;
    std::string coordOp[2], k[2];
    bool posFirst[2] = {true, true};
    std::string index;  // the index as the constant buffer holds it (before the range base and the clamp)
    MaskRead read;
    std::vector<std::pair<size_t, int>> users;  // its extractvalue lines (components 0-3)
};

// A bindless handle's index traced to a constant-buffer value, with only the range's own first register
// (read.srvLower) added (once) and DXC's clamp (select of the value or 0 by a compare of it): its buffer and
// register.component into `read`, the value as the buffer holds it into `index`. Any other arithmetic: false.
bool cbuffer_index(const Module& m, const Entry& e, const Fn& fn, const std::string& handleIndex, MaskRead& read,
                   std::string& index) {
    std::string v = handleIndex;
    bool found = false, based = false;
    for (int depth = 0; depth < 8 && !found; ++depth) {
        const auto d = fn.inst(v);
        if (!d) break;
        if (d->op == "add" && d->args.size() == 2 && !based &&
            ((is_literal(d->args[1]) && std::atoll(d->args[1].c_str()) == read.srvLower) ||
             (is_literal(d->args[0]) && std::atoll(d->args[0].c_str()) == read.srvLower))) {
            v = is_literal(d->args[1]) ? d->args[0] : d->args[1];
            based = true;
        } else if (d->op == "select" && d->args.size() == 3 && !is_literal(d->args[1]) && d->args[2] == "0") {
            const auto cmp = fn.inst(d->args[0]);  // (DXC's clamp: a compare of the value itself)
            if (!cmp || cmp->op != "icmp" ||
                std::find(cmp->args.begin(), cmp->args.end(), d->args[1]) == cmp->args.end())
                break;
            v = d->args[1];
        } else if (d->op == "extractvalue" && d->args.size() == 2) {
            const auto load = fn.inst(d->args[0]);
            if (!load || load->fn != "dx.op.cbufferLoadLegacy.i32" || load->args.size() != 3 ||
                !is_literal(load->args[2]))
                break;
            const auto cb = handle_of(fn, load->args[1]);
            long long n = 0;
            if (!cb || cb->cls != 2 || !range_binding(m, e, 2, cb->range, read.cbSpace, read.cbReg, n)) break;
            read.reg = std::atoi(load->args[2].c_str());
            read.comp = std::atoi(d->args[1].c_str());
            index = v;
            found = true;
        } else {
            break;
        }
    }
    return found && (based || read.srvLower == 0);
}

// Every read of the shape; `skipped` says why a read of nearly that shape was left (the first few).
void find_mask_sites(const Module& m, const Entry& e, const Body& body, const Fn& fn, int posId,
                     std::vector<MaskSite>& out, std::string& skipped) {
    std::map<std::string, int> posCol;
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.loadInput.");
        if (c && c->args.size() == 5 && int_of(c->args[1]).value_or(-1) == posId && !c->lhs.empty())
            posCol[c->lhs] = static_cast<int>(int_of(c->args[3]).value_or(-1));
    }
    auto skip = [&](const char* why) {
        if (skipped.size() < 240) skipped += std::string(skipped.empty() ? "" : "; ") + why;
    };
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.sample");
        if (!c || c->args.size() < 11 || c->lhs.empty()) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        if (!is_sample_op(op)) continue;
        MaskSite s;
        s.line = i;
        s.result = c->lhs;
        s.opcode = op;
        s.overload = c->fn.substr(c->fn.rfind('.') + 1);
        s.sampler = last_word_of(c->args[2]);
        if (op >= 64) s.compare = last_word_of(c->args[10]);
        bool screen = true;
        for (int k = 0; k < 2 && screen; ++k) {
            const auto d = fn.inst(last_word_of(c->args[3 + static_cast<size_t>(k)]));
            screen = d && (d->op == "fdiv" || d->op == "fmul") && d->args.size() == 2;
            if (!screen) break;
            const auto a = posCol.find(d->args[0]), b = posCol.find(d->args[1]);
            if (a != posCol.end() && a->second == k) {
                s.k[k] = d->args[1];
                s.posFirst[k] = true;
            } else if (d->op == "fmul" && b != posCol.end() && b->second == k) {
                s.k[k] = d->args[0];
                s.posFirst[k] = false;
            } else {
                screen = false;
            }
            s.coordOp[k] = d->op;
        }
        if (!screen) continue;  // (not at SV_Position / k: not a screen-space read)
        if (last_word_of(c->args[5]) != "undef") {
            skip("a screen-space read of a texture that isn't 2D");
            continue;
        }
        if (s.overload != "f32") {
            skip("a screen-space read with a 16-bit result");
            continue;
        }
        const auto h = handle_of(fn, last_word_of(c->args[1]));
        if (!h || h->cls != 0 || is_literal(h->index)) {
            skip("a screen-space read through a fixed binding (not an index from a constant buffer)");
            continue;
        }
        long long count = 0;
        if (!range_binding(m, e, 0, h->range, s.read.srvSpace, s.read.srvLower, count) || count == 1) {
            skip("a screen-space read whose range isn't a bindless one");
            continue;
        }
        if (!cbuffer_index(m, e, fn, h->index, s.read, s.index)) {
            skip("a screen-space read whose index isn't a constant-buffer value plus its range's first register");
            continue;
        }
        s.read.slot = mask_slot(s.read.cbReg, s.read.reg, s.read.comp);
        // Its result read by component only (the selects below replace those reads).
        bool usersOk = true;
        for (size_t j = body.begin; j < body.end && usersOk; ++j) {
            if (j == i) continue;
            const std::string& l = m.lines[j];
            for (size_t at = l.find(s.result); at != std::string::npos; at = l.find(s.result, at + 1)) {
                const size_t after = at + s.result.size();
                if (after < l.size() && std::isdigit(static_cast<unsigned char>(l[after]))) continue;
                const std::string t = trim(l);
                const size_t eq = t.find(" = ");
                const Inst u = parse_inst(eq == std::string::npos ? t : t.substr(eq + 3));
                if (u.op != "extractvalue" || u.args.size() != 2 || u.args[0] != s.result) {
                    usersOk = false;
                    break;
                }
                const int comp = std::atoi(u.args[1].c_str());
                if (comp < 4) s.users.push_back({j, comp});
                break;
            }
        }
        if (!usersOk) {
            skip("a screen-space read whose result is used other than by component");
            continue;
        }
        out.push_back(std::move(s));
    }
}

// The mask producer's reads at eye-atlas UV: TEXCOORD x k + c (fmul then fadd, an FMad, or a plain fmul), x from one
// input's component 0 and y from its component 1.
struct TexcoordReads {
    std::map<std::string, std::pair<int, int>> tc;  // TEXCOORD loads: value -> (element, component)
    struct Read {
        size_t line = 0;
        std::string coord[2];
        HandleOf handle;
        std::string result;
    };
    std::vector<Read> reads;                 // at eye-atlas UV
    std::vector<uint32_t> mapped, unmapped;  // fixed SRV bindings (space << 16 | register) read there, and elsewhere
    int bindlessUv = 0;                      // reads at eye-atlas UV through a bindless handle (never remade)
    // Why the producer's reads can't all be mapped (empty: they can): a binding also read at another coordinate or
    // with a texel offset (its slice 1 would be read at the eye's place), a bindless read at eye-atlas UV.
    std::string conflict() const {
        std::string why;
        for (const uint32_t b : mapped)
            if (std::find(unmapped.begin(), unmapped.end(), b) != unmapped.end())
                why += (why.empty() ? "t" : ", t") + std::to_string(b & 0xffff) + " space" + std::to_string(b >> 16) +
                       " read at the eye-atlas UV and also elsewhere (another coordinate, a Load, a texel offset)";
        if (bindlessUv) why += std::string(why.empty() ? "" : "; ") + "a bindless read at the eye-atlas UV";
        return why;
    }
};
bool tc_affine(const Fn& fn, const TexcoordReads& t, const std::string& v, std::pair<int, int>& at) {
    const auto d = fn.inst(v);
    if (!d) return false;
    auto tcOf = [&](const std::string& x) {
        const auto it = t.tc.find(x);
        if (it == t.tc.end()) return false;
        at = it->second;
        return true;
    };
    auto notTc = [&](const std::string& x) { return !t.tc.count(x); };
    if (d->op == "fmul" && d->args.size() == 2)
        return (tcOf(d->args[0]) && notTc(d->args[1])) || (tcOf(d->args[1]) && notTc(d->args[0]));
    if (d->fn == "dx.op.tertiary.f32" && d->args.size() == 4 && d->args[0] == "46")
        return ((tcOf(d->args[1]) && notTc(d->args[2])) || (tcOf(d->args[2]) && notTc(d->args[1]))) &&
               notTc(d->args[3]);
    if (d->op == "fadd" && d->args.size() == 2) {
        for (int s = 0; s < 2; ++s) {
            const auto mul = fn.inst(d->args[static_cast<size_t>(s)]);
            if (!mul || mul->op != "fmul" || mul->args.size() != 2 || !notTc(d->args[static_cast<size_t>(1 - s)]))
                continue;
            if ((tcOf(mul->args[0]) && notTc(mul->args[1])) || (tcOf(mul->args[1]) && notTc(mul->args[0]))) return true;
        }
    }
    return false;
}
TexcoordReads texcoord_reads(const Module& m, const Entry& e, const Body& body, const Fn& fn) {
    TexcoordReads t;
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.loadInput.");
        if (!c || c->args.size() != 5 || c->lhs.empty()) continue;
        const int id = static_cast<int>(int_of(c->args[1]).value_or(-1));
        for (const Element& el : e.in)
            if (el.id == id && el.kind == 0 && c->fn == "dx.op.loadInput.f32")
                t.tc[c->lhs] = {id, static_cast<int>(int_of(c->args[3]).value_or(-1))};
    }
    auto bindingOf = [&](const HandleOf& h, uint32_t& out) {
        uint32_t space = 0, lower = 0;
        long long n = 0;
        if (h.cls != 0 || !is_literal(h.index) || !range_binding(m, e, 0, h.range, space, lower, n)) return false;
        out = space << 16 | static_cast<uint32_t>(std::atoll(h.index.c_str()));
        return true;
    };
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 5) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        const bool sample = is_sample_op(op);
        const bool other = op == 66 || op == 67 || op == 73 || op == 74;  // TextureLoad/Store, TextureGather(Cmp)
        if (!sample && !other) continue;
        const auto h = handle_of(fn, last_word_of(c->args[1]));
        if (!h) continue;
        std::pair<int, int> a{-1, -1}, b{-1, -1};
        auto noOffset = [&](size_t k) {
            const std::string w = c->args.size() > k ? last_word_of(c->args[k]) : "0";
            return w == "0" || w == "undef";
        };
        const bool uv = sample && c->args.size() > 9 && tc_affine(fn, t, last_word_of(c->args[3]), a) &&
                        tc_affine(fn, t, last_word_of(c->args[4]), b) && a.first == b.first && a.second == 0 &&
                        b.second == 1 && noOffset(7) && noOffset(8);
        uint32_t binding = 0;
        const bool fixed = bindingOf(*h, binding);
        if (uv) {
            TexcoordReads::Read r;
            r.line = i;
            r.coord[0] = last_word_of(c->args[3]);
            r.coord[1] = last_word_of(c->args[4]);
            r.handle = *h;
            r.result = c->lhs;
            t.reads.push_back(r);
            if (fixed && std::find(t.mapped.begin(), t.mapped.end(), binding) == t.mapped.end())
                t.mapped.push_back(binding);
            if (!fixed) ++t.bindlessUv;
        } else if (fixed && std::find(t.unmapped.begin(), t.unmapped.end(), binding) == t.unmapped.end()) {
            t.unmapped.push_back(binding);
        }
    }
    return t;
}

// What a value is computed from: the NDC made from TEXCOORD (2 tc - 1, x and y), the depth (component 0 of a read at
// eye-atlas UV), and constant-buffer rows (handle, register x 4 + component).
struct Dep {
    bool ndc[2] = {false, false}, depth = false;
    std::set<std::pair<std::string, int>> cb;
};
ProducerShape producer_shape_of(const Module& m, const Entry& e, const Fn& fn, const TexcoordReads& t) {
    ProducerShape out;
    out.reads = static_cast<int>(t.reads.size());
    if (t.reads.empty()) return out.why = "no read at TEXCOORD x k + c", out;
    std::set<std::string> depthValues;
    for (const TexcoordReads::Read& r : t.reads)
        for (const auto& [v, line] : fn.def) {
            const auto d = fn.inst(v);
            if (d && d->op == "extractvalue" && d->args.size() == 2 && d->args[0] == r.result && d->args[1] == "0")
                depthValues.insert(v);
        }
    auto ndcOf = [&](const std::string& v) -> int {  // 0/1: 2 tc.c - 1; -1 not
        const auto d = fn.inst(v);
        if (!d) return -1;
        auto tcCol = [&](const std::string& x) {
            const auto it = t.tc.find(x);
            return it == t.tc.end() ? -1 : it->second.second;
        };
        if (d->fn == "dx.op.tertiary.f32" && d->args.size() == 4 && d->args[0] == "46" && float_is(d->args[3], -1)) {
            if (float_is(d->args[2], 2)) return tcCol(d->args[1]);
            if (float_is(d->args[1], 2)) return tcCol(d->args[2]);
        }
        if (d->op == "fadd" && d->args.size() == 2 && (float_is(d->args[0], -1) || float_is(d->args[1], -1))) {
            const auto mul = fn.inst(float_is(d->args[1], -1) ? d->args[0] : d->args[1]);
            if (mul && mul->op == "fmul" && mul->args.size() == 2) {
                if (float_is(mul->args[1], 2)) return tcCol(mul->args[0]);
                if (float_is(mul->args[0], 2)) return tcCol(mul->args[1]);
            }
        }
        return -1;
    };
    std::map<std::string, Dep> memo;
    std::function<const Dep&(const std::string&)> dep = [&](const std::string& v) -> const Dep& {
        if (const auto it = memo.find(v); it != memo.end()) return it->second;
        memo[v];  // (a cycle through a phi stops here)
        Dep r;
        const int n = ndcOf(v);
        const auto d = fn.inst(v);
        if (n == 0 || n == 1) {
            r.ndc[n] = true;
        } else if (depthValues.count(v)) {
            r.depth = true;
        } else if (d && d->op == "extractvalue" && d->args.size() == 2) {
            const auto load = fn.inst(d->args[0]);
            if (load && load->fn == "dx.op.cbufferLoadLegacy.f32" && load->args.size() == 3 &&
                is_literal(load->args[2]))
                r.cb.insert({load->args[1], std::atoi(load->args[2].c_str()) * 4 + std::atoi(d->args[1].c_str())});
        } else if (d) {
            for (const std::string& a : d->args) {
                if (a.empty() || a[0] != '%') continue;
                const Dep sub = dep(a);  // (a copy: the map may grow)
                r.ndc[0] = r.ndc[0] || sub.ndc[0];
                r.ndc[1] = r.ndc[1] || sub.ndc[1];
                r.depth = r.depth || sub.depth;
                r.cb.insert(sub.cb.begin(), sub.cb.end());
            }
        }
        return memo[v] = r;
    };
    std::map<std::string, int> divides;  // denominator -> divides by it
    for (const auto& [v, line] : fn.def) {
        const auto d = fn.inst(v);
        if (d && d->op == "fdiv" && d->args.size() == 2 && !is_literal(d->args[1])) ++divides[d->args[1]];
    }
    for (const auto& [w, n] : divides) {
        if (n < 2) continue;
        const Dep& dw = dep(w);
        if (!dw.ndc[0] || !dw.ndc[1] || !dw.depth) continue;
        for (const auto& [h, row] : dw.cb) {
            const int reg = row / 4, comp = row % 4;
            bool block = true;
            for (int k = 1; k < 4 && block; ++k) block = dw.cb.count({h, (reg + k) * 4 + comp}) != 0;
            if (!block) continue;
            const auto cb = handle_of(fn, h);
            long long count = 0;
            if (cb && cb->cls == 2) range_binding(m, e, 2, cb->range, out.cbSpace, out.cbReg, count);
            out.block = reg;
            out.found = true;
            return out;
        }
    }
    return out.why =
               "no position rebuilt from the depth and 2 TEXCOORD - 1 by a 4x4 block of one buffer, divided by "
               "its w",
           out;
}

// The producer's reads at eye-atlas UV, in a focus view, at the focus view's own UV in slice 1: the coordinate x the
// atlas size is the eye pixel; (it - eyeOrigin) / invScale + focusOrigin the focus pixel; / the atlas size its UV.
// Per binding: row 7.w's bits (a uint's bit pattern) name the mapped bindings (by their place in `producerMapped`) the
// caller found aren't room textures at a draw: those keep the eye-atlas UV (slice 0, the eye's resolution). 0: all
// mapped.
bool map_producer_reads(const Module& m, const Entry& e, const Fn& fn, const TexcoordReads& t, Builder& b,
                        const Rows& rows, const std::string& focus, const std::string& right, Edit& edit, IrEdit& r) {
    std::string fo[2], eo[2], inv[2];
    for (int c = 0; c < 2; ++c) {
        fo[c] = b.emit("ufo", "select i1 " + right + ", float " + rows.v[4][c] + ", float " + rows.v[2][c]);
        eo[c] = b.emit("ueo", "select i1 " + right + ", float " + rows.v[4][2 + c] + ", float " + rows.v[2][2 + c]);
        inv[c] = b.emit("uin", "select i1 " + right + ", float " + rows.v[5][c] + ", float " + rows.v[3][c]);
    }
    // (a coordinate (x, y) and a binding's place -> its value in a focus view)
    std::map<std::pair<std::string, int>, std::string> mapped[2];
    const std::string bits = b.emit("ubits", "bitcast float " + rows.v[kMaskRow][3] + " to i32");
    std::map<int, std::string> focusOf;  // a binding's place -> "a focus view and this binding mapped"
    int n = 0;
    for (const TexcoordReads::Read& read : t.reads) {
        if (read.handle.cls != 0 || !is_literal(read.handle.index)) continue;  // (bindless: the caller can't remake it)
        uint32_t space = 0, lower = 0;
        long long count = 0;
        if (!range_binding(m, e, 0, read.handle.range, space, lower, count)) {
            r.error = "a producer's read whose binding isn't in the module's resources";
            return false;
        }
        const uint32_t binding = space << 16 | static_cast<uint32_t>(std::atoll(read.handle.index.c_str()));
        const auto place = std::find(t.mapped.begin(), t.mapped.end(), binding);
        const int bit = static_cast<int>(place - t.mapped.begin());
        if (place == t.mapped.end() || bit >= 32) {
            r.error = "a producer's read at the eye-atlas UV whose binding isn't among the mapped ones";
            return false;
        }
        auto fm = focusOf.find(bit);
        if (fm == focusOf.end()) {
            const std::string one = b.emit("ubit", "and i32 " + bits + ", " + std::to_string(1u << bit));
            const std::string keep = b.emit("umap", "icmp eq i32 " + one + ", 0");
            fm = focusOf.emplace(bit, b.emit("ufm", "and i1 " + focus + ", " + keep)).first;
        }
        std::string to[2];
        for (int c = 0; c < 2; ++c) {
            const std::string& v = read.coord[c];
            auto it = mapped[c].find({v, bit});
            if (it == mapped[c].end()) {
                const auto def = fn.def.find(v);
                if (def == fn.def.end() || m.lines[def->second].find(" = phi ") != std::string::npos) {
                    r.error = "a producer's eye-atlas coordinate made by a phi";
                    return false;
                }
                const std::string& as = rows.v[kMaskRow][c];
                const std::string px = b.tmp("ua"), d = b.tmp("ub"), f = b.tmp("uc"), fp = b.tmp("ud"),
                                  uv = b.tmp("ue"), sel = b.tmp("uf");
                std::vector<std::string>& after = edit.after[def->second];
                after.push_back("  " + px + " = fmul float " + v + ", " + as);
                after.push_back("  " + d + " = fsub float " + px + ", " + eo[c]);
                after.push_back("  " + f + " = fdiv float " + d + ", " + inv[c]);
                after.push_back("  " + fp + " = fadd float " + fo[c] + ", " + f);
                after.push_back("  " + uv + " = fdiv float " + fp + ", " + as);
                // (x the store's scale: 1 in slice 1, the atlas over a focus texture's size in one: rows 3.w, 5.w)
                const std::string su = b.tmp("ug");
                after.push_back("  " + su + " = fmul float " + uv + ", " + rows.v[c ? 5 : 3][3]);
                // (a binding left at the eye-atlas UV, in a focus view: x the live region's share, 1 - row 15.z / w;
                // 0 at the launch size: v - v x 0 is v, the read as before. The eyes' texture holds them packed into
                // the region, at the atlas's coordinates x the share.)
                const std::string lp = b.tmp("uh"), lv = b.tmp("ui"), lf = b.tmp("uj");
                after.push_back("  " + lp + " = fmul float " + v + ", " + rows.v[kProducerLiveRow][2 + c]);
                after.push_back("  " + lv + " = fsub float " + v + ", " + lp);
                after.push_back("  " + lf + " = select i1 " + focus + ", float " + lv + ", float " + v);
                after.push_back("  " + sel + " = select i1 " + fm->second + ", float " + su + ", float " + lf);
                it = mapped[c].emplace(std::make_pair(v, bit), sel).first;
            }
            to[c] = it->second;
        }
        const auto was = edit.replace.find(read.line);
        std::string line = was != edit.replace.end() && was->second ? *was->second : m.lines[read.line];
        const std::string from = "float " + read.coord[0] + ", float " + read.coord[1];
        const size_t at = line.find(from);
        if (at == std::string::npos) {
            r.error = "a producer's read not in the expected form";
            return false;
        }
        line.replace(at, from.size(), "float " + to[0] + ", float " + to[1]);
        edit.replace[read.line] = line;
        ++n;
    }
    r.producer = n > 0;
    r.producerMapped = t.mapped;
    r.producerUnmapped = t.unmapped;
    r.notes += "mask producer: " + std::to_string(n) + " read(s) at eye-atlas UV mapped to the focus view's UV; ";
    return true;
}

// Our mask table in the module's resources: kMaskSlots 2D SRVs at t0 space maskSpace; its range id for createHandle.
bool add_mask_table(Module& m, Entry& e, const Options& o, int& srvId, std::vector<std::string>& types,
                    std::string& error) {
    const int res = ref_of(e.entry.ops[3]);  // (add_remap_cbuffer made it when the shader had none)
    if (res < 0) return error = "no resources node", false;
    Tuple lists = *m.node(res);
    for (const std::string& list : lists.ops) {
        const int l = ref_of(list);
        const auto node = l >= 0 ? m.node(l) : std::nullopt;
        if (!node) continue;
        for (const std::string& rr : node->ops) {
            const auto t = m.node(ref_of(rr));
            if (t && t->ops.size() > 3 && int_of(t->ops[3]).value_or(-1) == o.maskSpace)
                return error = "register space " + std::to_string(o.maskSpace) + " is already used", false;
        }
    }
    int srvList = ref_of(lists.ops[0]);
    Tuple srvs;
    if (srvList >= 0) srvs = *m.node(srvList);
    srvId = static_cast<int>(srvs.ops.size());
    const std::string tex = "%\"class.Texture2D<vector<float, 4> >\"";
    const std::string mips = "%\"class.Texture2D<vector<float, 4> >::mips_type\"";
    if (!m.has((tex + " = type").c_str())) types.push_back(tex + " = type { <4 x float>, " + mips + " }");
    if (!m.has((mips + " = type").c_str())) types.push_back(mips + " = type { i32 }");
    const int elem = m.add_node({"i32 0", "i32 9"});
    const int srv =
        m.add_node({"i32 " + std::to_string(srvId), "[" + std::to_string(kMaskSlots) + " x " + tex + "]* undef",
                    "!\"\"", "i32 " + std::to_string(o.maskSpace), "i32 0", "i32 " + std::to_string(kMaskSlots),
                    "i32 2", "i32 0", "!" + std::to_string(elem)});
    srvs.ops.push_back("!" + std::to_string(srv));
    if (srvList >= 0) {
        m.set_node(srvList, srvs);
    } else {
        srvList = m.add_node(srvs.ops);
        lists.ops[0] = "!" + std::to_string(srvList);
        m.set_node(res, lists);
    }
    return true;
}

// Each mask read: where its slot is resolved in a focus view (a branch: the eyes pay nothing), our table's slot read at
// the unmapped SV_Position with the shader's own k; its components picked by that flag after the game's read.
bool rewrite_mask_reads(Module& m, Entry& e, const Options& o, const Body& body, const std::vector<MaskSite>& masks,
                        Builder& b, const Rows& rows, const std::string& focus, const std::string (&raw)[2], Edit& edit,
                        std::vector<std::string>& types, std::vector<std::string>& decls, IrEdit& r) {
    int srvId = -1;
    if (!add_mask_table(m, e, o, srvId, types, r.error)) return false;
    const std::string w0 = b.emit("mw", "bitcast float " + rows.v[kMaskRow][2] + " to i32");
    const std::string w1 = b.emit("mw", "bitcast float " + rows.v[kMaskRow][3] + " to i32");
    std::map<int, std::string> flag;
    for (const MaskSite& s : masks) {
        const int j = s.read.slot;
        if (flag.count(j)) continue;
        const int32_t bit = static_cast<int32_t>(1u << (j & 31));
        const std::string a = b.emit("mb", "and i32 " + (j < 32 ? w0 : w1) + ", " + std::to_string(bit));
        const std::string k = b.emit("mk", "icmp ne i32 " + a + ", 0");
        flag[j] = b.emit("mf", "and i1 " + focus + ", " + k);
    }
    const std::vector<std::string> labels = block_labels(m, body);
    std::map<std::string, std::string> finalLabel;  // an original block -> the block its terminator ends up in
    bool level = false, cmp = false;
    int n = 0;
    std::string slots;
    for (const MaskSite& s : masks) {
        const std::string orig = labels[s.line];
        const std::string cur = finalLabel.count(orig) ? finalLabel[orig] : orig;
        const std::string id = std::to_string(n++);
        const std::string tBlock = "sq.mt" + id, jBlock = "sq.mj" + id, h = "%sq.mh" + id, res = "%sq.ms" + id;
        // In a focus view whose slot is resolved, and only for the index value it was resolved for (another pass that
        // reads this register, a mirror, keeps its own mask).
        const int vi = s.read.slot & 31;
        const std::string& resolved = flag[s.read.slot];
        const std::string f = "%sq.mx" + id;
        std::vector<std::string>& before = edit.before[s.line];
        before.push_back("  %sq.mv" + id + " = bitcast float " + rows.v[kMaskValueRow + vi / 4][vi % 4] + " to i32");
        before.push_back("  %sq.mq" + id + " = icmp eq i32 " + s.index + ", %sq.mv" + id);
        before.push_back("  " + f + " = and i1 " + resolved + ", %sq.mq" + id);
        before.push_back("  br i1 " + f + ", label %" + tBlock + ", label %" + jBlock);
        before.push_back("");
        before.push_back(tBlock + ":");
        before.push_back("  " + h + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                         std::to_string(srvId) + ", i32 " + std::to_string(s.read.slot) + ", i1 false)");
        std::string xy[2];
        for (int c = 0; c < 2; ++c) {
            xy[c] = "%sq.mc" + id + "_" + std::to_string(c);
            before.push_back("  " + xy[c] + "a = " + s.coordOp[c] + " float " +
                             (s.posFirst[c] ? raw[c] + ", " + s.k[c] : s.k[c] + ", " + raw[c]));
            // (a UV over the atlas made one over the store: x 1 in slice 1, x atlas / size in a focus texture)
            before.push_back("  " + xy[c] + " = fmul float " + xy[c] + "a, " + rows.v[c ? 5 : 3][3]);
        }
        const std::string tail = ", %dx.types.Handle " + h + ", %dx.types.Handle " + s.sampler + ", float " + xy[0] +
                                 ", float " + xy[1] + ", float undef, float undef, i32 0, i32 0, i32 undef, float ";
        if (s.opcode >= 64) {
            cmp = true;
            before.push_back("  " + res + " = call %dx.types.ResRet.f32 @dx.op.sampleCmpLevelZero.f32(i32 65" + tail +
                             s.compare + ")");
        } else {
            level = true;
            before.push_back("  " + res + " = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62" + tail +
                             "0.000000e+00)");
        }
        std::set<int> comps;
        for (const auto& u : s.users) comps.insert(u.second);
        for (const int c : comps)
            before.push_back("  %sq.mo" + id + "_" + std::to_string(c) + " = extractvalue %dx.types.ResRet.f32 " + res +
                             ", " + std::to_string(c));
        before.push_back("  br label %" + jBlock);
        before.push_back("");
        before.push_back(jBlock + ":");
        for (const int c : comps)
            before.push_back("  %sq.mp" + id + "_" + std::to_string(c) + " = phi float [ %sq.mo" + id + "_" +
                             std::to_string(c) + ", %" + tBlock + " ], [ undef, " + cur + " ]");
        for (const auto& [line, c] : s.users) {
            const std::string& l = m.lines[line];
            const std::string indent = l.substr(0, l.find_first_not_of(' '));
            const std::string t = trim(l);
            const size_t eq = t.find(" = ");
            const std::string g = "%sq.mg" + id + "_" + std::to_string(line);
            edit.replace[line] = indent + g + " = " + t.substr(eq + 3) + "\n" + indent + t.substr(0, eq) +
                                 " = select i1 " + f + ", float %sq.mp" + id + "_" + std::to_string(c) + ", float " + g;
        }
        finalLabel[orig] = "%" + jBlock;
        r.maskReads.push_back(s.read);
        char one[48];
        std::snprintf(one, sizeof(one), "%s%d.%d slot %d", slots.empty() ? "" : ", ", s.read.reg, s.read.comp,
                      s.read.slot);
        slots += one;
    }
    // A block split above ends in its last part now: its successors' phis name that part.
    for (size_t i = body.begin; i < body.end; ++i) {
        if (m.lines[i].find(" = phi ") == std::string::npos) continue;
        std::string l = m.lines[i];
        bool changed = false;
        for (const auto& [orig, last] : finalLabel)
            for (size_t at = l.find(", " + orig + " ]"); at != std::string::npos;
                 at = l.find(", " + orig + " ]", at + last.size())) {
                l.replace(at + 2, orig.size(), last);
                changed = true;
            }
        if (changed) edit.replace[i] = l;
    }
    if (level && !m.has("@dx.op.sampleLevel.f32("))
        decls.push_back(
            "declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, "
            "float, float, float, i32, i32, i32, float) nounwind readonly");
    if (cmp && !m.has("@dx.op.sampleCmpLevelZero.f32("))
        decls.push_back(
            "declare %dx.types.ResRet.f32 @dx.op.sampleCmpLevelZero.f32(i32, %dx.types.Handle, %dx.types.Handle, "
            "float, float, float, float, i32, i32, i32, float) nounwind readonly");
    r.notes +=
        "screen masks: " + std::to_string(n) + " read(s) of a mask by its bindless index rewritten (" + slots + "); ";
    return true;
}

// The game's own read at each mask site, in a focus view: its coordinates x the live region's share (v - v x row
// 15.z / w, 1 - the share; 0 at the launch size: the read as before). The focus views' SV_Position is mapped to the
// eyes' pixels at the launch layout, but the texture an unresolved index names is the eyes', drawn packed into the
// region while live. Run after every other rule that rewrites the line (the mip bias).
bool live_mask_coords(Module& m, const std::vector<MaskSite>& masks, Builder& b, const Rows& rows,
                      const std::string& focus, Edit& edit, IrEdit& r) {
    int n = 0;
    for (const MaskSite& s : masks) {
        const auto was = edit.replace.find(s.line);
        if (was != edit.replace.end() && !was->second) continue;
        std::string line = was != edit.replace.end() ? *was->second : m.lines[s.line];
        const auto c = parse_call(line, "dx.op.sample");
        if (!c || c->args.size() < 5) {
            r.error = "a screen mask's read not in the expected form (its live coordinates)";
            return false;
        }
        const std::string from = c->args[3] + ", " + c->args[4];
        const size_t at = line.find(from);
        if (at == std::string::npos) {
            r.error = "a screen mask's read coordinates not found (its live coordinates)";
            return false;
        }
        std::string to[2];
        std::vector<std::string>& pre = edit.before[s.line];
        for (int k = 0; k < 2; ++k) {
            const std::string v = value_of(c->args[3 + k]), lp = b.tmp("ml"), lv = b.tmp("mm");
            to[k] = b.tmp("mn");
            pre.push_back("  " + lp + " = fmul float " + v + ", " + rows.v[kProducerLiveRow][2 + k]);
            pre.push_back("  " + lv + " = fsub float " + v + ", " + lp);
            pre.push_back("  " + to[k] + " = select i1 " + focus + ", float " + lv + ", float " + v);
        }
        line.replace(at, from.size(), "float " + to[0] + ", float " + to[1]);
        edit.replace[s.line] = line;
        ++n;
    }
    r.notes +=
        "screen masks: " + std::to_string(n) + " game read(s) at the live region's coordinates in a focus view; ";
    return true;
}

// ---- screen reads (Options::screenReads): a texture by its index at SV_Position / k plus anything ----

// A value's place on the way from SV_Position to a sample's coordinate: the raw position (an axis), a screen UV of one
// axis (pos / k or pos x k, then offsets, selects, phis and clamps of it: `root` names its pos / k, `moved` past it),
// or position-derived some other way.
struct ScreenValue {
    enum Kind { kPos, kScreen, kOther } kind = kOther;
    int axis = 0;
    int root = -1;
    bool moved = false;
};
struct ScreenRoot {
    bool div = true;  // pos / k (else pos x k)
    std::string k;
    size_t kLine = 0;
    // k as a constant buffer's float (row.comp of the buffer `handle`, made in the entry block): read again where
    // it's needed (k's own line may not dominate the read: ACE loads its target size after a branch)
    std::string handle;
    int row = -1, comp = -1;
    bool entry = false;  // k's own line in the entry block (it dominates every read)
};
struct ScreenRead {
    size_t line = 0;
    int opcode = 0;
    int root[2] = {-1, -1};
    bool moved = false;
    MaskRead read;
};
struct ScreenReads {
    std::vector<ScreenRoot> roots;
    std::vector<ScreenRead> reads;
    int left = 0, alike = 0, notAtPos = 0;
    std::string why;
};

// A phi's incoming values ("phi float [ %a, %1 ], [ %b, %2 ]").
std::vector<std::string> phi_values(const std::string& rhs) {
    std::vector<std::string> out;
    for (size_t at = rhs.find('['); at != std::string::npos; at = rhs.find('[', at + 1)) {
        const size_t comma = rhs.find(',', at);
        if (comma == std::string::npos) break;
        out.push_back(trim(rhs.substr(at + 1, comma - at - 1)));
    }
    return out;
}

// Every sample in the body (opcodes 60-65; gathers counted) by the kind of its coordinates. `maskLines`: reads the mask
// rule rewrites (left to it).
ScreenReads find_screen_reads(const Module& m, const Entry& e, const Body& body, const Fn& fn, int posId,
                              const std::set<size_t>& maskLines) {
    ScreenReads out;
    auto note = [&](int& count, const std::string& why) {
        ++count;
        if (out.why.size() < 300 && out.why.find(why) == std::string::npos)
            out.why += (out.why.empty() ? "" : "; ") + why;
    };
    std::map<std::string, ScreenValue> val;
    std::map<std::string, int> rootOf;  // "div|%k" -> its place in out.roots
    auto get = [&](const std::string& v) -> const ScreenValue* {
        const auto it = val.find(v);
        return it == val.end() ? nullptr : &it->second;
    };
    auto root_of = [&](bool div, const std::string& k) {
        const std::string key = (div ? "div|" : "mul|") + k;
        if (const auto it = rootOf.find(key); it != rootOf.end()) return it->second;
        const auto d = fn.def.find(k);
        out.roots.push_back({div, k, d == fn.def.end() ? 0 : d->second});
        return rootOf[key] = static_cast<int>(out.roots.size()) - 1;
    };
    // (two screen values joined: the same axis and pos / k, else position-derived some other way)
    auto join = [](const ScreenValue& a, const ScreenValue& b) {
        if (a.kind != ScreenValue::kScreen || b.kind != ScreenValue::kScreen || a.axis != b.axis || a.root != b.root)
            return ScreenValue{};
        ScreenValue j = a;
        j.moved = true;
        return j;
    };
    // Each defining line: its value and the operands that carry a value (a select's condition and what a read returns
    // don't: they aren't the coordinate).
    struct Def {
        std::string lhs, rhs;
        Inst in;
        bool phi = false, read = false;
        std::vector<std::string> ins;
    };
    std::vector<Def> defs;
    for (size_t i = body.begin; i < body.end; ++i) {
        const std::string t = trim(m.lines[i]);
        if (t.size() < 2 || t[0] != '%') continue;
        const size_t eq = t.find(" = ");
        if (eq == std::string::npos) continue;
        Def d;
        d.lhs = t.substr(0, eq);
        d.rhs = t.substr(eq + 3);
        d.phi = starts_with(d.rhs, "phi ");
        if (d.phi) {
            d.ins = phi_values(d.rhs);
        } else {
            d.in = parse_inst(d.rhs);
            d.ins = d.in.args;
            if (d.in.op == "call" && !d.ins.empty()) d.ins.erase(d.ins.begin());
            if (d.in.op == "select" && d.ins.size() == 3) d.ins.erase(d.ins.begin());
            d.read = d.in.op == "call" &&
                     (starts_with(d.in.fn, "dx.op.sample") || starts_with(d.in.fn, "dx.op.textureLoad") ||
                      starts_with(d.in.fn, "dx.op.textureGather") || starts_with(d.in.fn, "dx.op.bufferLoad") ||
                      starts_with(d.in.fn, "dx.op.rawBufferLoad"));
        }
        defs.push_back(std::move(d));
    }
    // First the values derived from SV_Position.xy at all, then what each is: a value waits until its operands
    // from the position are known (a phi takes those known so far and goes up as more are).
    std::set<std::string> tainted;
    for (const Def& d : defs)
        if (!d.phi && d.in.fn == "dx.op.loadInput.f32" && d.in.args.size() == 5 &&
            int_of(d.in.args[1]).value_or(-1) == posId && int_of(d.in.args[3]).value_or(9) < 2)
            tainted.insert(d.lhs);
    for (bool again = true; again;) {
        again = false;
        for (const Def& d : defs)
            if (!d.read && !tainted.count(d.lhs) &&
                std::any_of(d.ins.begin(), d.ins.end(), [&](const std::string& a) { return tainted.count(a) > 0; }))
                again = tainted.insert(d.lhs).second || again;
    }
    // (the lattice: unknown < a screen value < anything else; a value only goes up)
    auto raise = [](const ScreenValue& had, const ScreenValue& now) {
        if (had.kind == ScreenValue::kOther || now.kind == ScreenValue::kOther) return ScreenValue{};
        if (had.kind != now.kind || had.axis != now.axis || had.root != now.root) return ScreenValue{};
        ScreenValue j = had;
        j.moved = had.moved || now.moved;
        return j;
    };
    for (int pass = 0; pass < 64; ++pass) {
        bool changed = false;
        for (const Def& d : defs) {
            if (!tainted.count(d.lhs)) continue;
            const Inst& in = d.in;
            const std::vector<std::string>& ins = d.ins;
            std::optional<ScreenValue> now;
            auto T = [&](const std::string& a) { return tainted.count(a) > 0; };
            if (d.phi || in.op == "select") {
                // (screen values of one axis and pos / k, or undef; a value not from the position beside them: not
                // the form)
                bool any = false, other = false;
                ScreenValue acc;
                for (const std::string& v : ins) {
                    if (v == "undef") continue;
                    if (!T(v)) {
                        other = true;
                        continue;
                    }
                    const ScreenValue* sv = get(v);
                    if (!sv) continue;  // (not known yet)
                    acc = any ? join(acc, *sv) : *sv;
                    any = true;
                }
                if (!any) continue;
                now = other || acc.kind != ScreenValue::kScreen ? ScreenValue{} : acc;
                if (now->kind == ScreenValue::kScreen) now->moved = true;
            } else {
                if (std::any_of(ins.begin(), ins.end(), [&](const std::string& a) { return T(a) && !get(a); }) &&
                    !(in.fn == "dx.op.loadInput.f32"))
                    continue;  // (an operand from the position not known yet)
                const long long dxop = in.op == "call" && !in.args.empty() ? int_of(in.args[0]).value_or(-1) : -1;
                if (in.fn == "dx.op.loadInput.f32") {
                    now = ScreenValue{ScreenValue::kPos, static_cast<int>(int_of(in.args[3]).value_or(0)), -1, false};
                } else if ((in.op == "fpext" || in.op == "fptrunc") && ins.size() == 1) {
                    now = *get(ins[0]);
                } else if ((in.op == "fdiv" || in.op == "fmul") && ins.size() == 2) {
                    const ScreenValue *a = get(ins[0]), *b = get(ins[1]);
                    const bool posA = a && a->kind == ScreenValue::kPos && !T(ins[1]) && !is_literal(ins[1]);
                    const bool posB =
                        in.op == "fmul" && b && b->kind == ScreenValue::kPos && !T(ins[0]) && !is_literal(ins[0]);
                    if (posA || posB)
                        now = ScreenValue{ScreenValue::kScreen, (posA ? a : b)->axis,
                                          root_of(in.op == "fdiv", ins[posA ? 1 : 0]), false};
                    else
                        now = ScreenValue{};
                } else if ((in.op == "fadd" || in.op == "fsub") && ins.size() == 2) {
                    const ScreenValue *a = get(ins[0]), *b = get(ins[1]);
                    if (a && a->kind == ScreenValue::kScreen && !T(ins[1]))
                        now = *a;
                    else if (in.op == "fadd" && b && b->kind == ScreenValue::kScreen && !T(ins[0]))
                        now = *b;
                    else
                        now = ScreenValue{};
                    now->moved = now->kind == ScreenValue::kScreen;
                } else if (in.fn == "dx.op.tertiary.f32" && dxop == 46 && ins.size() == 3) {  // FMad: a x b + c
                    const ScreenValue* c = get(ins[2]);
                    if (c && c->kind == ScreenValue::kScreen && !T(ins[0]) && !T(ins[1]))
                        now = *c;
                    else
                        now = ScreenValue{};
                    now->moved = now->kind == ScreenValue::kScreen;
                } else if (in.fn == "dx.op.binary.f32" && (dxop == 35 || dxop == 36) && ins.size() == 2) {
                    const ScreenValue *a = get(ins[0]), *b = get(ins[1]);  // FMax, FMin: a clamp
                    now = a && b ? join(*a, *b) : *(a ? a : b);
                    if (now->kind != ScreenValue::kScreen) now = ScreenValue{};
                    now->moved = now->kind == ScreenValue::kScreen;
                } else if (in.fn == "dx.op.unary.f32" && dxop == 7 && ins.size() == 1) {  // Saturate
                    now = *get(ins[0]);
                    if (now->kind != ScreenValue::kScreen) now = ScreenValue{};
                    now->moved = now->kind == ScreenValue::kScreen;
                } else {
                    now = ScreenValue{};
                }
            }
            const ScreenValue* had = get(d.lhs);
            const ScreenValue next = had ? raise(*had, *now) : *now;
            if (had && had->kind == next.kind && had->axis == next.axis && had->root == next.root &&
                had->moved == next.moved)
                continue;
            val[d.lhs] = next;
            changed = true;
        }
        if (!changed) break;
    }
    const std::vector<std::string> labels = block_labels(m, body);
    const std::string entry = labels[body.begin];
    std::vector<std::pair<MaskRead, size_t>> plain;  // reads by an index at a UV not from the position
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 5 || c->lhs.empty()) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        const bool gather = op == 73 || op == 74;
        if (!(is_sample_op(op) && starts_with(c->fn, "dx.op.sample")) &&
            !(gather && starts_with(c->fn, "dx.op.textureGather")))
            continue;
        const ScreenValue* x = get(last_word_of(c->args[3]));
        const ScreenValue* y = get(last_word_of(c->args[4]));
        MaskRead read;
        std::string index;
        auto indexed = [&] {
            const auto h = handle_of(fn, last_word_of(c->args[1]));
            long long count = 0;
            return h && h->cls == 0 && !is_literal(h->index) &&
                   range_binding(m, e, 0, h->range, read.srvSpace, read.srvLower, count) && count != 1 &&
                   cbuffer_index(m, e, fn, h->index, read, index);
        };
        if (!x && !y) {
            if (indexed()) plain.push_back({read, i});
            continue;
        }
        if (maskLines.count(i)) continue;
        const bool form = x && y && x->kind == ScreenValue::kScreen && y->kind == ScreenValue::kScreen &&
                          x->axis == 0 && y->axis == 1;
        if (!form) {
            note(out.alike, "a read at a position-derived coordinate other than pos / size plus an offset");
            continue;
        }
        if (gather) {
            note(out.alike, "a gather at a screen UV (its 2 x 2 texels can't be clamped to the region)");
            continue;
        }
        if (last_word_of(c->args[5]) != "undef") {
            note(out.alike, "a screen read of a texture that isn't 2D");
            continue;
        }
        if (!indexed()) {
            note(out.alike, "a screen read of a texture not by a constant buffer's index");
            continue;
        }
        bool sized = true;
        for (const int ri : {x->root, y->root}) {
            ScreenRoot& t = out.roots[static_cast<size_t>(ri)];
            t.entry = t.kLine && labels[t.kLine] == entry;
            if (const auto ev = fn.inst(t.k); ev && ev->op == "extractvalue" && ev->args.size() == 2)
                if (const auto ld = fn.inst(ev->args[0]);
                    ld && ld->fn == "dx.op.cbufferLoadLegacy.f32" && ld->args.size() == 3 && is_literal(ld->args[2]))
                    if (const auto hd = fn.def.find(ld->args[1]); hd != fn.def.end() && labels[hd->second] == entry) {
                        t.handle = ld->args[1];
                        t.row = static_cast<int>(int_of(ld->args[2]).value_or(-1));
                        t.comp = static_cast<int>(int_of(ev->args[1]).value_or(-1));
                    }
            sized = sized && (t.entry || (t.row >= 0 && t.comp >= 0 && t.comp < 4));
        }
        if (!sized) {
            note(out.left, "a screen read whose target size is neither made in the entry block nor a constant");
            continue;
        }
        ScreenRead s;
        s.line = i;
        s.opcode = op;
        s.root[0] = x->root;
        s.root[1] = y->root;
        s.moved = x->moved || y->moved;
        s.read = read;
        out.reads.push_back(s);
    }
    for (const auto& [read, line] : plain)
        if (std::any_of(out.reads.begin(), out.reads.end(), [&](const ScreenRead& s) {
                return s.read.cbSpace == read.cbSpace && s.read.cbReg == read.cbReg && s.read.reg == read.reg &&
                       s.read.comp == read.comp;
            }))
            note(out.notAtPos, "a read by the same index at a UV not from the position");
    return out;
}

// A call's operands at `args` (by place) given new values: each operand keeps its type, its value replaced.
bool replace_call_args(std::string& line, const std::map<size_t, std::string>& args) {
    const size_t at = line.find("@dx.op.");
    const size_t open = at == std::string::npos ? at : line.find('(', at);
    if (open == std::string::npos) return false;
    std::vector<std::pair<size_t, size_t>> spans;  // each operand's [begin, end)
    int depth = 0;
    size_t from = open + 1, close = std::string::npos;
    for (size_t i = open; i < line.size() && close == std::string::npos; ++i) {
        const char ch = line[i];
        if (ch == '(' || ch == '[' || ch == '{' || ch == '<') ++depth;
        if (ch == ')' || ch == ']' || ch == '}' || ch == '>') {
            if (--depth == 0) {
                spans.push_back({from, i});
                close = i;
            }
        }
        if (ch == ',' && depth == 1) {
            spans.push_back({from, i});
            from = i + 1;
        }
    }
    if (close == std::string::npos) return false;
    for (auto it = args.rbegin(); it != args.rend(); ++it) {
        if (it->first >= spans.size()) return false;
        const auto [b, e] = spans[it->first];
        const std::string a = line.substr(b, e - b);
        const size_t end = a.find_last_not_of(' ');
        const size_t word = end == std::string::npos ? std::string::npos : a.rfind(' ', end);
        if (word == std::string::npos) return false;
        line.replace(b + word + 1, end - word, it->second);
    }
    return true;
}

// Each screen read, in a focus view while live: its coordinates c x the share (c - c x row 15.x / y), held between the
// region's first and last texel centres at its mip (h .. share - h, h = 2^ceil(lod) / 2k for pos / k: a clamping
// sampler's edge moved to the region's; a wrapping one, as ACE's refraction's, would wrap past it); SampleGrad's
// gradients x the share too. SampleLevel's mip from its LOD (ceil: trilinear reads the coarser mip too); Sample,
// SampleBias, SampleGrad and the comparisons have no mip term (mip 0's half texel). The eyes, and an axis at the
// launch size (15.z / w 0), read c exactly. Run after every other rule that rewrites the line (the mip bias).
bool live_screen_reads(Module& m, const ScreenReads& sr, Builder& b, const Rows& rows, const std::string& focus,
                       Edit& edit, std::vector<std::string>& decls, IrEdit& r) {
    if (sr.reads.empty()) return true;
    std::string share[2], on[2];
    for (int a = 0; a < 2; ++a) {
        const std::string z = rows.v[kReadLiveRow][a];
        share[a] = b.emit("rs", "fsub float 1.000000e+00, " + z);
        on[a] = b.emit("ron", "and i1 " + focus + ", " + b.emit("rnz", "fcmp une float " + z + ", 0.000000e+00"));
    }
    // Half a texel of a root's target at mip 0 (0.5 / k, or 0.5 x k): once after k where k dominates every read,
    // else at the read from k's constant again.
    auto half_of = [&](const ScreenRoot& t, const std::string& k, std::vector<std::string>& lines) {
        const std::string h = b.tmp("rh");
        lines.push_back("  " + h + " = " +
                        (t.div ? "fdiv float 5.000000e-01, " + k : "fmul float " + k + ", 5.000000e-01"));
        return h;
    };
    std::map<int, std::string> half;
    for (const ScreenRead& s : sr.reads)
        for (const int root : s.root) {
            const ScreenRoot& t = sr.roots[static_cast<size_t>(root)];
            if (!half.count(root) && t.entry) half[root] = half_of(t, t.k, edit.after[t.kLine]);
        }
    int n = 0, moved = 0;
    for (const ScreenRead& s : sr.reads) {
        const auto was = edit.replace.find(s.line);
        if (was != edit.replace.end() && !was->second) continue;
        std::string line = was != edit.replace.end() ? *was->second : m.lines[s.line];
        const auto c = parse_call(line, "dx.op.sample");
        if (!c || c->args.size() < 11) {
            r.error = "a screen read not in the expected form (its live coordinates)";
            return false;
        }
        std::vector<std::string>& pre = edit.before[s.line];
        std::string mip;  // (SampleLevel: 2^ceil(max(lod, 0)), the texel at the coarser mip it reads)
        if (s.opcode == 62) {
            const std::string lod = b.tmp("rl"), up = b.tmp("ru"), ex = b.tmp("re");
            pre.push_back("  " + lod + " = call float @dx.op.binary.f32(i32 35, float " + value_of(c->args[10]) +
                          ", float 0.000000e+00)");
            pre.push_back("  " + up + " = call float @dx.op.unary.f32(i32 28, float " + lod + ")");
            pre.push_back("  " + ex + " = call float @dx.op.unary.f32(i32 21, float " + up + ")");
            mip = ex;
        }
        std::map<size_t, std::string> to;
        for (int a = 0; a < 2; ++a) {
            const std::string v = value_of(c->args[3 + static_cast<size_t>(a)]);
            const std::string z = rows.v[kReadLiveRow][a];
            const ScreenRoot& t = sr.roots[static_cast<size_t>(s.root[a])];
            std::string h;
            if (t.entry) {
                h = half[s.root[a]];
            } else {
                const std::string ld = b.tmp("rk"), kv = b.tmp("rkv");
                pre.push_back("  " + ld + " = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, " +
                              "%dx.types.Handle " + t.handle + ", i32 " + std::to_string(t.row) + ")");
                pre.push_back("  " + kv + " = extractvalue %dx.types.CBufRet.f32 " + ld + ", " +
                              std::to_string(t.comp));
                h = half_of(t, kv, pre);
            }
            if (!mip.empty()) {
                const std::string hm = b.tmp("rm");
                pre.push_back("  " + hm + " = fmul float " + h + ", " + mip);
                h = hm;
            }
            const std::string lp = b.tmp("rp"), lv = b.tmp("rv"), lim = b.tmp("rx"), lc = b.tmp("rc"),
                              lo = b.tmp("rlo"), out = b.tmp("rn");
            pre.push_back("  " + lp + " = fmul float " + v + ", " + z);
            pre.push_back("  " + lv + " = fsub float " + v + ", " + lp);
            pre.push_back("  " + lim + " = fsub float " + share[a] + ", " + h);
            pre.push_back("  " + lc + " = call float @dx.op.binary.f32(i32 36, float " + lv + ", float " + lim + ")");
            pre.push_back("  " + lo + " = call float @dx.op.binary.f32(i32 35, float " + lc + ", float " + h + ")");
            pre.push_back("  " + out + " = select i1 " + on[a] + ", float " + lo + ", float " + v);
            to[3 + static_cast<size_t>(a)] = out;
            if (s.opcode == 63 && c->args.size() >= 16)  // (SampleGrad: ddx and ddy of this axis x the share)
                for (const size_t g : {static_cast<size_t>(10 + a), static_cast<size_t>(13 + a)}) {
                    const std::string gv = value_of(c->args[g]), gp = b.tmp("rgp"), gs = b.tmp("rgs"), go = b.tmp("rg");
                    pre.push_back("  " + gp + " = fmul float " + gv + ", " + z);
                    pre.push_back("  " + gs + " = fsub float " + gv + ", " + gp);
                    pre.push_back("  " + go + " = select i1 " + on[a] + ", float " + gs + ", float " + gv);
                    to[g] = go;
                }
        }
        if (!replace_call_args(line, to)) {
            r.error = "a screen read's coordinates not found (its live coordinates)";
            return false;
        }
        edit.replace[s.line] = line;
        r.readsAt.push_back(s.read);
        ++n;
        moved += s.moved ? 1 : 0;
    }
    if (n && !m.has("@dx.op.binary.f32(") && std::none_of(decls.begin(), decls.end(), [](const std::string& l) {
            return l.find("@dx.op.binary.f32(") != std::string::npos;
        }))
        decls.push_back("declare float @dx.op.binary.f32(i32, float, float) nounwind readnone");
    if (n && !m.has("@dx.op.unary.f32(") && std::none_of(decls.begin(), decls.end(), [](const std::string& l) {
            return l.find("@dx.op.unary.f32(") != std::string::npos;
        }))
        decls.push_back("declare float @dx.op.unary.f32(i32, float) nounwind readnone");
    r.readsLive = n;
    r.readsMoved = moved;
    r.notes += "screen reads: " + std::to_string(n) + " read(s) by an index at the live share in a focus view (" +
               std::to_string(moved) + " past pos / size: an offset, a select or a clamp)" +
               (r.readsLeft ? ", " + std::to_string(r.readsLeft) + " left (" + r.readsWhy + ")" : std::string()) + "; ";
    return true;
}

// A value's name as a whole operand in `line` after `from` (not a prefix of a longer name).
size_t operand_at(const std::string& line, const std::string& v, size_t from) {
    for (size_t at = line.find(v, from); at != std::string::npos; at = line.find(v, at + 1)) {
        const size_t after = at + v.size();
        if (after >= line.size() ||
            !(std::isalnum(static_cast<unsigned char>(line[after])) || line[after] == '.' || line[after] == '_'))
            return at;
    }
    return std::string::npos;
}

// Screen tiles (Options::screenTiles): in a focus view, each lookup's divisions take the live pixel of the eye-local
// pixel v instead of v: L = (v x live + floor(frac(p) x live)) / launch (integer division), at most live - 1, p the
// focus view's position mapped to the eye's (the fraction ACE's truncation dropped: the offsets it takes off are whole
// pixels). Whole numbers but for frac(p) x live: an exact multiple stays exact, no guard needed. The eyes' tile lists are written for the region while live and the focus views' pixel is mapped at
// the launch layout. Row 14: launch x, live x, launch y, live y (0: the launch size or the key off: v exactly). A
// lookup with a division another rule rewrote is left whole, with every lookup sharing a division with it.
void scale_tile_divisions(const Module& m, const TileLookups& t, Builder& b, const Rows& rows, const std::string& focus,
                          const std::string (&pos)[2], Edit& edit, std::vector<std::string>& decls, IrEdit& r) {
    std::vector<bool> leave(t.divisions.size(), false), lookupLeft(t.lookups.size(), false);
    for (size_t i = 0; i < t.divisions.size(); ++i)
        leave[i] = edit.replace.count(t.divisions[i].line) ||
                   operand_at(m.lines[t.divisions[i].line], t.divisions[i].operand,
                              m.lines[t.divisions[i].line].find(" = ") + 3) == std::string::npos;
    for (bool again = true; again;) {
        again = false;
        for (size_t k = 0; k < t.lookups.size(); ++k) {
            if (lookupLeft[k]) continue;
            bool any = false;
            for (const int d : t.lookups[k].divisions) any = any || leave[d];
            if (!any) continue;
            lookupLeft[k] = again = true;
            for (const int d : t.lookups[k].divisions) leave[d] = true;
        }
    }
    int lookups = 0, n = 0;
    for (size_t k = 0; k < t.lookups.size(); ++k) lookups += lookupLeft[k] ? 0 : 1;
    r.tileLeft += static_cast<int>(t.lookups.size()) - lookups;
    if (lookups < static_cast<int>(t.lookups.size()))
        r.tileWhy += std::string(r.tileWhy.empty() ? "" : "; ") + "a tile division rewritten by another rule";
    std::string on, launch[2], live[2], fraction[2], last[2];
    for (size_t i = 0; i < t.divisions.size(); ++i) {
        if (leave[i]) continue;
        const TileDivision& d = t.divisions[i];
        const int a = d.axis;
        if (on.empty()) {  // (once: the row's integers, the focus test)
            const std::string w = b.emit("tw", "fptoui float " + rows.v[kTileLiveRow][0] + " to i32");
            on = b.emit("ton", "and i1 " + focus + ", " + b.emit("tnz", "icmp ne i32 " + w + ", 0"));
        }
        if (launch[a].empty()) {
            const std::string lw = b.emit("tW", "fptoui float " + rows.v[kTileLiveRow][2 * a] + " to i32");
            launch[a] = b.emit("tD", "select i1 " + on + ", i32 " + lw + ", i32 1");  // (never a division by 0)
            live[a] = b.emit("tL", "fptoui float " + rows.v[kTileLiveRow][2 * a + 1] + " to i32");
            last[a] = b.emit("tM", "add i32 " + live[a] + ", -1");
            const std::string fl = b.emit("tfl", "call float @dx.op.unary.f32(i32 27, float " + pos[a] + ")");
            const std::string fr = b.emit("tfr", "fsub float " + pos[a] + ", " + fl);
            const std::string fw = b.emit("tfw", "fmul float " + fr + ", " + rows.v[kTileLiveRow][2 * a + 1]);
            fraction[a] = b.emit("tfi", "fptoui float " + fw + " to i32");
        }
        std::string line = m.lines[d.line];
        const size_t at = operand_at(line, d.operand, line.find(" = ") + 3);
        std::vector<std::string>& pre = edit.before[d.line];
        std::string v = d.operand;
        if (d.isFloat) {
            v = b.tmp("tv");
            pre.push_back("  " + v + " = fptoui float " + d.operand + " to i32");
        }
        const std::string q = b.tmp("tq"), sum = b.tmp("tn"), div = b.tmp("tl"), cl = b.tmp("tc"), sc = b.tmp("ts");
        pre.push_back("  " + q + " = mul i32 " + v + ", " + live[a]);
        pre.push_back("  " + sum + " = add i32 " + q + ", " + fraction[a]);
        pre.push_back("  " + div + " = udiv i32 " + sum + ", " + launch[a]);
        pre.push_back("  " + cl + " = call i32 @dx.op.binary.i32(i32 40, i32 " + div + ", i32 " + last[a] + ")");
        std::string back = cl;
        if (d.isFloat) {
            back = b.tmp("tb");
            pre.push_back("  " + back + " = uitofp i32 " + cl + " to float");
        }
        const char* type = d.isFloat ? "float " : "i32 ";
        pre.push_back("  " + sc + " = select i1 " + on + ", " + type + back + ", " + type + d.operand);
        line.replace(at, d.operand.size(), sc);
        edit.replace[d.line] = line;
        ++n;
    }
    if (n && !m.has("@dx.op.binary.i32("))
        decls.push_back("declare i32 @dx.op.binary.i32(i32, i32, i32) nounwind readnone");
    if (n && !m.has("@dx.op.unary.f32(") && std::none_of(decls.begin(), decls.end(), [](const std::string& l) {
            return l.find("@dx.op.unary.f32(") != std::string::npos;
        }))
        decls.push_back("declare float @dx.op.unary.f32(i32, float) nounwind readnone");
    r.tileLookups = lookups;
    r.notes +=
        "screen tiles: " + std::to_string(lookups) + " lookup(s) at the live tile in a focus view (" +
        std::to_string(n) + " division(s))" +
        (r.tileLeft ? ", " + std::to_string(r.tileLeft) + " left (" + r.tileWhy + ")" : std::string()) +
        (r.tileStray ? ", " + std::to_string(r.tileStray) + " pixel / 16 value(s) not a lookup" : std::string()) + "; ";
}

bool declares(const Module& m, const std::string& fn) {  // fn: "@dx.op.sampleBias.f32("
    for (const std::string& l : m.lines)
        if (starts_with(l, "declare ") && l.find(fn) != std::string::npos) return true;
    return false;
}

// Texture detail per view (Options::mipBias): each implicit-LOD sample at `lines` gets row 6.y's mip levels in an eye,
// 6.z's in a focus view: Sample becomes SampleBias, SampleBias adds them to its own, SampleGrad scales its gradients by
// 2^bias (one LOD level per doubling). A Sample whose declaration is then unused loses it (the validator refuses
// unused dx.op declarations).
bool bias_samples(Module& m, const std::vector<size_t>& lines, Builder& b, const Rows& rows, const std::string& focus,
                  Edit& edit, std::vector<std::string>& decls, IrEdit& r) {
    const std::string bias =
        b.emit("mipb", "select i1 " + focus + ", float " + rows.v[kFlagRow][2] + ", float " + rows.v[kFlagRow][1]);
    std::string scale;                           // 2^bias, for SampleGrad
    std::map<std::string, std::string> biasFns;  // sampleBias.<type> -> its return type, to declare
    std::map<std::string, int> made;             // a Sample overload -> its calls made SampleBias
    int n[3] = {};
    for (const size_t i : lines) {
        const auto c = parse_call(m.lines[i], "dx.op.sample");
        const long long op = int_of(c->args[0]).value_or(-1);
        const size_t call = m.lines[i].find("call "), at = m.lines[i].find(" @", call);
        if (edit.replace.count(i) || c->lhs.empty() || call == std::string::npos || at == std::string::npos)
            continue;  // (a line another rule rewrote: a screen mask's read, at one mip)
        const std::string ret = m.lines[i].substr(call + 5, at - call - 5);
        std::vector<std::string> args = c->args;
        std::string fn = c->fn;
        std::vector<std::string>& pre = edit.before[i];
        if (op == 60) {
            fn = "dx.op.sampleBias." + c->fn.substr(std::strlen("dx.op.sample."));
            args[0] = "i32 61";
            args.insert(args.begin() + 10, "float " + bias);
            biasFns[fn] = ret;
            ++made[c->fn];
            ++n[0];
        } else if (op == 61) {
            const std::string sum = b.tmp("mipa");
            pre.push_back("  " + sum + " = fadd float " + value_of(args[10]) + ", " + bias);
            args[10] = "float " + sum;
            ++n[1];
        } else {
            if (scale.empty()) scale = b.emit("mips", "call float @dx.op.unary.f32(i32 21, float " + bias + ")");
            for (int g = 10; g < 16; ++g) {
                if (value_of(args[g]) == "undef") continue;
                const std::string s = b.tmp("mipg");
                pre.push_back("  " + s + " = fmul float " + value_of(args[g]) + ", " + scale);
                args[g] = "float " + s;
            }
            ++n[2];
        }
        std::string joined;
        for (size_t a = 0; a < args.size(); ++a) joined += (a ? ", " : "") + args[a];
        const size_t comment = c->tail.find(';');
        const std::string tail = comment == std::string::npos ? c->tail : trim(c->tail.substr(0, comment));
        edit.replace[i] = c->indent + c->lhs + " = call " + ret + " @" + fn + "(" + joined + ")" + tail;
    }
    for (const auto& [fn, ret] : biasFns)
        if (!declares(m, "@" + fn + "("))
            decls.push_back("declare " + ret + " @" + fn +
                            "(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, "
                            "float, float) nounwind readonly");
    if (!scale.empty() && !declares(m, "@dx.op.unary.f32("))
        decls.push_back("declare float @dx.op.unary.f32(i32, float) nounwind readnone");
    // A Sample overload every call of which became SampleBias: its declaration goes.
    for (const auto& [fn, count] : made) {
        int calls = 0;
        size_t decl = SIZE_MAX;
        for (size_t i = 0; i < m.lines.size(); ++i) {
            if (m.lines[i].find("@" + fn + "(") == std::string::npos) continue;
            if (starts_with(m.lines[i], "declare "))
                decl = i;
            else
                ++calls;
        }
        if (calls == count && decl != SIZE_MAX) m.lines[decl].clear();
    }
    r.mipBiased = n[0] + n[1] + n[2];
    r.notes += "mip bias per view: " + std::to_string(n[0]) + " Sample, " + std::to_string(n[1]) + " SampleBias, " +
               std::to_string(n[2]) + " SampleGrad; ";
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

ProducerShape producer_shape(const std::string& ir) {
    ProducerShape out;
    Module m;
    m.load(ir);
    Entry e;
    if (!read_entry(m, e, out.why)) return out;
    if (e.stage != "ps") return out.why = "not a pixel shader", out;
    Body body;
    if (!find_body(m, e, body, out.why)) return out;
    const Fn fn(m, body);
    ProducerShape shape = producer_shape_of(m, e, fn, texcoord_reads(m, e, body, fn));
    if (const Element* pos = find_kind(e.in, kKindPosition))
        for (size_t i = body.begin; i < body.end && !shape.readsPosition; ++i) {
            const auto c = parse_call(m.lines[i], "dx.op.loadInput.");
            shape.readsPosition = c && c->args.size() == 5 && int_of(c->args[1]).value_or(-1) == pos->id &&
                                  int_of(c->args[3]).value_or(9) < 2;
        }
    return shape;
}

FinalPassReads final_pass_reads(const std::string& ir) {
    FinalPassReads out;
    Module m;
    m.load(ir);
    Entry e;
    if (!read_entry(m, e, out.why)) return out;
    if (e.stage != "ps") return out.why = "not a pixel shader", out;
    Body body;
    if (!find_body(m, e, body, out.why)) return out;
    const Fn fn(m, body);
    auto texcoord = [](const std::string& name) {
        std::string u = name;
        for (char& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return u == "TEXCOORD";
    };
    const Element* pos = find_kind(e.in, kKindPosition);
    std::map<std::string, std::pair<int, int>> tc;  // a TEXCOORD's loads (row 0): value -> (element, column)
    std::map<std::string, int> posAt;               // SV_Position's x and y loads: value -> column
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.loadInput.");
        if (!c || c->args.size() != 5) continue;
        const int id = static_cast<int>(int_of(c->args[1]).value_or(-1));
        if (pos && id == pos->id) {
            const long long col = int_of(c->args[3]).value_or(-1);
            if (c->lhs.empty() || (col != 0 && col != 1))
                out.readsPosition = true;  // (z, w, or a load whose value isn't named: refused)
            else
                posAt[c->lhs] = static_cast<int>(col);
            continue;
        }
        if (c->lhs.empty() || c->fn != "dx.op.loadInput.f32" || int_of(c->args[2]).value_or(-1) != 0) continue;
        for (const Element& el : e.in)
            if (el.id == id && el.kind == 0 && texcoord(el.name))
                tc[c->lhs] = {id, static_cast<int>(int_of(c->args[3]).value_or(-1))};
    }
    // SV_Position's x and y may only become a TextureLoad's pixel: (fptosi|fptoui)(x) at the x coordinate, (same)(y)
    // at y, a floor (Round_ni) before the conversion allowed. Any other use of either: read (refused as before).
    auto usesOf = [&](const std::string& v, size_t defLine) {
        std::vector<size_t> at;
        for (size_t i = body.begin; i < body.end; ++i) {
            if (i == defLine) continue;
            const std::string& t = m.lines[i];
            for (size_t k = t.find(v); k != std::string::npos; k = t.find(v, k + 1)) {
                const size_t end = k + v.size();
                const bool word = end >= t.size() ||
                                  !(std::isalnum(static_cast<unsigned char>(t[end])) || t[end] == '_' || t[end] == '.');
                if (word && (k == 0 || t[k - 1] != '%')) {
                    at.push_back(i);
                    break;
                }
            }
        }
        return at;
    };
    auto defOf = [&](const std::string& v) {
        const auto it = fn.def.find(v);
        return it == fn.def.end() ? size_t(-1) : it->second;
    };
    auto lhsOf = [&](size_t line) {
        const std::string t = trim(m.lines[line]);
        const size_t eq = t.find(" = ");
        return eq == std::string::npos || t.empty() || t[0] != '%' ? std::string() : t.substr(0, eq);
    };
    std::map<std::string, int> pixelAt;  // the converted x and y: value -> column
    for (const auto& [pv, col] : posAt) {
        std::vector<std::pair<std::string, size_t>> work{{pv, defOf(pv)}};  // (the load, then a floor of it)
        for (size_t w = 0; w < work.size() && !out.readsPosition; ++w)
            for (const size_t line : usesOf(work[w].first, work[w].second)) {
                const std::string t = trim(m.lines[line]), lhs = lhsOf(line);
                const auto cv = parse_call(m.lines[line], "dx.op.unary.f32");
                const bool conv =
                    !lhs.empty() && (t.find(" = fptosi float " + work[w].first + " to i32") != std::string::npos ||
                                     t.find(" = fptoui float " + work[w].first + " to i32") != std::string::npos);
                if (conv) {
                    pixelAt[lhs] = col;
                } else if (w == 0 && cv && cv->args.size() == 2 && int_of(cv->args[0]).value_or(-1) == 27 &&
                           last_word_of(cv->args[1]) == work[w].first && !cv->lhs.empty()) {
                    work.push_back({cv->lhs, line});  // (floor: its conversion follows)
                } else {
                    out.readsPosition = true;
                    break;
                }
            }
    }
    for (const auto& [xv, col] : pixelAt) {  // (each converted value: a TextureLoad's own coordinate, nothing else)
        for (const size_t line : usesOf(xv, defOf(xv))) {
            const auto c = parse_call(m.lines[line], "dx.op.textureLoad.");
            int hits = 0;
            if (c)
                for (size_t k = 0; k < c->args.size(); ++k) hits += last_word_of(c->args[k]) == xv ? 1 : 0;
            if (!c || c->args.size() < 9 || hits != 1 || last_word_of(c->args[3 + static_cast<size_t>(col)]) != xv) {
                out.readsPosition = true;
                break;
            }
        }
    }
    auto add = [](std::vector<uint32_t>& v, uint32_t b) {
        if (std::find(v.begin(), v.end(), b) == v.end()) v.push_back(b);
    };
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 2) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        // Sample*, TextureLoad, GetDimensions, TextureGather(Cmp), CalculateLOD
        const bool sample = is_sample_op(op);
        if (!sample && op != 66 && op != 72 && op != 73 && op != 74 && op != 81) continue;
        const auto h = handle_of(fn, last_word_of(c->args[1]));
        uint32_t space = 0, lower = 0;
        long long n = 0;
        if (!h || h->cls != 0 || !is_literal(h->index) || !range_binding(m, e, 0, h->range, space, lower, n)) {
            ++out.unknown;
            continue;
        }
        const uint32_t b = space << 16 | static_cast<uint32_t>(std::atoll(h->index.c_str()));
        auto noOffset = [&](size_t k) {
            const std::string w = c->args.size() > k ? last_word_of(c->args[k]) : "0";
            return w == "0" || w == "undef";
        };
        const auto x = sample && c->args.size() > 9 ? tc.find(last_word_of(c->args[3])) : tc.end();
        const auto y = sample && c->args.size() > 9 ? tc.find(last_word_of(c->args[4])) : tc.end();
        const bool atUv = x != tc.end() && y != tc.end() && x->second.first == y->second.first &&
                          x->second.second == 0 && y->second.second == 1 && noOffset(7) && noOffset(8);
        const auto px = op == 66 && c->args.size() >= 9 ? pixelAt.find(last_word_of(c->args[3])) : pixelAt.end();
        const auto py = op == 66 && c->args.size() >= 9 ? pixelAt.find(last_word_of(c->args[4])) : pixelAt.end();
        const std::string mip = op == 66 && c->args.size() >= 9 ? last_word_of(c->args[2]) : "";
        const bool atPixel = px != pixelAt.end() && py != pixelAt.end() && px->second == 0 && py->second == 1 &&
                             (mip == "0" || mip == "undef") && noOffset(5) && noOffset(6) && noOffset(7) && noOffset(8);
        if (atPixel) ++out.pixelLoads;
        add(atUv ? out.direct : atPixel ? out.pixel : out.other, b);
    }
    return out;
}

// Where a sample's texture comes from: its register (a literal index is the register), else the constant-buffer value
// its index is (directly, or plus the range's first register).
static ComputeProducerShape::Read compute_read_of(const Module& m, const Entry& e, const Fn& fn, const HandleOf& h) {
    ComputeProducerShape::Read r;
    long long n = 0;
    range_binding(m, e, 0, h.range, r.space, r.reg, n);
    if (is_literal(h.index)) {
        r.reg = static_cast<uint32_t>(std::atoll(h.index.c_str()));
        return r;
    }
    r.bindless = true;
    std::string v = h.index;
    for (int hop = 0; hop < 2; ++hop) {
        const auto d = fn.inst(v);
        if (!d) break;
        if (d->op == "add" && d->args.size() == 2 && is_literal(d->args[0]) != is_literal(d->args[1])) {
            v = is_literal(d->args[0]) ? d->args[1] : d->args[0];
            continue;
        }
        if (d->op != "extractvalue" || d->args.size() != 2 || !is_literal(d->args[1])) break;
        const auto load = fn.inst(d->args[0]);
        if (!load || load->fn.rfind("dx.op.cbufferLoadLegacy.", 0) != 0 || load->args.size() != 3 ||
            !is_literal(load->args[2]))
            break;
        const auto cb = handle_of(fn, load->args[1]);
        long long k = 0;
        if (!cb || !range_binding(m, e, 2, cb->range, r.cbSpace, r.cbReg, k)) break;
        if (is_literal(cb->index)) r.cbReg = static_cast<uint32_t>(std::atoll(cb->index.c_str()));
        r.cbRow = std::atoi(load->args[2].c_str());
        r.cbComp = std::atoi(d->args[1].c_str());
        break;
    }
    return r;
}

ComputeProducerShape compute_producer_shape(const std::string& ir) {
    ComputeProducerShape out;
    Module m;
    m.load(ir);
    Entry e;
    if (!read_entry(m, e, out.why)) return out;
    if (e.stage != "cs") return out.why = "not a compute shader", out;
    Body body;
    if (!find_body(m, e, body, out.why)) return out;
    const Fn fn(m, body);
    std::map<std::string, int> tid;  // dx.op.threadId values -> component
    for (size_t i = body.begin; i < body.end; ++i)
        if (const auto c = parse_call(m.lines[i], "dx.op.threadId.");
            c && c->args.size() == 2 && !c->lhs.empty() && int_of(c->args[0]).value_or(-1) == 93)
            tid[c->lhs] = static_cast<int>(int_of(c->args[1]).value_or(-1));
    if (tid.empty()) return out.why = "no thread id read", out;
    // A value made from one thread id component, literals and constant-buffer values only (any arithmetic or cast):
    // that component, else -1. The constant-buffer registers it used are collected.
    struct Th {
        int comp = -1;
        std::set<std::pair<std::string, int>> cb;
    };
    std::map<std::string, Th> memo;
    std::function<Th(const std::string&)> thread = [&](const std::string& v) -> Th {
        if (const auto it = memo.find(v); it != memo.end()) return it->second;
        memo[v];  // (a cycle through a phi stops here)
        Th r;
        if (const auto it = tid.find(v); it != tid.end()) return memo[v] = Th{it->second, {}};
        const auto def = fn.def.find(v);
        if (def == fn.def.end()) return r;
        const std::string t = trim(m.lines[def->second]);
        const std::string rhs = t.substr(t.find(" = ") + 3);
        const auto d = parse_inst(rhs);
        static const std::set<std::string> kCasts = {"uitofp", "sitofp", "fptoui", "fptosi", "zext", "sext", "trunc"};
        static const std::set<std::string> kMath = {"fadd", "fsub", "fmul", "add", "sub", "mul", "shl", "lshr", "or"};
        std::vector<std::string> args;
        if (kCasts.count(d.op)) {
            const size_t to = rhs.find(" to ");
            if (to == std::string::npos) return r;
            args.push_back(last_word_of(rhs.substr(0, to)));
        } else if (kMath.count(d.op) || (d.fn == "dx.op.tertiary.f32" && d.args.size() == 4 && d.args[0] == "46")) {
            args.assign(d.args.begin() + (d.fn.empty() ? 0 : 1), d.args.end());
        } else if (d.op == "extractvalue" && d.args.size() == 2) {
            const auto load = fn.inst(d.args[0]);
            if (load && load->fn.rfind("dx.op.cbufferLoadLegacy.", 0) == 0 && load->args.size() == 3 &&
                is_literal(load->args[2]))
                r.cb.insert({load->args[1], std::atoi(load->args[2].c_str())});
            return memo[v] = r;  // (comp -1: a constant, not the thread's)
        } else {
            return r;
        }
        bool any = false;
        for (const std::string& a : args) {
            if (is_literal(a)) continue;
            const Th sub = thread(a);
            // (comp -1 with no constant: made from something other than the thread or constants)
            if (sub.comp < 0 && sub.cb.empty()) return r;
            if (sub.comp >= 0) {
                if (any && sub.comp != r.comp) return Th{};
                r.comp = sub.comp;
                any = true;
            }
            r.cb.insert(sub.cb.begin(), sub.cb.end());
        }
        if (!any) r.comp = -1;
        return memo[v] = r;
    };
    TexcoordReads t;  // (the thread's UV standing in for TEXCOORD: producer_shape_of reads only tc and reads)
    std::set<std::pair<std::string, int>> rows;
    bool stored = false;
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 5) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        const auto h = handle_of(fn, last_word_of(c->args[1]));
        if (!h) continue;
        if (op == 67 && h->cls == 1 && !stored) {  // TextureStore at the thread's own pixel
            const Th x = thread(last_word_of(c->args[2])), y = thread(last_word_of(c->args[3]));
            long long n = 0;
            if (x.comp == 0 && y.comp == 1 && is_literal(h->index) &&
                range_binding(m, e, 1, h->range, out.uavSpace, out.uavReg, n)) {
                out.uavReg = static_cast<uint32_t>(std::atoll(h->index.c_str()));  // (the index is the register)
                stored = true;
                rows.insert(x.cb.begin(), x.cb.end());
                rows.insert(y.cb.begin(), y.cb.end());
            }
            continue;
        }
        if (!is_sample_op(op) || c->args.size() < 5 || h->cls != 0) continue;
        const std::string u = last_word_of(c->args[3]), v = last_word_of(c->args[4]);
        const Th x = thread(u), y = thread(v);
        // (a UV: made with at least one constant-buffer value, a size, besides the thread id)
        if (x.comp != 0 || y.comp != 1 || x.cb.empty() || y.cb.empty()) continue;
        t.tc[u] = {0, 0};
        t.tc[v] = {0, 1};
        TexcoordReads::Read r;
        r.line = i;
        r.coord[0] = u;
        r.coord[1] = v;
        r.handle = *h;
        r.result = c->lhs;
        t.reads.push_back(r);
        rows.insert(x.cb.begin(), x.cb.end());
        rows.insert(y.cb.begin(), y.cb.end());
        const ComputeProducerShape::Read at = compute_read_of(m, e, fn, *h);
        if (std::none_of(out.uvReads.begin(), out.uvReads.end(), [&](const ComputeProducerShape::Read& o) {
                return o.space == at.space && o.reg == at.reg && o.bindless == at.bindless && o.cbRow == at.cbRow &&
                       o.cbComp == at.cbComp && o.cbReg == at.cbReg && o.cbSpace == at.cbSpace;
            }))
            out.uvReads.push_back(at);
    }
    out.reads = static_cast<int>(t.reads.size());
    if (t.reads.empty()) return out.why = "no texture sampled at a UV made from the thread id", out;
    const ProducerShape s = producer_shape_of(m, e, fn, t);
    if (!s.found)
        return out.why =
                   "no position rebuilt from the depth at the thread's UV and 2 uv - 1 by a 4x4 block of one "
                   "buffer, divided by its w",
               out;
    if (!stored) return out.why = "nothing stored at the thread's own pixel", out;
    out.cbSpace = s.cbSpace;
    out.cbReg = s.cbReg;
    out.block = s.block;
    for (const auto& [h, reg] : rows)
        if (std::find(out.uvRows.begin(), out.uvRows.end(), reg) == out.uvRows.end()) out.uvRows.push_back(reg);
    std::sort(out.uvRows.begin(), out.uvRows.end());
    out.found = true;
    return out;
}

// ---- a game's MSAA resolve with history (made again for the focus views) ----

namespace {
// A field of a resource range's metadata node (class 0 SRV, 1 UAV, 2 CBV): 6 is an SRV's or UAV's shape (3: 2D MS),
// a CBV's size in bytes. -1: not there.
long long range_field(const Module& m, const Entry& e, long long cls, long long rangeId, size_t field) {
    const int res = ref_of(e.entry.ops[3]);
    const auto lists = res >= 0 ? m.node(res) : std::nullopt;
    if (!lists || lists->ops.size() != 4 || cls < 0 || cls > 3) return -1;
    const int l = ref_of(lists->ops[static_cast<size_t>(cls)]);
    const auto list = l >= 0 ? m.node(l) : std::nullopt;
    if (!list) return -1;
    for (const std::string& r : list->ops) {
        const auto t = m.node(ref_of(r));
        if (!t || t->ops.size() <= field || int_of(t->ops[0]).value_or(-1) != rangeId) continue;
        return int_of(t->ops[field]).value_or(-1);
    }
    return -1;
}
}  // namespace

MsaaResolveShape msaa_resolve_shape(const std::string& ir, bool mip0Only) {
    MsaaResolveShape out;
    Module m;
    m.load(ir);
    Entry e;
    if (!read_entry(m, e, out.why)) return out;
    if (e.stage != "cs") return out.why = "not a compute shader", out;
    Body body;
    if (!find_body(m, e, body, out.why)) return out;
    const Fn fn(m, body);
    struct Bound {
        long long cls = -1, kind = -1, range = -1;
        uint32_t space = 0, reg = 0;
    };
    const auto bound = [&](const std::string& v) -> std::optional<Bound> {
        const auto h = handle_of(fn, v);
        if (!h || !is_literal(h->index)) return std::nullopt;
        uint32_t space = 0, lower = 0;
        long long count = 0;
        if (!range_binding(m, e, static_cast<int>(h->cls), h->range, space, lower, count)) return std::nullopt;
        Bound b;
        b.cls = h->cls;
        b.range = h->range;
        b.space = space;
        b.reg = static_cast<uint32_t>(int_of("i " + h->index).value_or(lower));
        b.kind = range_field(m, e, h->cls, h->range, 6);
        return b;
    };
    // What a value is made from: constant-buffer components (register x 4 + component), thread id components, the
    // handles of the texture reads it takes (not followed into their coordinates).
    struct Src {
        std::set<int> cb, tid;
        std::set<std::string> loads;
        std::string cbHandle;
    };
    std::map<std::string, Src> memo;
    std::function<const Src&(const std::string&)> src = [&](const std::string& v) -> const Src& {
        if (const auto it = memo.find(v); it != memo.end()) return it->second;
        memo[v];  // (a cycle through a phi stops here)
        const auto def = fn.def.find(v);
        if (def == fn.def.end()) return memo[v];
        const std::string t = trim(m.lines[def->second]);
        const std::string rhs = t.substr(t.find(" = ") + 3);
        const Inst d = parse_inst(rhs);
        Src r;
        if (d.op == "call" && d.fn.rfind("dx.op.threadId.", 0) == 0 && d.args.size() == 2) {
            r.tid.insert(static_cast<int>(int_of("i " + d.args[1]).value_or(-1)));
            return memo[v] = r;
        }
        if (d.op == "extractvalue" && d.args.size() == 2) {
            if (const auto load = fn.inst(d.args[0])) {
                if (load->fn.rfind("dx.op.cbufferLoadLegacy.", 0) == 0 && load->args.size() == 3 &&
                    is_literal(load->args[2])) {
                    r.cb.insert(std::atoi(load->args[2].c_str()) * 4 + std::atoi(d.args[1].c_str()));
                    r.cbHandle = load->args[1];
                    return memo[v] = r;
                }
                if (load->fn.rfind("dx.op.textureLoad.", 0) == 0 || load->fn.rfind("dx.op.sample", 0) == 0) {
                    if (load->args.size() > 1) r.loads.insert(load->args[1]);
                    return memo[v] = r;
                }
            }
        }
        for (size_t i = 0; (i = rhs.find('%', i)) != std::string::npos;) {
            size_t j = i + 1;
            while (j < rhs.size() &&
                   (std::isalnum(static_cast<unsigned char>(rhs[j])) || rhs[j] == '.' || rhs[j] == '_'))
                ++j;
            const std::string name = rhs.substr(i, j - i);
            i = j;
            if (name == v || name.rfind("%dx.", 0) == 0 || name.rfind("%hostlayout", 0) == 0 ||
                name.rfind("%class", 0) == 0 || name.rfind("%\"", 0) == 0)
                continue;
            const Src s = src(name);  // (a copy: the map may grow)
            r.cb.insert(s.cb.begin(), s.cb.end());
            r.tid.insert(s.tid.begin(), s.tid.end());
            r.loads.insert(s.loads.begin(), s.loads.end());
            if (r.cbHandle.empty()) r.cbHandle = s.cbHandle;
        }
        return memo[v] = r;
    };
    const auto cb_comp = [&](const std::string& v) {  // a constant-buffer component read as it is, else -1
        const auto d = fn.inst(v);
        if (!d || d->op != "extractvalue" || d->args.size() != 2) return -1;
        const auto load = fn.inst(d->args[0]);
        if (!load || load->fn.rfind("dx.op.cbufferLoadLegacy.", 0) != 0 || load->args.size() != 3 ||
            !is_literal(load->args[2]))
            return -1;
        return std::atoi(load->args[2].c_str()) * 4 + std::atoi(d->args[1].c_str());
    };
    // A cast's operand ("uitofp i32 %6 to float": %6), with its opcode; empty: not a cast.
    const auto cast_of = [&](const std::string& v, std::string& op) {
        const auto def = fn.def.find(v);
        if (def == fn.def.end()) return std::string();
        const std::string t = trim(m.lines[def->second]);
        const std::string rhs = t.substr(t.find(" = ") + 3);
        op = rhs.substr(0, rhs.find(' '));
        const size_t to = rhs.find(" to ");
        return to == std::string::npos ? std::string() : last_word_of(rhs.substr(0, to));
    };
    const auto thread_float = [&](const std::string& v, int axis) {  // uitofp(threadId(axis))
        std::string op;
        const std::string a = cast_of(v, op);
        if (a.empty() || (op != "uitofp" && op != "sitofp")) return false;
        const auto t = fn.inst(a);
        return t && t->fn.rfind("dx.op.threadId.", 0) == 0 && t->args.size() == 2 &&
               int_of("i " + t->args[1]).value_or(-1) == axis;
    };
    // The one texture stored, at the thread id plus a constant-buffer offset (per axis).
    std::optional<Call> store;
    std::vector<std::pair<std::string, Bound>> loads;  // every texture read: its handle and binding
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 2) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        if (op == 67) {
            if (store) return out.why = "more than one texture store", out;
            store = c;
        } else if (op == 66 || (op >= 60 && op <= 65)) {
            const std::string h = last_word_of(c->args[1]);
            if (const auto b = bound(h)) loads.emplace_back(h, *b);
        }
    }
    if (!store || store->args.size() < 5) return out.why = "no texture store", out;
    const auto uav = bound(last_word_of(store->args[1]));
    if (!uav || uav->cls != 1) return out.why = "its store's texture isn't a UAV of the module's resources", out;
    int ms = -1;
    for (size_t k = 0; k < loads.size(); ++k)
        if (loads[k].second.cls == 0 && loads[k].second.kind == 3) {
            if (ms >= 0 && loads[ms].second.reg != loads[k].second.reg)
                return out.why = "more than one Texture2DMS read", out;
            ms = static_cast<int>(k);
        }
    if (ms < 0) return out.why = "no Texture2DMS read", out;
    int off[2] = {-1, -1};
    for (int axis = 0; axis < 2; ++axis) {
        std::string castOp;
        const std::string from = cast_of(last_word_of(store->args[2 + axis]), castOp);
        if (from.empty() || (castOp != "fptoui" && castOp != "fptosi"))
            return out.why = "its stored pixel isn't a float made into an integer (a thread id plus an offset)", out;
        const auto sum = fn.inst(from);
        if (!sum || sum->op != "fadd" || sum->args.size() != 2)
            return out.why =
                       "its stored pixel isn't the thread id plus an offset from its constants (an atlas-wide "
                       "resolve)",
                   out;
        for (int s = 0; s < 2; ++s)
            if (thread_float(sum->args[s], axis) && cb_comp(sum->args[1 - s]) >= 0)
                off[axis] = cb_comp(sum->args[1 - s]);
        if (off[axis] < 0)
            return out.why =
                       "its stored pixel isn't the thread id plus an offset from its constants (an atlas-wide "
                       "resolve)",
                   out;
    }
    if (off[0] % 4 != 0 || off[1] != off[0] + 1)
        return out.why = "its offset isn't the x and y of one register (the size beside it)", out;
    const int row = off[0] / 4;
    // The thread id checked against the size (z, w of that register).
    bool sized = false;
    for (const auto& [v, line] : fn.def) {
        const auto d = fn.inst(v);
        if (!d || d->op != "fcmp" || d->args.size() != 2) continue;
        for (int s = 0; s < 2; ++s)
            sized = sized || (thread_float(d->args[s], 0) && cb_comp(d->args[1 - s]) == row * 4 + 2);
    }
    if (!sized) return out.why = "its thread id isn't checked against the size beside the offset", out;
    // The previous projection's divide: x (y) over w of one block, the position it projects made with another.
    const auto runs = [](const std::set<int>& cb) {
        std::set<int> regs, r;
        for (const int x : cb) regs.insert(x / 4);
        for (const int x : regs)
            if (regs.count(x + 1) && regs.count(x + 2) && regs.count(x + 3)) r.insert(x);
        return r;
    };
    const auto comps_in = [](const std::set<int>& cb, int b0) {
        std::set<int> c;
        for (const int x : cb)
            if (x / 4 >= b0 && x / 4 <= b0 + 3) c.insert(x % 4);
        return c;
    };
    int inv = -1, prev = -1, axes = 0;
    std::string prevW;
    for (const auto& [v, line] : fn.def) {
        const auto d = fn.inst(v);
        if (!d || d->op != "fdiv" || d->args.size() != 2) continue;
        const Src &n = src(d->args[0]), &w = src(d->args[1]);
        const std::set<int> rw = runs(w.cb);
        for (const int p : rw) {
            if (comps_in(w.cb, p) != std::set<int>{3}) continue;
            const std::set<int> cn = comps_in(n.cb, p);
            if (cn.size() != 1 || *cn.begin() > 1) continue;
            for (const int i : rw)
                if (i + 3 < p || i > p + 3) {
                    if (prev >= 0 && (prev != p || inv != i)) return out.why = "two previous projections", out;
                    prev = p, inv = i;
                    axes |= 1 << *cn.begin();
                    prevW = d->args[1];
                }
        }
    }
    if (axes != 3) return out.why = "no position projected by a second block (the previous frame's) in x and y", out;
    bool guarded = false;
    for (const auto& [v, line] : fn.def)
        if (const auto d = fn.inst(v); d && d->op == "fcmp" && d->args.size() == 2)
            guarded = guarded || d->args[0] == prevW || d->args[1] == prevW;
    if (!guarded) return out.why = "the previous position's w isn't checked (a history reset couldn't be told)", out;
    // The inverse: a column per register, x by the thread's x over the size, y by its y, z by a depth read.
    std::string factor[3];
    for (const auto& [v, line] : fn.def) {
        const auto d = fn.inst(v);
        if (!d) continue;
        std::vector<std::string> f;
        if (d->op == "fmul" && d->args.size() == 2)
            f = d->args;
        else if (d->op == "call" && d->fn == "dx.op.tertiary.f32" && d->args.size() == 4 && d->args[0] == "46")
            f = {d->args[1], d->args[2]};
        if (f.size() != 2) continue;
        for (int s = 0; s < 2; ++s)
            for (int k = 0; k < 3; ++k)
                if (cb_comp(f[s]) == (inv + k) * 4 && factor[k].empty()) factor[k] = f[1 - s];
    }
    if (factor[0].empty() || factor[1].empty() || factor[2].empty())
        return out.why = "the inverse block's columns aren't each multiplied by one input", out;
    const Src &fx = src(factor[0]), &fy = src(factor[1]), &fz = src(factor[2]);
    if (fx.tid != std::set<int>{0} || !fx.cb.count(row * 4 + 2) || fx.cb.count(row * 4))
        return out.why = "the rebuilt x isn't the thread's x over the size", out;
    if (fy.tid != std::set<int>{1} || !fy.cb.count(row * 4 + 3) || fy.cb.count(row * 4 + 1))
        return out.why = "the rebuilt y isn't the thread's y over the size", out;
    if (fz.loads.size() != 1) return out.why = "the rebuilt depth isn't one texture read", out;
    const auto depth = bound(*fz.loads.begin());
    if (!depth || depth->cls != 0 || depth->kind == 3) return out.why = "the depth read isn't a 2D texture", out;
    // y up: 1 - 2v (an fsub from 1 on its way), as the focus boxes are told.
    bool yUp = false;
    {
        std::vector<std::string> todo{factor[1]};
        std::set<std::string> seen;
        while (!todo.empty() && seen.size() < 32) {
            const std::string v = todo.back();
            todo.pop_back();
            if (!seen.insert(v).second) continue;
            const auto d = fn.inst(v);
            if (!d) continue;
            if (d->op == "fsub" && d->args.size() == 2 && float_is(d->args[0], 1.0)) yUp = true;
            for (const std::string& a : d->args)
                if (!is_literal(a)) todo.push_back(a);
        }
    }
    // The history: a 2D read whose coordinates come from the previous projection.
    int history = -1;
    for (size_t i = body.begin; i < body.end; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 4) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        if (op != 66 && !(op >= 60 && op <= 65)) continue;
        const auto b = bound(last_word_of(c->args[1]));
        if (!b || b->cls != 0 || b->kind == 3 || b->reg == depth->reg) continue;
        // (a load's x after srv and mip, a sample's after srv and sampler)
        const Src& at = src(last_word_of(c->args[3]));
        if (comps_in(at.cb, prev).empty()) continue;
        if (history >= 0 && static_cast<uint32_t>(history) != b->reg) return out.why = "two history reads", out;
        history = static_cast<int>(b->reg);
    }
    if (history < 0) return out.why = "no history read where the previous projection lands", out;
    // The core stands in one-mip textures of its own for the depth and the history: every read of them must be a load
    // of mip 0 (a literal) or a sample at level 0, never another mip (ACE's depth input is a 12-mip texture).
    for (size_t i = body.begin; i < body.end && mip0Only; ++i) {
        const auto c = parse_call(m.lines[i], "dx.op.");
        if (!c || c->args.size() < 3) continue;
        const int op = static_cast<int>(int_of(c->args[0]).value_or(-1));
        if (op != 66 && !(op >= 60 && op <= 65)) continue;
        const auto b = bound(last_word_of(c->args[1]));
        if (!b || b->cls != 0 || (b->reg != depth->reg && b->reg != static_cast<uint32_t>(history))) continue;
        const bool mip0 = op == 66   ? is_literal(last_word_of(c->args[2])) && int_of(c->args[2]).value_or(-1) == 0
                          : op == 62 ? c->args.size() > 10 && float_is(last_word_of(c->args[10]), 0.0)
                                     : false;
        if (!mip0)
            return out.why = b->reg == depth->reg ? "its depth read isn't of mip 0 (a load at mip 0 or a sample at "
                                                    "level 0): a one-mip copy can't stand in"
                                                  : "its history read isn't of mip 0: a one-mip copy can't stand in",
                   out;
    }
    const auto cbb = bound(src(factor[0]).cbHandle);
    if (!cbb || cbb->cls != 2) return out.why = "its constant buffer's binding isn't in the module", out;
    for (size_t i = body.begin; i < body.end; ++i) {  // (the sample count: the loop's bound, for the log)
        const auto t = trim(m.lines[i]);
        for (const uint32_t n : {2u, 4u, 8u, 16u})
            if (t.find("icmp eq i32 ") != std::string::npos && t.size() > 3 &&
                t.substr(t.rfind(' ') + 1) == std::to_string(n))
                out.samples = out.samples ? out.samples : n;
    }
    out.cbSpace = cbb->space;
    out.cbReg = cbb->reg;
    const long long size = range_field(m, e, 2, cbb->range, 6);
    out.cbSize = size > 0 ? static_cast<uint32_t>(size) : 0;
    out.offsetRow = row;
    out.offsetComp = 0;
    out.inverse = inv;
    out.previous = prev;
    out.yUp = yUp;
    out.msReg = loads[ms].second.reg;
    out.depthReg = depth->reg;
    out.historyReg = static_cast<uint32_t>(history);
    out.uavReg = uav->reg;
    if (!out.cbSize) return out.why = "its constant buffer's size isn't in the module", out;
    if (loads[ms].second.space || depth->space || uav->space || out.cbSpace)
        return out.why = "a binding outside space 0", out;
    out.found = true;
    return out;
}

// kDivisorFromRow: line by line on the IR text (one CBV handle, createHandle). Each uitofp of an extractvalue of the
// row's i32 load, in a component asked, whose every use is an fdiv's divisor, takes a load of divSrcRow instead
// (inserted before it). Refused unless every component asked has at least one.
IrEdit divisor_from_row(const std::string& ir, const Options& o) {
    IrEdit r;
    if (ir.find("%sq.") != std::string::npos) {
        r.error = "already rewritten (%sq. values present)";
        return r;
    }
    std::vector<std::string> lines;
    {
        std::istringstream in(ir);
        for (std::string line; std::getline(in, line);) lines.push_back(line);
    }
    auto def = [](const std::string& line) {  // "%x = ..." -> "%x"
        const size_t a = line.find_first_not_of(' ');
        if (a == std::string::npos || line[a] != '%') return std::string();
        const size_t e = line.find(' ', a);
        return e != std::string::npos && line.compare(e, 3, " = ") == 0 ? line.substr(a, e - a) : std::string();
    };
    auto uses = [&](const std::string& v, size_t self) {  // every line naming v as an operand
        std::vector<size_t> at;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i == self) continue;
            for (size_t p = lines[i].find(v); p != std::string::npos; p = lines[i].find(v, p + 1)) {
                const size_t e = p + v.size();
                if (e >= lines[i].size() || !(std::isalnum(static_cast<unsigned char>(lines[i][e])) ||
                                              lines[i][e] == '.' || lines[i][e] == '_')) {
                    at.push_back(i);
                    break;
                }
            }
        }
        return at;
    };
    std::string handle;
    int handles = 0;
    for (const std::string& line : lines)
        if (line.find("@dx.op.createHandle(i32 57, i8 2,") != std::string::npos) handle = def(line), ++handles;
    if (handles != 1 || handle.empty()) {
        r.error = handles ? "more than one constant buffer handle" : "no constant buffer made by createHandle";
        return r;
    }
    const std::string load =
        "@dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle " + handle + ", i32 " + std::to_string(o.divRow) + ")";
    uint32_t done = 0;
    int edits = 0;
    std::vector<std::pair<size_t, std::string>> inserts;  // (before line, text)
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find(load) == std::string::npos) continue;
        const std::string row = def(lines[i]);
        for (size_t j : uses(row, i)) {
            const std::string& ev = lines[j];
            const std::string head = "extractvalue %dx.types.CBufRet.i32 " + row + ", ";
            const size_t at = ev.find(head);
            if (at == std::string::npos) continue;
            const int comp = std::atoi(ev.c_str() + at + head.size());
            if (comp < 0 || comp > 3 || !(o.divComps >> comp & 1)) continue;
            const std::string val = def(ev);
            for (size_t k : uses(val, j)) {
                const std::string conv = "uitofp i32 " + val + " to float";
                const size_t cp = lines[k].find(conv);
                if (cp == std::string::npos) continue;
                const std::string f = def(lines[k]);
                bool divisorOnly = true;
                const std::vector<size_t> fu = uses(f, k);
                for (size_t u : fu) {
                    const std::string& t = lines[u];
                    const size_t comma = t.rfind(", " + f);
                    divisorOnly = divisorOnly && t.find(" fdiv ") != std::string::npos && comma != std::string::npos &&
                                  comma + 2 + f.size() == t.size();
                }
                if (!divisorOnly || fu.empty()) continue;
                const std::string n = std::to_string(edits);
                inserts.push_back({k, "  %sq.dl" + n +
                                          " = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, "
                                          "%dx.types.Handle " +
                                          handle + ", i32 " + std::to_string(o.divSrcRow) + ")"});
                inserts.push_back({k, "  %sq.dv" + n + " = extractvalue %dx.types.CBufRet.i32 %sq.dl" + n + ", " +
                                          std::to_string(comp)});
                lines[k].replace(cp, conv.size(), "uitofp i32 %sq.dv" + n + " to float");
                done |= 1u << comp;
                ++edits;
            }
        }
    }
    if (!o.divComps || (done & o.divComps) != o.divComps) {
        r.error = "a divisor from row " + std::to_string(o.divRow) + " not found in every component asked";
        return r;
    }
    std::stable_sort(inserts.begin(), inserts.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t q = 0; q < inserts.size();) {  // (each line's inserts in the order made, from the last line up)
        size_t e = q;
        while (e < inserts.size() && inserts[e].first == inserts[q].first) ++e;
        for (size_t t = e; t > q; --t)
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(inserts[q].first), inserts[t - 1].second);
        q = e;
    }
    for (const std::string& line : lines) r.ir += line + "\n";
    r.changed = true;
    r.notes = std::to_string(edits) + " divisor(s) from row " + std::to_string(o.divRow) + " read from row " +
              std::to_string(o.divSrcRow);
    return r;
}

// The line defining `value` ("%5") in the body, or npos.
size_t def_line(const Module& m, const std::string& value) {
    const std::string at = value + " = ";
    for (size_t i = 0; i < m.lines.size(); ++i)
        if (trim(m.lines[i]).compare(0, at.size(), at) == 0) return i;
    return std::string::npos;
}
std::string last_value(const std::string& operand) {
    const size_t sp = operand.find_last_of(' ');
    return sp == std::string::npos ? operand : operand.substr(sp + 1);
}

// The sky's own map (Options::skyOwnMap): each bindless handle a sample at the eye's UV reads looks its index up in the
// right eye's pairs (rows 11 and 13, (left, right) x 4) in the right eye and its focus view while no remap is in force
// (10.x and 12.x 0): a match reads the right index, anything else the game's. The index may now differ within a wave,
// so the handle is made non-uniform. A fixed register, or a handle not made by createHandle, stays as it is.
void sky_own_map(Module& m, const EyeUvSamples& sites, Builder& b, const Rows& rows, const std::string& eye1,
                 Edit& edit, IrEdit& r) {
    const std::string off0 = b.emit("sko", "fcmp oeq float " + rows.v[kSkyRow][0] + ", 0.000000e+00"),
                      off1 = b.emit("sko", "fcmp oeq float " + rows.v[kSkyRow + 2][0] + ", 0.000000e+00");
    const std::string own = b.emit("sko", "and i1 " + eye1 + ", " + b.emit("sko", "and i1 " + off0 + ", " + off1));
    std::string left[4], right[4];
    for (int p = 0; p < 4; ++p) {
        const int row = kSkyRow + 1 + 2 * (p / 2), comp = (p % 2) * 2;
        left[p] = b.emit("skl", "bitcast float " + rows.v[row][comp] + " to i32");
        right[p] = b.emit("skr", "bitcast float " + rows.v[row][comp + 1] + " to i32");
    }
    std::set<size_t> done;
    std::string skipped;
    for (const size_t i : sites.lines) {
        const std::string line = edit.replace.count(i) && edit.replace[i] ? *edit.replace[i] : m.lines[i];
        const auto c = parse_call(line, "dx.op.sample");
        size_t at = c && c->args.size() > 1 ? def_line(m, last_value(c->args[1])) : std::string::npos;
        for (int hops = 0; at != std::string::npos && hops < 4; ++hops) {  // (through annotateHandle)
            const auto a = parse_call(m.lines[at], "dx.op.annotateHandle");
            if (!a || a->args.size() < 2) break;
            at = def_line(m, last_value(a->args[1]));
        }
        const std::string text = at == std::string::npos                      ? std::string()
                                 : edit.replace.count(at) && edit.replace[at] ? *edit.replace[at]
                                                                              : m.lines[at];
        const auto h = text.empty() ? std::nullopt : parse_call(text, "dx.op.createHandle");
        if (!h || h->args.size() < 5) {
            skipped = "a sample's handle not made by createHandle";
            continue;
        }
        const std::string index = last_value(h->args[3]);
        if (index.empty() || index[0] != '%') {
            skipped = "a sample's texture at a fixed register";
            continue;
        }
        if (!done.insert(at).second) continue;
        std::string v = index;
        auto& before = edit.before[at];
        for (int p = 0; p < 4; ++p) {
            const std::string eq = b.tmp("skq"), hit = b.tmp("skh"), pick = b.tmp("skp");
            const std::string set = b.tmp("skn"), both = b.tmp("skb");
            before.push_back("  " + eq + " = icmp eq i32 " + index + ", " + left[p]);
            // (a pair half written over by "none" is no pair: never the index 0xffffffff)
            before.push_back("  " + set + " = icmp ne i32 " + right[p] + ", -1");
            before.push_back("  " + both + " = and i1 " + eq + ", " + set);
            before.push_back("  " + hit + " = and i1 " + both + ", " + own);
            before.push_back("  " + pick + " = select i1 " + hit + ", i32 " + right[p] + ", i32 " + v);
            v = pick;
        }
        std::string made = text;
        if (!replace_call_args(made, {{3, v}, {4, "true"}})) {
            skipped = "a handle's index can't be replaced";
            before.resize(before.size() - 20);
            continue;
        }
        edit.replace[at] = made;
        ++r.skyOwnHandles;
    }
    r.notes += "sky own map: " + std::to_string(r.skyOwnHandles) + " handle(s) look up the right eye's index" +
               (skipped.empty() ? std::string() : " (left: " + skipped + ")") + "; ";
}

// The sky eye fix (Options::skyEye): each sample at the eye's screen UV reads at its eye's remap of it, rows kSkyRow-13
// (the right eye's where `eye1`; a per-eye twin's only rows: its draw's eye). Row 10.x (12.x) 0: the UV as it was, so
// a remap the core finds the identity reads bit for bit as the game. The denominator is held at 1/1024 or more: a
// direction behind the grid's plane reads its edge, never through it. Composed onto a line another rule rewrote.
bool sky_eye_reads(Module& m, const EyeUvSamples& sites, int inputId, const Options& o, Builder& b, const Rows& rows,
                   const std::string& eye1, Edit& edit, std::vector<std::string>& decls, IrEdit& r) {
    std::string c[8];
    for (int k = 0; k < 8; ++k) {
        const std::string& left = rows.v[kSkyRow + k / 4][k % 4];
        c[k] = eye1.empty() ? left
                            : b.emit("skc", "select i1 " + eye1 + ", float " + rows.v[kSkyRow + 2 + k / 4][k % 4] +
                                                ", float " + left);
    }
    auto load = [&](int comp) {
        return b.emit("sku", "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(inputId) + ", i32 0, i8 " +
                                 std::to_string(comp) + ", i32 undef)");
    };
    const std::string u = load(o.skyUvX), v = load(o.skyUvY);
    auto sum = [&](const std::string& a, const std::string& bb, const std::string& k) {
        return b.emit("sks", "fadd float " +
                                 b.emit("sks", "fadd float " + b.emit("skm", "fmul float " + a + ", " + u) + ", " +
                                                   b.emit("skm", "fmul float " + bb + ", " + v)) +
                                 ", " + k);
    };
    const std::string on = b.emit("skon", "fcmp une float " + c[0] + ", 0.000000e+00");
    const std::string den = b.emit("skd", "call float @dx.op.binary.f32(i32 35, float " +
                                              sum(c[6], c[7], "1.000000e+00") + ", float 9.765625e-04)");
    const std::string nu = b.emit("skn", "fdiv float " + sum(c[0], c[1], c[2]) + ", " + den),
                      nv = b.emit("skn", "fdiv float " + sum(c[3], c[4], c[5]) + ", " + den);
    const std::string ru = b.emit("skr", "select i1 " + on + ", float " + nu + ", float " + u),
                      rv = b.emit("skr", "select i1 " + on + ", float " + nv + ", float " + v);
    for (const size_t i : sites.lines) {
        std::string line = edit.replace.count(i) && edit.replace[i] ? *edit.replace[i] : m.lines[i];
        if (!replace_call_args(line, {{3, ru}, {4, rv}})) {
            r.error = "sky eye: a sample's coordinates can't be replaced";
            return false;
        }
        edit.replace[i] = line;
        ++r.skySamples;
    }
    if (!declares(m, "@dx.op.binary.f32("))
        decls.push_back("declare float @dx.op.binary.f32(i32, float, float) nounwind readnone");
    char notes[96];
    std::snprintf(notes, sizeof(notes), "sky eye: %d sample(s) at the eye's UV remapped per eye; ", r.skySamples);
    r.notes += notes;
    if (o.skyOwnMap && !eye1.empty()) sky_own_map(m, sites, b, rows, eye1, edit, r);
    return true;
}

// ACE stereo lighting uses two haze samples and a separate 3D scattering volume.
// Follow the bounded descriptor lookup. An unfamiliar or ambiguous chain stays untouched.
std::vector<size_t> volume_samples(const Module& m, const Body& body) {
    std::vector<size_t> found;
    auto rhs = [&](size_t i) {
        const auto& l = m.lines[i];
        const auto at = l.find(" = ");
        return at == std::string::npos ? Inst{} : parse_inst(l.substr(at + 3));
    };
    auto defines = [&](size_t i, const std::string& v) { return trim(m.lines[i]).find(v + " = ") == 0; };
    for (size_t i = body.begin + 6; i < body.end; ++i) {
        if (m.lines[i].find("@dx.op.sampleLevel.f32(") == std::string::npos) continue;
        const auto sample = rhs(i), handle = rhs(i - 1), add = rhs(i - 2), sel = rhs(i - 3), cmp = rhs(i - 4);
        if (sample.args.size() != 11 || sample.args[3] == "undef" || sample.args[7] != "0" ||
            sample.args[10] != "0.000000e+00" || sample.args[5] == "undef" || sample.args[6] != "undef" ||
            handle.fn != "dx.op.createHandle" || handle.args.size() != 5 || handle.args[1] != "0" ||
            handle.args[2] != "1" || !defines(i - 1, sample.args[1]) || add.op != "add" || add.args.size() != 2 ||
            add.args[1] != "0" || !defines(i - 2, handle.args[3]) || sel.op != "select" || sel.args.size() != 3 ||
            sel.args[2] != "1" || !defines(i - 3, add.args[0]) || cmp.op != "icmp" || cmp.args.size() != 2 ||
            cmp.args[0] != sel.args[1] || !defines(i - 4, sel.args[0]) ||
            m.lines[i - 4].find("icmp ult") == std::string::npos)
            continue;
        bool volume = false, depth = false;
        for (size_t j = i - 5; j > body.begin && i - j <= 35; --j) {
            if (m.lines[j].find("@dx.op.cbufferLoadLegacy.i32(") != std::string::npos &&
                m.lines[j].find(", i32 95)") != std::string::npos)
                depth = true;
            if (!defines(j, sel.args[1])) continue;
            const auto extract = rhs(j), load = rhs(j - 1);
            volume = extract.op == "extractvalue" && extract.args.size() == 2 && extract.args[1] == "3" &&
                     defines(j - 1, extract.args[0]) && load.fn == "dx.op.cbufferLoadLegacy.i32" &&
                     load.args.size() == 3 && load.args[2] == "90";
        }
        if (!volume || !depth) continue;
        found.push_back(i);
    }
    return found;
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
    if (o.transform == Transform::kDivisorFromRow) {
        if (e.stage != "cs") {
            r.error = "a " + e.stage + " shader for this transform";
            return r;
        }
        return divisor_from_row(ir, o);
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
        if (o.focusFromFlag || rtId >= 0) rowList.push_back(kFlagRow);  // (6.x the flag, 6.w the focus views' slice)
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
        if (rtId >= 0) {
            // The focus views' array slice is row 6.w's (1: slice 1 of the targets; 0: a focus texture of one slice):
            // a focus vertex writes focus x (6.w != 0), never an index past a one-slice target.
            const std::string inSlice1 = b.emit(
                "slice1",
                "zext i1 " + b.emit("slice1", "fcmp une float " + rows.v[kFlagRow][3] + ", 0.000000e+00") + " to i32");
            const std::string rtIndex = b.emit("rtindex", "and i32 " + focusI + ", " + inSlice1);
            for (size_t i = body.begin; i < body.end; ++i)
                if (trim(m.lines[i]) == "ret void")
                    edit.before[i].push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(rtId) +
                                             ", i32 0, i8 0, i32 " + rtIndex + ")");
        }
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
        std::snprintf(
            notes, sizeof(notes), "%s%s%s: instance reads %d, viewport stores %d, position stores remapped %d; ",
            viewInst ? "stereo->quad by view instancing (focus = SV_ViewID)"
            : stereo ? "stereo->quad"
                     : "per-eye->pair",
            o.focusFromFlag ? " (focus from the pass flag)" : "",
            rtId >= 0 ? " (focus in array slice 6.w: 1, or 0 in a focus texture)" : "", loads, vpStores, remapped);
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
        // The focus screen masks' rules (handles made by createHandle from a range and an index: shader model 6.5 and
        // older; 6.6's handles from bindings aren't traced yet).
        const bool rangeHandles = e.smMajor < 6 || (e.smMajor == 6 && e.smMinor < 6);
        const Fn fn(m, body);
        std::vector<MaskSite> masks;
        std::string maskSkipped;
        if (o.screenMasks && readsXy && rangeHandles) find_mask_sites(m, e, body, fn, pos->id, masks, maskSkipped);
        TexcoordReads tcr;
        bool producer = false;
        if (o.maskProducer && rangeHandles) {
            tcr = texcoord_reads(m, e, body, fn);
            producer = producer_shape_of(m, e, fn, tcr).found;
            if (producer && !tcr.conflict().empty()) {  // (found, but not every read can go to slice 1: none mapped)
                r.producerWhy = tcr.conflict();
                r.notes += "a mask producer not mapped: " + r.producerWhy + "; ";
                producer = false;
            }
        }
        if ((o.screenMasks || o.maskProducer) && !rangeHandles)
            r.notes += "screen masks: shader model 6.6 handles not traced: no mask rule; ";
        ScreenReads screen;  // (screen reads: a texture by its index at SV_Position / k plus anything)
        if (o.screenReads && readsXy && rangeHandles) {
            std::set<size_t> maskLines;
            for (const MaskSite& ms : masks) maskLines.insert(ms.line);
            screen = find_screen_reads(m, e, body, fn, pos->id, maskLines);
        }
        if (o.screenReads && readsXy && !rangeHandles)
            r.notes += "screen reads: shader model 6.6 handles not traced: no screen-read rule; ";
        r.readsLeft = screen.left;
        r.readsAlike = screen.alike;
        r.readsNotAtPos = screen.notAtPos;
        r.readsWhy = screen.why;
        if (screen.reads.empty() && (screen.left || screen.alike || screen.notAtPos))
            r.notes += "screen reads: " + std::to_string(screen.left) + " left, " + std::to_string(screen.alike) +
                       " looked alike, " + std::to_string(screen.notAtPos) + " not at the position (" + screen.why +
                       "); ";
        TileLookups tiles;  // (screen tiles: the pixel / 16 lookups of a tile list)
        if (o.screenTiles && readsXy) tiles = tile_lookups(m.lines, body.begin, body.end, pos->id);
        r.tileLeft = tiles.left;
        r.tileStray = tiles.stray;
        r.tileWhy = tiles.why;
        if (tiles.lookups.empty() && (tiles.left || tiles.stray))
            r.notes += "screen tiles: " + std::to_string(tiles.left) + " lookup(s) left, " +
                       std::to_string(tiles.stray) + " pixel / 16 value(s) not a lookup (" + tiles.why + "); ";
        // Texture detail per view (Options::mipBias): the implicit-LOD samples, by their opcodes (60 Sample, 61
        // SampleBias, 63 SampleGrad); SampleLevel, the comparisons, loads and gathers are left as the game wrote them.
        std::vector<size_t> biasLines;
        if (o.mipBias) {
            for (size_t i = body.begin; i < body.end; ++i) {
                const auto c = parse_call(m.lines[i], "dx.op.sample");
                if (!c || c->args.empty()) continue;
                const long long op = int_of(c->args[0]).value_or(-1);
                if ((op == 60 && c->args.size() == 11 && starts_with(c->fn, "dx.op.sample.")) ||
                    (op == 61 && c->args.size() == 12 && starts_with(c->fn, "dx.op.sampleBias.")) ||
                    (op == 63 && c->args.size() == 17 && starts_with(c->fn, "dx.op.sampleGrad.")))
                    biasLines.push_back(i);
            }
        }
        // The sky eye fix: the samples at exactly the eye's screen UV input (the linked stages' register and name).
        EyeUvSamples skySites;
        int skyInput = -1;
        if (o.skyEye) {
            for (const Element& in : e.in)
                if (in.name == o.skyUvName && in.row == o.skyUvRow && in.col == o.skyUvCol) skyInput = in.id;
            if (skyInput >= 0) skySites = eye_uv_samples(m.lines, body.begin, body.end, skyInput, o.skyUvX, o.skyUvY);
            r.skyWhy = skyInput < 0             ? "the eye's screen UV isn't an input of the pixel shader"
                       : skySites.lines.empty() ? "no sample at exactly the eye's screen UV"
                                                : "";
            if (!skySites.lines.empty() && viewIdVs) {
                r.error = "sky eye: behind a view-instanced twin a periphery pixel's eye isn't known";
                return r;
            }
            if (!r.skyWhy.empty()) r.notes += "sky eye: " + r.skyWhy + "; ";
        }
        if (!readsXy && !producer && biasLines.empty() && skySites.lines.empty()) {
            r.ir = ir;
            r.notes += "no SV_Position.xy read: unchanged";
            return r;
        }
        if (readsXy && uses_eval_of(m, body, pos->id)) {
            r.error = "SV_Position read through an eval/attributeAtVertex op";
            return r;
        }
        const int posId = pos ? pos->id : -1;
        if (viewIdVs && posId < 0) {
            r.error = "behind a view-instanced twin a pixel shader without SV_Position";
            return r;
        }
        std::vector<int> rowList = {2, 3, 4, 5};
        if (!masks.empty() || producer) rowList.push_back(kMaskRow);
        if (producer || !masks.empty())  // (15.zw: the live region's scale, its eye-size reads; the game's mask reads)
            rowList.push_back(kProducerLiveRow);
        for (const MaskSite& ms : masks)  // (each read's value row)
            if (std::find(rowList.begin(), rowList.end(), kMaskValueRow + (ms.read.slot & 31) / 4) == rowList.end())
                rowList.push_back(kMaskValueRow + (ms.read.slot & 31) / 4);
        if (!biasLines.empty()) rowList.push_back(kFlagRow);
        if (!tiles.lookups.empty() && std::find(rowList.begin(), rowList.end(), kTileLiveRow) == rowList.end())
            rowList.push_back(kTileLiveRow);
        if (!screen.reads.empty() && std::find(rowList.begin(), rowList.end(), kReadLiveRow) == rowList.end())
            rowList.push_back(kReadLiveRow);  // (15.xy: 1 - the live share)
        const bool skyStereo = o.firstFocusViewport != 1;  // (a per-eye twin's buffer holds its draw's eye)
        if (!skySites.lines.empty())
            for (int k = 0; k < (skyStereo ? 4 : 2); ++k) rowList.push_back(kSkyRow + k);
        std::vector<size_t> fogSites;
        if (o.volumeTaps && skyStereo && readsXy && declared_rows(o) == kMaskRows) {
            fogSites = volume_samples(m, body);
            if (fogSites.size() != o.volumeTaps) fogSites.clear();
        }
        if (!fogSites.empty() && std::find(rowList.begin(), rowList.end(), kSkyRow) == rowList.end())
            rowList.push_back(kSkyRow);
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
        std::string focus, right, viewIndex;
        if (viewIdVs) {
            // Behind a view-instanced twin: view 1 (SV_ViewID != 0) is the focus views, the right one from row 3.z's x
            // on (its left edge in slice 1). No signature element added: the pixel shader's inputs stay the game's
            // (D3D12 refused a view-instanced pipeline whose pixel shader read an added SQVFR_VIEW, on WARP).
            emit_cbuffer(b, e, o, rangeId, rowList, rows);
            const std::string vid = b.emit("vid", "call i32 @dx.op.viewID.i32(i32 138)");
            focus = b.emit("focus", "icmp ne i32 " + vid + ", 0");
            const std::string x = b.emit("px", "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(posId) +
                                                   ", i32 0, i8 0, i32 undef)");
            right = b.emit("right", "fcmp oge float " + x + ", " + rows.v[3][2]);
        } else {
            const std::string index = b.emit("vpi", "call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(vpId) +
                                                        ", i32 0, i8 0, i32 undef)");
            viewIndex = index;
            focus = b.emit("focus", "icmp uge i32 " + index + ", " + std::to_string(o.firstFocusViewport));
            const std::string eyeI = b.emit("eyei", "sub i32 " + index + ", " + std::to_string(o.firstFocusViewport));
            right = b.emit("right", "icmp eq i32 " + eyeI + ", 1");
            emit_cbuffer(b, e, o, rangeId, rowList, rows);
        }
        std::map<int, std::string> byCol;
        std::string raw[2];       // SV_Position.xy as the rasterizer gives it (the focus view's own pixels)
        std::string mappedAt[2];  // ... as the game's code now reads it (in a focus view its eye's position)
        for (int c = 0; c < 2 && readsXy; ++c) {
            const std::string p = b.emit("p", "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(posId) +
                                                  ", i32 0, i8 " + std::to_string(c) + ", i32 undef)");
            raw[c] = p;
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
            mappedAt[c] = v;
        }
        int loads = 0;
        if (readsXy && !replace_loads(m, body, posId, "dx.op.loadInput.f32", edit, byCol, loads, r.error)) return r;
        std::vector<std::string> types, decls;
        if (producer && !map_producer_reads(m, e, fn, tcr, b, rows, focus, right, edit, r)) return r;
        if (!masks.empty() && !rewrite_mask_reads(m, e, o, body, masks, b, rows, focus, raw, edit, types, decls, r))
            return r;
        if (o.screenMasks && !maskSkipped.empty()) r.notes += "screen masks: left: " + maskSkipped + "; ";
        if (!biasLines.empty() && !bias_samples(m, biasLines, b, rows, focus, edit, decls, r)) return r;
        if (!masks.empty() && !live_mask_coords(m, masks, b, rows, focus, edit, r)) return r;
        if (!screen.reads.empty() && !live_screen_reads(m, screen, b, rows, focus, edit, decls, r)) return r;
        if (!tiles.lookups.empty()) scale_tile_divisions(m, tiles, b, rows, focus, mappedAt, edit, decls, r);
        if (!skySites.lines.empty()) {  // (after the bias: its SampleBias lines get the remapped UV too)
            // (eye = the view's bit 0: viewports 0-1 the eyes, 2-3 their focus views; SQVFR_VIEW eye + 2 x focus)
            const std::string eye1 =
                skyStereo ? b.emit("ske", "icmp ne i32 " + b.emit("ske", "and i32 " + viewIndex + ", 1") + ", 0")
                          : std::string();
            if (!sky_eye_reads(m, skySites, skyInput, o, b, rows, eye1, edit, decls, r)) return r;
        }
        if (!fogSites.empty()) {
            const auto& f = rows.v[kSkyRow];
            const std::string rightEye =
                viewIdVs ? right
                         : b.emit("fogeye", "icmp ne i32 " + b.emit("fogbit", "and i32 " + viewIndex + ", 1") + ", 0");
            const auto leftSrv = b.emit("fogleft", "bitcast float " + f[1] + " to i32");
            const auto rightSrv = b.emit("fogright", "bitcast float " + f[2] + " to i32");
            const auto valid = b.emit(
                "fogon", "and i1 " + rightEye + ", " + b.emit("fogrow", "fcmp oeq float " + f[0] + ", 0.000000e+00"));
            const auto inRange = b.emit(
                "fogok", "and i1 " +
                             b.emit("fogset", "icmp eq i32 " + b.emit("fogreserved", "and i32 " + rightSrv + ", -3") +
                                                  ", 393693") +
                             ", " + b.emit("foglimit", "icmp ult i32 " + rightSrv + ", 393696"));
            const auto enabled = b.emit("fogenabled", "and i1 " + valid + ", " + inRange);
            if (!m.has("@dx.op.textureLoad.f32("))
                decls.push_back(
                    "declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, "
                    "i32, i32, i32) nounwind readonly");
            for (const size_t fogSite : fogSites) {
                const size_t at = fogSite - 1;
                if (edit.replace.count(at) || edit.replace.count(fogSite)) {
                    r.error = "overlapping volume rewrite";
                    return r;
                }
                std::string src = m.lines[at], ln = m.lines[fogSite];
                const auto handle = parse_inst(src.substr(src.find(" = ") + 3)),
                           op = parse_inst(ln.substr(ln.find(" = ") + 3));
                const auto& index = handle.args[3];
                const auto& u = op.args[3];
                auto& before = edit.before[at];
                auto ins = [&](const char* name, const std::string& expr) {
                    const auto id = b.tmp(name);
                    before.push_back("  " + id + " = " + expr);
                    return id;
                };
                const auto hit =
                    ins("foghit", "and i1 " + enabled + ", " + ins("fogeq", "icmp eq i32 " + index + ", " + leftSrv));
                // The scatter gate is uniform over the whole dispatch. A missed output or depth leaves
                // alpha at -1. Probe a single unfiltered voxel so neither interpolation nor atlas U can
                // hide that sentinel. Inactive lanes use only the original sample's descriptor.
                const auto probeIndex = ins("fogprobe", "select i1 " + hit + ", i32 " + rightSrv + ", i32 " + index);
                const auto probe =
                    ins("foghandle", "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 1, i32 " +
                                         probeIndex + ", i1 true)");
                const auto voxel =
                    ins("fogvoxel", "call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle " +
                                        probe + ", i32 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 0)");
                const auto alpha = ins("fogalpha", "extractvalue %dx.types.ResRet.f32 " + voxel + ", 3");
                const auto written = ins("fogwritten", "fcmp oge float " + alpha + ", 0.000000e+00");
                const auto use = ins("foguse", "and i1 " + hit + ", " + written);
                const auto mapped = ins("fogsrv", "select i1 " + use + ", i32 " + rightSrv + ", i32 " + index);
                // A shared SPS rectangle produces atlas U in the right half. Already-local reads stay local.
                const auto atlas = ins("fogatlas", "fcmp oge float " + u + ", 1.000000e+00");
                const auto sub = ins("fogsub", "fsub float " + u + ", 1.000000e+00");
                const auto out = ins("fogout", "select i1 " + ins("fogmove", "and i1 " + use + ", " + atlas) +
                                                   ", float " + sub + ", float " + u);
                if (!replace_call_args(src, {{3, mapped}, {4, "true"}}) || !replace_call_args(ln, {{3, out}})) {
                    r.error = "native volume lookup";
                    return r;
                }
                edit.replace[at] = src;
                edit.replace[fogSite] = ln;
            }
            r.volumeRead = true;
        }

        if (viewIdVs) or_shader_flags(m, e, kFlagViewId);
        add_declarations(m, e, !viewIdVs, readsXy || viewIdVs || !skySites.lines.empty(), false, false, viewIdVs,
                         declared_rows(o), types, decls);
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
    return dxc::windows_sdk_folder();  // (dxc_files.h: the launcher's check looks in the same places)
}

std::string narrow(const std::wstring& w);  // (below)
// One place dxcompiler.dll (and dxil.dll beside it) is looked for: loaded, or what stopped it, in `report` ("place
// path: what"; a LoadLibrary error with its code).
bool try_folder(Dxc& d, const std::wstring& folder, const char* place, std::string& report) {
    const auto say = [&](const std::string& what) {
        report += (report.empty() ? "" : "; ") + std::string(place) + ": " + what;
    };
    if (folder.empty()) return say("none"), false;
    const std::filesystem::path dir(folder);
    const std::wstring compiler = (dir / L"dxcompiler.dll").wstring(), validator = (dir / L"dxil.dll").wstring();
    const dxc::FileState cs = dxc::file_state(compiler);
    if (cs != dxc::FileState::Ok) return say(narrow(compiler) + " " + dxc::file_state_text(cs)), false;
    char code[64];
    // dxil.dll first, by its full path: dxcompiler then finds the one already loaded.
    const dxc::FileState vs = dxc::file_state(validator);
    std::string validatorWhat = std::string("dxil.dll ") + dxc::file_state_text(vs);
    if (vs == dxc::FileState::Ok) {
        d.validator = LoadLibraryExW(validator.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!d.validator) {
            const DWORD e = GetLastError();
            std::snprintf(code, sizeof(code), "LoadLibrary error %lu (0x%08lx)", e, e);
            validatorWhat = "dxil.dll " + std::string(code);
        } else {
            validatorWhat = "dxil.dll loaded";
        }
    }
    d.compiler = LoadLibraryExW(compiler.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!d.compiler) {
        const DWORD e = GetLastError();
        std::snprintf(code, sizeof(code), "LoadLibrary error %lu (0x%08lx)", e, e);
        return say(narrow(compiler) + " " + code + ", " + validatorWhat), false;
    }
    d.compilerCreate = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(d.compiler, "DxcCreateInstance"));
    if (d.validator)
        d.validatorCreate = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(d.validator, "DxcCreateInstance"));
    if (!d.compilerCreate) return say(narrow(compiler) + " has no DxcCreateInstance, " + validatorWhat), false;
    d.status.folder = folder;
    say(narrow(compiler) + " loaded, " + validatorWhat);
    return true;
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
        // (SIM_QVFR_DXC_DIR_ONLY=1: only the folder asked and SIM_QVFR_DXC_DIR, the tests' way to make it fail)
        wchar_t only[4] = {};
        const bool onlyAsked = GetEnvironmentVariableW(L"SIM_QVFR_DXC_DIR_ONLY", only, 4) == 1 && only[0] == L'1';
        const std::wstring tries[] = {
            folder ? std::wstring(folder) : std::wstring(), n && n < MAX_PATH ? std::wstring(env) : std::wstring(),
            onlyAsked ? std::wstring() : core_directory(), onlyAsked ? std::wstring() : windows_sdk_bin()};
        const char* const places[] = {"asked", "SIM_QVFR_DXC_DIR", "Sim-QVFR's folder", "the Windows SDK"};
        std::string report;
        for (size_t i = 0; i < std::size(tries); ++i)
            if (try_folder(d, tries[i], places[i], report)) break;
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
            d.status.error = "no dxcompiler.dll (" + report + ")";
            logf(
                "dxil rewrite: no dxcompiler.dll found: %s: rewrites off (the four views draw no focus views; "
                "install Sim-QVFR again)",
                report.c_str());
            return;
        }
        logf("dxil rewrite: shader compiler: %s", report.c_str());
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
    r.maskReads = edit.maskReads;
    r.producer = edit.producer;
    r.producerMapped = edit.producerMapped;
    r.producerUnmapped = edit.producerUnmapped;
    r.producerWhy = edit.producerWhy;
    r.mipBiased = edit.mipBiased;
    r.tileLookups = edit.tileLookups;
    r.tileLeft = edit.tileLeft;
    r.tileStray = edit.tileStray;
    r.tileWhy = edit.tileWhy;
    r.readsLive = edit.readsLive;
    r.readsMoved = edit.readsMoved;
    r.readsLeft = edit.readsLeft;
    r.readsAlike = edit.readsAlike;
    r.readsNotAtPos = edit.readsNotAtPos;
    r.readsWhy = edit.readsWhy;
    r.readsAt = edit.readsAt;
    r.volumeRead = edit.volumeRead;
    r.skySamples = edit.skySamples;
    r.skyOwnHandles = edit.skyOwnHandles;
    r.skyWhy = edit.skyWhy;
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

// Duplicate the known scatter store for a qualified output.
namespace simqvfr::dxil {
std::vector<uint8_t> fog_mirror_cs(const uint8_t* data, size_t len, uint32_t original, uint32_t extra, uint32_t depth,
                                   uint32_t reg, uint32_t space, std::string& error) {
    error = "unsupported scatter";
    if (!data || len != 4600 || original <= 1 || original >= 131072 || extra < 131072 || extra >= 1000000 ||
        (depth != 128 && depth != 160))
        return {};
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) h = (h ^ data[i]) * 1099511628211ull;
    if (h != 0x5698b674822de8bdull) return {};
    auto ir = disassemble(data, len, &error);
    Module module;
    module.load(ir);
    Options version;
    version.lowerValidatorVersion = true;
    std::string notes;
    if (!check_valver(module, version, notes, error)) return {};
    if (!notes.empty() && (dxc_load().validatorMajor != 1 || dxc_load().validatorMinor < 8)) return {};
    version.reg = reg;
    version.space = space;
    Entry entry;
    int range = -1;
    if (!read_entry(module, entry, error) || entry.stage != "cs" ||
        !add_remap_cbuffer(module, entry, version, range, error))
        return {};
    std::vector<std::string> prologue;
    Builder builder(prologue);
    Rows rows;
    emit_cbuffer(builder, entry, version, range, {0}, rows);
    prologue.push_back("  %sq.enabled = fcmp oeq float " + rows.v[0][0] + ", 1.000000e+00");
    add_declarations(module, entry, false, false, false, false);
    Body body;
    if (!find_body(module, entry, body, error)) return {};
    ir = apply(module, body, Edit{}, prologue);
    auto store = ir.find("  call void @dx.op.textureStore.f32(i32 67, %dx.types.Handle %13,");
    if (store == std::string::npos || ir.find("  call void @dx.op.textureStore", store + 1) != std::string::npos)
        return {};
    auto end = ir.find('\n', store);
    if (end == std::string::npos) return {};
    auto copy = ir.substr(store, end - store);
    copy.replace(copy.find("%13,"), 3, "%sq.extra");
    std::string code = "  %sq.right = icmp eq i32 %11, " + std::to_string(original) + "\n";
    code += "  %sq.depth = icmp eq i32 %18, " + std::to_string(depth) + "\n";
    code +=
        "  %sq.match = and i1 %sq.right, %sq.depth\n  %sq.ok = and i1 %sq.enabled, %sq.match\n  br i1 %sq.ok, label "
        "%sq.write, label %sq.done\nsq.write:\n";
    code += "  %sq.extra = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 " +
            std::to_string(extra) + ", i1 false)\n";
    code += copy + "\n  br label %sq.done\nsq.done:\n";
    ir.insert(end + 1, code);
    unsigned count = 0;
    for (size_t p = 0; (p = ir.find(", %22 ]", p)) != std::string::npos; ++count) ir.replace(p, 7, ", %sq.done ]");
    if (count != 6) {
        error = "scatter loop";
        return {};
    }
    ComPtr<IDxcAssembler> assembler;
    ComPtr<IDxcOperationResult> assembled;
    auto text = blob_of(ir.data(), ir.size(), DXC_CP_UTF8);
    HRESULT status = E_FAIL;
    ComPtr<IDxcBlob> out;
    if (!text || FAILED(dxc().compilerCreate(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler))) ||
        FAILED(assembler->AssembleToContainer(text.Get(), &assembled)) || !assembled ||
        FAILED(assembled->GetStatus(&status)) || FAILED(status) || FAILED(assembled->GetResult(&out)) || !out) {
        error = "scatter assembly: " + error_text(assembled.Get());
        return {};
    }
    auto begin = static_cast<const uint8_t*>(out->GetBufferPointer());
    std::vector<uint8_t> result(begin, begin + out->GetBufferSize());
    bool ran = false;
    error = validate(result, true, ran);
    if (!ran || !error.empty()) return {};
    return result;
}
}  // namespace simqvfr::dxil
