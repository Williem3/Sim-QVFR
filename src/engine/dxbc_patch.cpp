// DXBC edits (dxbc_patch.h). Token layout: d3d10tokenizedprogramformat.hpp / d3d11tokenizedprogramformat.hpp in the
// Windows SDK's driver kit; checked on LMU's 129 scene vertex shaders (docs/recon-lmu.md "Multi-view rendering").
#include "engine/dxbc_patch.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <cstring>
#include <map>
#include <set>

namespace simqvfr::dxbc {

namespace {

// ---- the checksum: MD5's compression with DXBC's final block ----

uint32_t rotl(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

void md5_block(uint32_t (&s)[4], const uint8_t* block) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                              14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              4,  11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t m[16];
    std::memcpy(m, block, 64);
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        f += a + K[i] + m[g];
        a = d;
        d = c;
        c = b;
        b += rotl(f, R[i]);
    }
    s[0] += a;
    s[1] += b;
    s[2] += c;
    s[3] += d;
}

// ---- tokens ----

enum : uint32_t {
    kOpLd = 45, kOpDclResource = 88,
    kOpAnd = 1, kOpDiscard = 13, kOpIAdd = 30, kOpDiv = 14, kOpGe = 29, kOpLt = 49, kOpMad = 50, kOpCustomData = 53, kOpMov = 54, kOpMovc = 55, kOpMul = 56,
    kOpRet = 62, kOpRetc = 63, kOpSample = 69, kOpSampleC = 70, kOpSampleCLz = 71, kOpSampleL = 72, kOpSampleD = 73,
    kOpSampleB = 74, kOpUshr = 85, kOpDclConstantBuffer = 89, kOpDclIndexRange = 91, kOpDclInput = 95,
    kOpDclInputSgv = 96, kOpDclInputSiv = 97, kOpDclInputPs = 98, kOpDclInputPsSgv = 99, kOpDclInputPsSiv = 100,
    kOpDclOutput = 101, kOpDclOutputSgv = 102, kOpDclOutputSiv = 103, kOpDclTemps = 104, kOpDclGlobalFlags = 106,
};
enum : uint32_t { kInterpolationLinearNoPerspective = 4 };
enum : uint32_t { kTemp = 0, kInput = 1, kOutput = 2, kImm32 = 4, kImm64 = 5, kResource = 7, kConstantBuffer = 8 };
enum : uint32_t { kResourceDimensionBuffer = 1, kReturnTypeUint = 4, kNameTarget = 64 };
// System value names (declarations' name tokens and the signatures' system values share them).
enum : uint32_t { kNamePosition = 1, kNameRenderTargetArrayIndex = 4, kNameViewportArrayIndex = 5, kNameInstanceId = 8 };
enum : uint32_t { kComponentUint32 = 1, kComponentFloat32 = 3 };

uint32_t opcode_of(uint32_t token) { return token & 0x7ff; }
// The instruction's length at t with `left` tokens remaining (0: unreadable). A customdata block keeps its length in
// its second token, which a truncated program may not have.
uint32_t length_of(const uint32_t* t, size_t left) {
    if (left == 0)
        return 0;
    if (opcode_of(t[0]) == kOpCustomData)
        return left >= 2 ? t[1] : 0;
    return (t[0] >> 24) & 0x7f;
}
// The longest instruction the 7-bit length field holds: a rewrite that grows one past it is refused.
constexpr uint32_t kMaxInstructionLength = 0x7f;

// Where the first operand starts in the instruction at t (n tokens): past the opcode token and its extended opcode
// tokens. 0 when that chain runs past the instruction (malformed).
size_t operands_at(const uint32_t* t, size_t n) {
    size_t at = 1;
    for (bool extended = (t[0] >> 31) != 0; extended; ++at) {
        if (at >= n)
            return 0;
        extended = (t[at] >> 31) != 0;
    }
    return at <= n ? at : 0;
}

// Declarations: D3D10's (88-106), D3D11's (143-162, 206) and customdata (an immediate constant buffer).
bool is_declaration(uint32_t op) {
    return (op >= 88 && op <= 106) || (op >= 143 && op <= 162) || op == 206 || op == kOpCustomData;
}

uint32_t instruction(uint32_t op, uint32_t length) { return op | (length << 24); }
// An operand token: components (0, 1 or 4: field 0/1/2), selection (0 mask, 1 swizzle, 2 select-1) and its bits,
// type, index dimension, immediate32 indices.
uint32_t operand(uint32_t comps, uint32_t selection, uint32_t bits, uint32_t type, uint32_t dims) {
    return comps | (selection << 2) | (bits << 4) | (type << 12) | (dims << 20);
}
uint32_t swizzle(int x, int y, int z, int w) { return static_cast<uint32_t>(x | (y << 2) | (z << 4) | (w << 6)); }
void dst(std::vector<uint32_t>& out, uint32_t type, uint32_t index, uint32_t mask) {
    out.push_back(operand(2, 0, mask, type, 1));
    out.push_back(index);
}
void src_temp(std::vector<uint32_t>& out, uint32_t index, uint32_t swz) {
    out.push_back(operand(2, 1, swz, kTemp, 1));
    out.push_back(index);
}
void src_input(std::vector<uint32_t>& out, uint32_t index, uint32_t swz) {
    out.push_back(operand(2, 1, swz, kInput, 1));
    out.push_back(index);
}
void src_cb(std::vector<uint32_t>& out, uint32_t slot, uint32_t element, uint32_t swz) {
    out.push_back(operand(2, 1, swz, kConstantBuffer, 2));
    out.push_back(slot);
    out.push_back(element);
}

struct Operand {
    uint32_t type = 0, dims = 0;
    bool index0Immediate = false;
    uint32_t index0 = 0;
    uint32_t index1Representation = 0;  // 0 immediate, 2 relative, 3 immediate plus relative
    uint32_t index1 = 0;                // its immediate part (representations 0 and 3)
};

// One operand at t (n tokens left): its length in tokens, 0 when it can't be read.
size_t read_operand(const uint32_t* t, size_t n, Operand& o) {
    if (n == 0)
        return 0;
    const uint32_t token = t[0];
    size_t at = 1;
    o.type = (token >> 12) & 0xff;
    o.dims = (token >> 20) & 3;
    for (bool extended = (token >> 31) != 0; extended; ++at) {
        if (at >= n)
            return 0;
        extended = (t[at] >> 31) != 0;
    }
    const uint32_t comps = token & 3;
    if (o.type == kImm32)
        at += comps == 1 ? 1 : comps == 2 ? 4 : 0;
    else if (o.type == kImm64)
        at += comps == 1 ? 2 : comps == 2 ? 8 : 0;
    for (uint32_t d = 0; d < o.dims; ++d) {
        const uint32_t representation = (token >> (22 + 3 * d)) & 7;
        if (d == 1)
            o.index1Representation = representation;
        if (representation == 0 || representation == 3) {
            if (at >= n)
                return 0;
            if (d == 0) {
                o.index0Immediate = representation == 0;
                o.index0 = t[at];
            } else if (d == 1) {
                o.index1 = t[at];
            }
            ++at;
        } else if (representation == 1 || representation == 4) {
            at += 2;
        }
        if (representation >= 2) {  // a relative index: an operand of its own
            Operand inner;
            const size_t len = read_operand(t + at, at < n ? n - at : 0, inner);
            if (!len)
                return 0;
            at += len;
        }
    }
    return at <= n ? at : 0;
}

struct Chunk {
    uint32_t fourcc;
    std::vector<uint8_t> data;
};

uint32_t fourcc(const char* s) {
    return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) | (static_cast<uint32_t>(s[2]) << 16) |
           (static_cast<uint32_t>(s[3]) << 24);
}

bool read_chunks(const uint8_t* data, size_t size, std::vector<Chunk>& chunks) {
    if (size < 32 || std::memcmp(data, "DXBC", 4) != 0)
        return false;
    uint32_t total = 0, count = 0;
    std::memcpy(&total, data + 24, 4);
    std::memcpy(&count, data + 28, 4);
    if (total != size || 32 + size_t{count} * 4 > size)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = 0, cc = 0, len = 0;
        std::memcpy(&at, data + 32 + i * 4, 4);
        if (size_t{at} + 8 > size)
            return false;
        std::memcpy(&cc, data + at, 4);
        std::memcpy(&len, data + at + 4, 4);
        if (size_t{at} + 8 + len > size)
            return false;
        chunks.push_back({cc, std::vector<uint8_t>(data + at + 8, data + at + 8 + len)});
    }
    return true;
}

std::vector<uint8_t> write_chunks(const std::vector<Chunk>& chunks) {
    const uint32_t count = static_cast<uint32_t>(chunks.size());
    uint32_t total = 32 + count * 4;
    for (const Chunk& c : chunks)
        total += 8 + static_cast<uint32_t>(c.data.size());
    std::vector<uint8_t> out(total, 0);
    std::memcpy(out.data(), "DXBC", 4);
    const uint32_t one = 1;
    std::memcpy(out.data() + 20, &one, 4);
    std::memcpy(out.data() + 24, &total, 4);
    std::memcpy(out.data() + 28, &count, 4);
    uint32_t at = 32 + count * 4;
    for (uint32_t i = 0; i < count; ++i) {
        std::memcpy(out.data() + 32 + i * 4, &at, 4);
        const uint32_t len = static_cast<uint32_t>(chunks[i].data.size());
        std::memcpy(out.data() + at, &chunks[i].fourcc, 4);
        std::memcpy(out.data() + at + 4, &len, 4);
        if (len)
            std::memcpy(out.data() + at + 8, chunks[i].data.data(), len);
        at += 8 + len;
    }
    sign(out);
    return out;
}

// An output signature (OSGN: 24-byte elements, names after them).
struct Element {
    std::string name;
    uint32_t index = 0, systemValue = 0, componentType = 0, reg = 0;
    uint8_t mask = 0, neverWritten = 0;
};

bool read_signature(const std::vector<uint8_t>& d, std::vector<Element>& out) {
    if (d.size() < 8)
        return false;
    uint32_t count = 0;
    std::memcpy(&count, d.data(), 4);
    if (8 + size_t{count} * 24 > d.size())
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = d.data() + 8 + i * 24;
        Element el;
        uint32_t nameAt = 0;
        std::memcpy(&nameAt, e, 4);
        std::memcpy(&el.index, e + 4, 4);
        std::memcpy(&el.systemValue, e + 8, 4);
        std::memcpy(&el.componentType, e + 12, 4);
        std::memcpy(&el.reg, e + 16, 4);
        el.mask = e[20];
        el.neverWritten = e[21];
        if (nameAt >= d.size())
            return false;
        const auto* begin = reinterpret_cast<const char*>(d.data() + nameAt);
        el.name.assign(begin, strnlen(begin, d.size() - nameAt));
        out.push_back(el);
    }
    return true;
}

std::vector<uint8_t> write_signature(const std::vector<Element>& elements) {
    std::vector<uint8_t> d(8 + elements.size() * 24, 0);
    const uint32_t count = static_cast<uint32_t>(elements.size()), eight = 8;
    std::memcpy(d.data(), &count, 4);
    std::memcpy(d.data() + 4, &eight, 4);
    std::map<std::string, uint32_t> names;
    for (const Element& el : elements) {
        if (names.count(el.name))
            continue;
        names[el.name] = static_cast<uint32_t>(d.size());
        d.insert(d.end(), el.name.begin(), el.name.end());
        d.push_back(0);
    }
    while (d.size() % 4)
        d.push_back(0xab);  // the compiler's padding
    for (size_t i = 0; i < elements.size(); ++i) {
        uint8_t* e = d.data() + 8 + i * 24;
        const Element& el = elements[i];
        const uint32_t nameAt = names[el.name];
        std::memcpy(e, &nameAt, 4);
        std::memcpy(e + 4, &el.index, 4);
        std::memcpy(e + 8, &el.systemValue, 4);
        std::memcpy(e + 12, &el.componentType, 4);
        std::memcpy(e + 16, &el.reg, 4);
        e[20] = el.mask;
        e[21] = el.neverWritten;
    }
    return d;
}

}  // namespace

void checksum(const uint8_t* data, size_t size, uint32_t (&out)[4]) {
    uint32_t s[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const uint8_t* p = data + 20;
    const uint32_t n = static_cast<uint32_t>(size - 20), full = n & ~63u, rest = n - full;
    for (uint32_t i = 0; i < full; i += 64)
        md5_block(s, p + i);
    const uint32_t bits = n * 8, tail = (n * 2) | 1;
    uint8_t block[64] = {};
    if (rest >= 56) {
        std::memcpy(block, p + full, rest);
        block[rest] = 0x80;
        md5_block(s, block);
        std::memset(block, 0, 64);
        std::memcpy(block, &bits, 4);
        std::memcpy(block + 60, &tail, 4);
    } else {
        std::memcpy(block, &bits, 4);
        std::memcpy(block + 4, p + full, rest);
        block[4 + rest] = 0x80;
        std::memcpy(block + 60, &tail, 4);
    }
    md5_block(s, block);
    std::memcpy(out, s, 16);
}

bool checksum_ok(const uint8_t* data, size_t size) {
    if (size < 32)
        return false;
    uint32_t sum[4];
    checksum(data, size, sum);
    return std::memcmp(sum, data + 4, 16) == 0;
}

void sign(std::vector<uint8_t>& container) {
    uint32_t sum[4];
    checksum(container.data(), container.size(), sum);
    std::memcpy(container.data() + 4, sum, 16);
}

SecondView add_second_view(const uint8_t* data, size_t size, const SecondViewOptions& options) {
    SecondView r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    Chunk* signature = nullptr;
    Chunk* inputSignature = nullptr;
    for (Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("OSGN"))
            signature = &c;
        else if (c.fourcc == fourcc("ISGN"))
            inputSignature = &c;
    }
    if (!program || !signature || program->data.size() < 8) {
        r.error = !program ? "no SHDR/SHEX" : "no OSGN (OSG5/OSG1 not handled)";
        return r;
    }
    std::vector<Element> outputs;
    if (!read_signature(signature->data, outputs)) {
        r.error = "unreadable output signature";
        return r;
    }
    if (options.remapByInstance) {  // each eye's remap by its instance: the shader's own SV_InstanceID
        std::vector<Element> inputs;
        bool found = false;
        if (inputSignature && read_signature(inputSignature->data, inputs))
            for (const Element& el : inputs)
                if (el.systemValue == kNameInstanceId) {
                    r.instanceRegister = el.reg;
                    found = true;
                }
        if (!found) {
            r.error = "no SV_InstanceID (the remap by instance)";
            return r;
        }
    }
    bool havePosition = false;
    uint32_t nextReg = 0;
    for (const Element& el : outputs) {
        if (el.systemValue == 1) {  // D3D_NAME_POSITION
            r.positionRegister = el.reg;
            havePosition = true;
        }
        if (el.name == kRightSemantic) {
            r.error = "already converted";
            return r;
        }
        nextReg = std::max(nextReg, el.reg + 1);
    }
    if (!havePosition) {
        r.error = "no SV_Position output";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 1) {
        r.error = "not a vertex shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    const uint32_t maxOutputs = ((version >> 4) & 0xf) >= 5 ? 32u : 16u;
    r.rightRegister = nextReg;
    r.hasMask = options.viewportMask;
    r.maskRegister = nextReg + 1;
    if ((r.hasMask ? r.maskRegister : r.rightRegister) + 1 > maxOutputs) {
        r.error = "no free output register";
        return r;
    }

    // First pass: the declarations (temps, where outputs and constant buffers end) and the program's soundness.
    uint32_t temps = 0;
    size_t tempsAt = 0, lastOutputDcl = 0, lastCbDcl = 0, firstInstruction = 0, globalFlagsEnd = 2;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (!firstInstruction && !is_declaration(op))
            firstInstruction = i;
        if ((op == kOpDclTemps && n < 2) || (op == kOpDclConstantBuffer && n < 3)) {
            r.error = "malformed declaration";
            return r;
        }
        if (op == kOpDclTemps) {
            temps = tokens[i + 1];
            tempsAt = i;
        } else if (op == kOpDclOutput || op == kOpDclOutputSiv || op == kOpDclOutputSgv) {
            lastOutputDcl = i + n;
        } else if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && tokens[i + 2] == options.cbSlot) {
                r.error = "the remap's constant buffer slot is in use";
                return r;
            }
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && o.type == kOutput && o.index0 <= r.positionRegister &&
                r.positionRegister < o.index0 + tokens[i + n - 1]) {
                r.error = "SV_Position in an index range";
                return r;
            }
        } else if (!is_declaration(op)) {
            // Every operand read; SV_Position may only be the first (the destination) and never relatively indexed.
            const size_t first = operands_at(tokens + i, n);
            if (!first) {
                r.error = "extended opcode chain past the instruction";
                return r;
            }
            size_t at = i + first;
            for (int k = 0; at < i + n; ++k) {
                Operand o;
                const size_t len = read_operand(tokens + at, i + n - at, o);
                if (!len) {
                    r.error = "unreadable operand (opcode " + std::to_string(op) + ")";
                    return r;
                }
                if (o.type == kOutput && (!o.index0Immediate || o.index0 == r.positionRegister)) {
                    if (k != 0 || !o.index0Immediate) {
                        r.error = "SV_Position written other than as a first operand";
                        return r;
                    }
                    ++r.positionWrites;
                }
                at += len;
            }
        }
        i += n;
    }
    if (!firstInstruction || r.positionWrites == 0) {
        r.error = r.positionWrites ? "no instructions" : "SV_Position never written";
        return r;
    }
    const uint32_t tempT = temps, tempU = temps + 1, tempV = temps + 2;
    const uint32_t newTemps = options.remapByInstance ? 3 : 2;

    // The new declarations.
    std::vector<uint32_t> outputDcls;
    const auto declare = [&](uint32_t reg, uint32_t mask) {
        outputDcls.push_back(instruction(kOpDclOutput, 3));
        dst(outputDcls, kOutput, reg, mask);
    };
    declare(r.rightRegister, 0xf);
    if (r.hasMask)
        declare(r.maskRegister, 0x1);
    std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4), operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2),
                                   options.cbSlot, options.remapByInstance ? 2u : 1u};
    // Before each ret: U.xy = T.ww * (b, d); right.xy = T.xy * (a, c) + U.xy; right.zw = T.zw; mask = its value.
    // (By instance: V = (instance & 1) ? cb[1] : cb[0] first, and V in place of cb[0].)
    std::vector<uint32_t> epilogue;
    if (options.remapByInstance) {
        epilogue.push_back(instruction(kOpAnd, 7));
        dst(epilogue, kTemp, tempU, 0x1);
        src_input(epilogue, r.instanceRegister, swizzle(0, 0, 0, 0));
        epilogue.insert(epilogue.end(), {operand(1, 0, 0, kImm32, 0), 1u});
        epilogue.push_back(instruction(kOpMovc, 11));
        dst(epilogue, kTemp, tempV, 0xf);
        src_temp(epilogue, tempU, swizzle(0, 0, 0, 0));
        src_cb(epilogue, options.cbSlot, 1, swizzle(0, 1, 2, 3));
        src_cb(epilogue, options.cbSlot, 0, swizzle(0, 1, 2, 3));
    }
    const auto src_remap = [&](uint32_t swz) {
        if (options.remapByInstance)
            src_temp(epilogue, tempV, swz);
        else
            src_cb(epilogue, options.cbSlot, 0, swz);
    };
    epilogue.push_back(instruction(kOpMul, options.remapByInstance ? 7 : 8));
    dst(epilogue, kTemp, tempU, 0x3);
    src_temp(epilogue, tempT, swizzle(3, 3, 3, 3));
    src_remap(swizzle(1, 3, 1, 1));
    epilogue.push_back(instruction(kOpMad, options.remapByInstance ? 9 : 10));
    dst(epilogue, kOutput, r.rightRegister, 0x3);
    src_temp(epilogue, tempT, swizzle(0, 1, 0, 0));
    src_remap(swizzle(0, 2, 0, 0));
    src_temp(epilogue, tempU, swizzle(0, 1, 0, 0));
    epilogue.push_back(instruction(kOpMov, 5));
    dst(epilogue, kOutput, r.rightRegister, 0xc);
    src_temp(epilogue, tempT, swizzle(2, 2, 2, 3));
    if (r.hasMask && options.remapByInstance && options.maskOdd) {
        // each eye's own viewport for view 1: and U.x, instance, 1; movc o<mask>.x, U.x, l(maskOdd), l(mask)
        epilogue.push_back(instruction(kOpAnd, 7));
        dst(epilogue, kTemp, tempU, 0x1);
        src_input(epilogue, r.instanceRegister, swizzle(0, 0, 0, 0));
        epilogue.insert(epilogue.end(), {operand(1, 0, 0, kImm32, 0), 1u});
        epilogue.push_back(instruction(kOpMovc, 9));
        dst(epilogue, kOutput, r.maskRegister, 0x1);
        src_temp(epilogue, tempU, swizzle(0, 0, 0, 0));
        epilogue.insert(epilogue.end(), {operand(1, 0, 0, kImm32, 0), options.maskOdd});
        epilogue.insert(epilogue.end(), {operand(1, 0, 0, kImm32, 0), options.mask});
    } else if (r.hasMask) {  // mov o<mask>.x, l(mask)
        epilogue.push_back(instruction(kOpMov, 5));
        dst(epilogue, kOutput, r.maskRegister, 0x1);
        epilogue.insert(epilogue.end(), {operand(1, 0, 0, kImm32, 0), options.mask});
    }

    // Second pass: copy, inserting the declarations, the clones and the epilogues.
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    const size_t outputsAt = lastOutputDcl ? lastOutputDcl : firstInstruction;
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        if (i == outputsAt) {
            out.insert(out.end(), outputDcls.begin(), outputDcls.end());
            if (!tempsAt)
                out.insert(out.end(), {instruction(kOpDclTemps, 2), newTemps});
        }
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpRet || op == kOpRetc)
            out.insert(out.end(), epilogue.begin(), epilogue.end());
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (i == tempsAt)
            out[start + 1] = temps + newTemps;
        if (!is_declaration(op)) {
            size_t at = operands_at(tokens + i, n);
            if (!at)
                at = n;  // not reached: the first pass refused it
            Operand o;
            const size_t len = read_operand(tokens + i + at, n - at, o);
            if (len && o.type == kOutput && o.index0Immediate && o.index0 == r.positionRegister) {
                // The clone: the same instruction into temp T. Its index is the token after the operand token and
                // any extended operand tokens.
                std::vector<uint32_t> clone(tokens + i, tokens + i + n);
                clone[at] = (clone[at] & ~(0xffu << 12)) | (kTemp << 12);
                size_t index = at + 1;
                for (bool extended = (clone[at] >> 31) != 0; extended; ++index)
                    extended = (clone[index] >> 31) != 0;
                clone[index] = tempT;
                out.insert(out.end(), clone.begin(), clone.end());
            }
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());

    outputs.push_back({kRightSemantic, 0, 0, 3, r.rightRegister, 0xf, 0});
    if (r.hasMask)
        outputs.push_back({kMaskSemantic, 0, 0, 1, r.maskRegister, 0x1, 0});
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    signature->data = write_signature(outputs);
    r.bytecode = write_chunks(chunks);
    return r;
}

InstancedView add_instanced_view(const uint8_t* data, size_t size, const InstancedViewOptions& options) {
    InstancedView r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    int programAt = -1, inputsAt = -1, outputsAt = -1, featuresAt = -1;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const uint32_t cc = chunks[i].fourcc;
        if (cc == fourcc("SHDR") || cc == fourcc("SHEX"))
            programAt = static_cast<int>(i);
        else if (cc == fourcc("ISGN"))
            inputsAt = static_cast<int>(i);
        else if (cc == fourcc("OSGN"))
            outputsAt = static_cast<int>(i);
        else if (cc == fourcc("SFI0"))
            featuresAt = static_cast<int>(i);
    }
    if (programAt < 0 || outputsAt < 0 || inputsAt < 0 || chunks[programAt].data.size() < 8) {
        r.error = programAt < 0   ? "no SHDR/SHEX"
                  : outputsAt < 0 ? "no OSGN (OSG5/OSG1 not handled)"
                  : inputsAt < 0  ? "no ISGN (ISG1 not handled)"
                                  : "program length";
        return r;
    }
    std::vector<Element> outputs, inputs;
    if (!read_signature(chunks[outputsAt].data, outputs) || !read_signature(chunks[inputsAt].data, inputs)) {
        r.error = "unreadable signature";
        return r;
    }
    bool havePosition = false;
    uint8_t positionMask = 0xf;
    uint32_t nextOut = 0, nextIn = 0;
    for (const Element& el : outputs) {
        if (el.systemValue == kNamePosition) {
            r.positionRegister = el.reg;
            positionMask = el.mask ? el.mask : 0xf;
            havePosition = true;
        }
        if (el.systemValue == kNameViewportArrayIndex || el.systemValue == kNameRenderTargetArrayIndex) {
            r.error = "already writes a viewport or render target array index";
            return r;
        }
        nextOut = std::max(nextOut, el.reg + 1);
    }
    for (const Element& el : inputs) {
        if (el.systemValue == kNameInstanceId) {
            r.hadInstance = true;
            r.instanceRegister = el.reg;
        }
        nextIn = std::max(nextIn, el.reg + 1);
    }
    if (!havePosition) {
        r.error = "no SV_Position output";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(chunks[programAt].data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 1) {
        r.error = "not a vertex shader";
        return r;
    }
    if (size_t{length} * 4 > chunks[programAt].data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    const uint32_t registers = ((version >> 4) & 0xf) >= 5 ? 32u : 16u;  // inputs and outputs: vs_4_x 16, vs_5_0 32

    // First pass: the declarations (temps, where inputs, outputs and constant buffers end), the program's soundness, the
    // position's writes and the instance's reads.
    uint32_t temps = 0;
    bool instanceDeclared = false;  // a shader can list SV_InstanceID in its signature and never declare it (unused)
    size_t tempsAt = 0, lastInputDcl = 0, lastOutputDcl = 0, lastCbDcl = 0, firstInstruction = 0, globalFlagsEnd = 2;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (!firstInstruction && !is_declaration(op))
            firstInstruction = i;
        if ((op == kOpDclTemps && n < 2) || (op == kOpDclConstantBuffer && n < 3)) {
            r.error = "malformed declaration";
            return r;
        }
        if (op == kOpDclTemps) {
            temps = tokens[i + 1];
            tempsAt = i;
        } else if (op == kOpDclInput || op == kOpDclInputSgv || op == kOpDclInputSiv) {
            lastInputDcl = i + n;
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && o.type == kInput && o.index0Immediate) {
                nextIn = std::max(nextIn, o.index0 + 1);
                instanceDeclared |= r.hadInstance && op == kOpDclInputSgv && o.index0 == r.instanceRegister;
            }
        } else if (op == kOpDclOutput || op == kOpDclOutputSiv || op == kOpDclOutputSgv) {
            lastOutputDcl = i + n;
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && o.type == kOutput && o.index0Immediate)
                nextOut = std::max(nextOut, o.index0 + 1);
        } else if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && tokens[i + 2] == options.cbSlot) {
                r.error = "the remap's constant buffer slot is in use";
                return r;
            }
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o)) {
                const uint32_t count = tokens[i + n - 1];
                if (o.type == kOutput && o.index0 <= r.positionRegister && r.positionRegister < o.index0 + count) {
                    r.error = "SV_Position in an index range";
                    return r;
                }
                if (o.type == kInput && r.hadInstance && o.index0 <= r.instanceRegister &&
                    r.instanceRegister < o.index0 + count) {
                    r.error = "SV_InstanceID in an index range";
                    return r;
                }
            }
        } else if (!is_declaration(op)) {
            const size_t first = operands_at(tokens + i, n);
            if (!first) {
                r.error = "extended opcode chain past the instruction";
                return r;
            }
            size_t at = i + first;
            for (int k = 0; at < i + n; ++k) {
                Operand o;
                const size_t len = read_operand(tokens + at, i + n - at, o);
                if (!len) {
                    r.error = "unreadable operand (opcode " + std::to_string(op) + ")";
                    return r;
                }
                if (o.type == kOutput && (!o.index0Immediate || o.index0 == r.positionRegister)) {
                    if (k != 0 || !o.index0Immediate) {
                        r.error = "SV_Position written other than as a first operand";
                        return r;
                    }
                    ++r.positionWrites;
                }
                if (o.type == kInput && r.hadInstance) {
                    if (!o.index0Immediate) {
                        r.error = "an input read by a relative index";
                        return r;
                    }
                    r.instanceReads += o.index0 == r.instanceRegister ? 1 : 0;
                }
                at += len;
            }
        }
        i += n;
    }
    if (!firstInstruction || r.positionWrites == 0) {
        r.error = r.positionWrites ? "no instructions" : "SV_Position never written";
        return r;
    }
    if (!r.hadInstance)
        r.instanceRegister = nextIn;
    r.viewportRegister = nextOut;
    if (r.viewportRegister + 1 > registers || r.instanceRegister + 1 > registers) {
        r.error = r.viewportRegister + 1 > registers ? "no free output register" : "no free input register";
        return r;
    }
    const uint32_t tempT = temps, tempU = temps + 1, tempI = temps + 2;  // the position; its remap; instance and view
    const uint32_t tempV = temps + 3;  // remapByInstance: the eye's remap
    const uint32_t newTemps = options.remapByInstance ? 4u : 3u;

    // The new declarations.
    std::vector<uint32_t> inputDcl;
    if (!instanceDeclared)  // dcl_input_sgv v<i>.x, instance_id (AMD's driver crashes on a read of an undeclared one)
        inputDcl = {instruction(kOpDclInputSgv, 4), operand(2, 0, 0x1, kInput, 1), r.instanceRegister, kNameInstanceId};
    // dcl_output_siv o<vp>.x, viewport_array_index
    const std::vector<uint32_t> outputDcl = {instruction(kOpDclOutputSiv, 4), operand(2, 0, 0x1, kOutput, 1),
                                             r.viewportRegister, kNameViewportArrayIndex};
    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbSlot,
                                         options.remapByInstance ? 2u : 1u};
    // At the start: I.x = instance >> 1 (the game's own instance), I.y = instance & 1 (the view).
    std::vector<uint32_t> prologue;
    const auto instance_and_one = [&] {
        prologue.push_back(operand(2, 1, swizzle(0, 0, 0, 0), kInput, 1));
        prologue.push_back(r.instanceRegister);
        prologue.insert(prologue.end(), {operand(1, 0, 0, kImm32, 0), 1u});
    };
    prologue.push_back(instruction(kOpUshr, 7));
    dst(prologue, kTemp, tempI, 0x1);
    instance_and_one();
    prologue.push_back(instruction(kOpAnd, 7));
    dst(prologue, kTemp, tempI, 0x2);
    instance_and_one();
    if (options.remapByInstance) {
        // The game's own instanced stereo: its eye = its instance & 1. I.z = eye; V = eye ? cb[1] : cb[0];
        // I.w = 1 + eye (view 1's viewport), then I.w = view ? I.w : 0.
        prologue.push_back(instruction(kOpAnd, 7));
        dst(prologue, kTemp, tempI, 0x4);
        src_temp(prologue, tempI, swizzle(0, 0, 0, 0));
        prologue.insert(prologue.end(), {operand(1, 0, 0, kImm32, 0), 1u});
        prologue.push_back(instruction(kOpMovc, 11));
        dst(prologue, kTemp, tempV, 0xf);
        src_temp(prologue, tempI, swizzle(2, 2, 2, 2));
        src_cb(prologue, options.cbSlot, 1, swizzle(0, 1, 2, 3));
        src_cb(prologue, options.cbSlot, 0, swizzle(0, 1, 2, 3));
        prologue.push_back(instruction(kOpIAdd, 7));
        dst(prologue, kTemp, tempI, 0x8);
        src_temp(prologue, tempI, swizzle(2, 2, 2, 2));
        prologue.insert(prologue.end(), {operand(1, 0, 0, kImm32, 0), 1u});
        prologue.push_back(instruction(kOpMovc, 9));
        dst(prologue, kTemp, tempI, 0x8);
        src_temp(prologue, tempI, swizzle(1, 1, 1, 1));
        src_temp(prologue, tempI, swizzle(3, 3, 3, 3));
        prologue.insert(prologue.end(), {operand(1, 0, 0, kImm32, 0), 0u});
    }
    // Before each ret: U.xy = T.ww * (b, d); U.xy = T.xy * (a, c) + U.xy; U.zw = T.zw; position = view ? U : T;
    // viewport index = view.
    std::vector<uint32_t> epilogue;
    const auto remap_src = [&](uint32_t swz) {
        if (options.remapByInstance)
            src_temp(epilogue, tempV, swz);
        else
            src_cb(epilogue, options.cbSlot, 0, swz);
    };
    const uint32_t byV = options.remapByInstance ? 1u : 0u;
    epilogue.push_back(instruction(kOpMul, 8 - byV));
    dst(epilogue, kTemp, tempU, 0x3);
    src_temp(epilogue, tempT, swizzle(3, 3, 3, 3));
    remap_src(swizzle(1, 3, 1, 1));
    epilogue.push_back(instruction(kOpMad, 10 - byV));
    dst(epilogue, kTemp, tempU, 0x3);
    src_temp(epilogue, tempT, swizzle(0, 1, 0, 0));
    remap_src(swizzle(0, 2, 0, 0));
    src_temp(epilogue, tempU, swizzle(0, 1, 0, 0));
    epilogue.push_back(instruction(kOpMov, 5));
    dst(epilogue, kTemp, tempU, 0xc);
    src_temp(epilogue, tempT, swizzle(2, 2, 2, 3));
    epilogue.push_back(instruction(kOpMovc, 9));
    dst(epilogue, kOutput, r.positionRegister, positionMask);
    src_temp(epilogue, tempI, swizzle(1, 1, 1, 1));
    src_temp(epilogue, tempU, swizzle(0, 1, 2, 3));
    src_temp(epilogue, tempT, swizzle(0, 1, 2, 3));
    epilogue.push_back(instruction(kOpMov, 5));
    dst(epilogue, kOutput, r.viewportRegister, 0x1);
    src_temp(epilogue, tempI, options.remapByInstance ? swizzle(3, 3, 3, 3) : swizzle(1, 1, 1, 1));

    // Second pass: copy, inserting the declarations, the prologue and the epilogues; the position's writes go to T and
    // the instance's reads come from I.x.
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    const size_t outputsAt2 = lastOutputDcl ? lastOutputDcl : firstInstruction;
    const size_t inputsAt2 = lastInputDcl ? lastInputDcl : outputsAt2;
    // An operand (at `at` in `code`) made a register of `type` numbered `index`: its type bits and its first index (the
    // token after the operand token and any extended operand tokens).
    const auto retarget = [](std::vector<uint32_t>& code, size_t at, uint32_t type, uint32_t index) {
        code[at] = (code[at] & ~(0xffu << 12)) | (type << 12);
        size_t idx = at + 1;
        for (bool extended = (code[at] >> 31) != 0; extended; ++idx)
            extended = (code[idx] >> 31) != 0;
        code[idx] = index;
    };
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        if (i == inputsAt2)
            out.insert(out.end(), inputDcl.begin(), inputDcl.end());
        if (i == outputsAt2) {
            out.insert(out.end(), outputDcl.begin(), outputDcl.end());
            if (!tempsAt)
                out.insert(out.end(), {instruction(kOpDclTemps, 2), newTemps});
        }
        if (i == firstInstruction)
            out.insert(out.end(), prologue.begin(), prologue.end());
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpRet || op == kOpRetc)
            out.insert(out.end(), epilogue.begin(), epilogue.end());
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (i == tempsAt)
            out[start + 1] = temps + newTemps;
        if (!is_declaration(op)) {
            size_t at = operands_at(tokens + i, n);
            if (!at)
                at = n;  // not reached: the first pass refused it
            for (int k = 0; at < n; ++k) {
                Operand o;
                const size_t len = read_operand(tokens + i + at, n - at, o);
                if (!len)
                    break;  // not reached: the first pass read every operand
                if (k == 0 && o.type == kOutput && o.index0Immediate && o.index0 == r.positionRegister)
                    retarget(out, start + at, kTemp, tempT);
                else if (r.hadInstance && o.type == kInput && o.index0Immediate && o.index0 == r.instanceRegister)
                    retarget(out, start + at, kTemp, tempI);  // its swizzle picks .x: the halved instance is there
                at += len;
            }
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());

    outputs.push_back({kViewportIndexSemantic, 0, kNameViewportArrayIndex, kComponentUint32, r.viewportRegister, 0x1, 0xe});
    if (!r.hadInstance)
        inputs.push_back({kInstanceIdSemantic, 0, kNameInstanceId, kComponentUint32, r.instanceRegister, 0x1, 0x1});
    else if (!instanceDeclared)
        for (Element& el : inputs)
            if (el.systemValue == kNameInstanceId) el.neverWritten = el.mask;  // an input's: the components read
    chunks[programAt].data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                                  reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    chunks[outputsAt].data = write_signature(outputs);
    chunks[inputsAt].data = write_signature(inputs);
    uint64_t flags = 0;
    if (featuresAt >= 0 && chunks[featuresAt].data.size() >= 8)
        std::memcpy(&flags, chunks[featuresAt].data.data(), 8);
    flags |= kRequiresViewportIndexFromAnyShader;
    std::vector<uint8_t> sfi0(8);
    std::memcpy(sfi0.data(), &flags, 8);
    if (featuresAt >= 0)
        chunks[featuresAt].data = sfi0;
    else  // after the program, where the compiler puts it
        chunks.insert(chunks.begin() + programAt + 1, Chunk{fourcc("SFI0"), sfi0});
    r.bytecode = write_chunks(chunks);
    return r;
}

namespace {
// One instruction's operands: where each starts (token offset in the instruction), its length, what it is.
struct Op {
    size_t at = 0, len = 0;
    Operand o;
    uint32_t token = 0;
};
bool operands_of(const uint32_t* t, size_t n, std::vector<Op>& ops) {
    ops.clear();
    size_t at = operands_at(t, n);
    if (!at)
        return false;
    while (at < n) {
        Op op;
        op.at = at;
        op.token = t[at];
        op.len = read_operand(t + at, n - at, op.o);
        if (!op.len)
            return false;
        ops.push_back(op);
        at += op.len;
    }
    return true;
}
// A plain temp or input operand: one immediate index, no extended (modifier) token.
bool plain(const Op& op, uint32_t type) {
    return op.o.type == type && op.o.dims == 1 && op.o.index0Immediate && (op.token >> 31) == 0 && op.len == 2;
}
uint32_t mask_of(const Op& op) { return ((op.token >> 2) & 3) == 0 ? (op.token >> 4) & 0xf : 0; }
// A source's swizzle (selection mode 1) as four components; false for a mask or select-1 operand.
bool swizzle_of(const Op& op, int (&c)[4]) {
    if (((op.token >> 2) & 3) != 1)
        return false;
    const uint32_t s = (op.token >> 4) & 0xff;
    for (int k = 0; k < 4; ++k)
        c[k] = (s >> (2 * k)) & 3;
    return true;
}
}  // namespace

FocusMipBias add_focus_mip_bias(const uint8_t* data, size_t size, const FocusMipBiasOptions& options) {
    FocusMipBias r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    Chunk* signature = nullptr;
    for (Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("ISGN"))
            signature = &c;
    }
    if (!program || !signature || program->data.size() < 8) {
        r.error = !program ? "no SHDR/SHEX" : "no ISGN (ISG1 not handled)";
        return r;
    }
    std::vector<Element> inputs;
    if (!read_signature(signature->data, inputs)) {
        r.error = "unreadable input signature";
        return r;
    }
    Element* position = nullptr;
    for (Element& el : inputs)
        if (el.systemValue == kNamePosition)
            position = &el;
    if (!position) {
        r.error = "no SV_Position input";
        return r;
    }
    r.positionRegister = position->reg;
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }

    // First pass: where the declarations end, SV_Position's own declaration, and what there is to bias.
    uint32_t temps = 0;
    size_t tempsAt = 0, lastCbDcl = 0, lastInputDcl = 0, firstOutputDcl = 0, firstInstruction = 0, globalFlagsEnd = 2,
           positionDclAt = 0;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (!firstInstruction && !is_declaration(op))
            firstInstruction = i;
        if ((op == kOpDclTemps && n < 2) || (op == kOpDclConstantBuffer && n < 3)) {
            r.error = "malformed declaration";
            return r;
        }
        if ((op == kOpSample || (options.discardOnly && op == kOpSampleB)) && n + 2 > kMaxInstructionLength) {
            // (its sample_b's length wouldn't fit the opcode token)
            r.error = "a sample too long to bias";
            return r;
        }
        if (op == kOpDclTemps) {
            temps = tokens[i + 1];
            tempsAt = i;
        } else if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            if (tokens[i + 2] == options.cbSlot) {
                r.error = "the bias's constant buffer slot is in use";
                return r;
            }
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclInputPs || op == kOpDclInputPsSgv || op == kOpDclInputPsSiv) {
            lastInputDcl = i + n;
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && o.type == kInput && o.index0Immediate &&
                o.index0 == r.positionRegister)
                positionDclAt = i;
        } else if (op == kOpDclOutput || op == kOpDclOutputSgv || op == kOpDclOutputSiv) {
            if (!firstOutputDcl)
                firstOutputDcl = i;
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && o.type == kInput && o.index0 <= r.positionRegister &&
                r.positionRegister < o.index0 + tokens[i + n - 1]) {
                r.error = "SV_Position in an index range";
                return r;
            }
        } else if (op == kOpSample || (options.discardOnly && op == kOpSampleB)) {
            ++r.samples;  // (UE's material textures: sample_b with View.MaterialTextureMipBias)
        } else if (op == kOpSampleC || op == kOpSampleCLz || op == kOpSampleL || op == kOpSampleD || op == kOpSampleB) {
            ++r.leftAlone;
        }
        i += n;
    }
    if (!firstInstruction || r.samples == 0) {
        r.error = firstInstruction ? "no plain samples" : "no instructions";
        return r;
    }
    // discardOnly: the samples (plain or sample_b) whose results reach a discard (UE's opacity mask: clip()), traced
    // backwards per temp component; control flow ignored (any write before the discard counts). Each one is drawn
    // twice: biased into a temp of ours, then as it was, and only the components that reach the discard are taken from
    // the biased copy (colour and normals from the same texture stay sharp).
    struct Fed {
        size_t at;
        uint32_t components;  // of its destination, that reach a discard
    };
    std::vector<Fed> fedSamples;
    if (options.discardOnly) {
        struct Src {
            uint32_t temp;
            int c[4];  // the component read for each destination component
            bool all;  // reads every component it names whatever is written (dp*, sampling addresses)
        };
        struct Ins {
            size_t at;
            uint32_t op;
            int dest = -1;          // temp register written (first operand), -1 none
            uint32_t destMask = 0;  // its components
            std::vector<Src> srcs;
        };
        std::vector<Ins> list;
        std::vector<Op> ops;
        for (size_t i = 2; i < length;) {
            const uint32_t n = length_of(tokens + i, length - i);
            const uint32_t op = opcode_of(tokens[i]);
            Ins in{i, op};
            if (!is_declaration(op) && operands_of(tokens + i, n, ops)) {
                const bool hasDest = op != kOpDiscard && op != kOpRet && op != kOpRetc && !ops.empty();
                const bool all = op == 15 || op == 16 || op == 17 || (op >= kOpSample && op <= kOpSampleB) || op == 45;
                for (size_t k = 0; k < ops.size(); ++k) {
                    const Op& o = ops[k];
                    if (o.o.type != kTemp || !o.o.index0Immediate)
                        continue;
                    if (k == 0 && hasDest) {
                        in.dest = static_cast<int>(o.o.index0);
                        in.destMask = ((o.token >> 2) & 3) == 0 ? (o.token >> 4) & 0xf : 0xf;
                        continue;
                    }
                    Src src{o.o.index0, {0, 1, 2, 3}, all};
                    const uint32_t mode = (o.token >> 2) & 3;
                    if (mode == 1)
                        swizzle_of(o, src.c);
                    else if (mode == 2)
                        for (int& c : src.c)
                            c = static_cast<int>((o.token >> 4) & 3);
                    in.srcs.push_back(src);
                }
            }
            list.push_back(std::move(in));
            i += n;
        }
        std::vector<uint32_t> fedMask(list.size(), 0);
        for (size_t d = 0; d < list.size(); ++d) {
            if (list[d].op != kOpDiscard)
                continue;
            std::vector<uint32_t> needed(temps + 1, 0);
            for (const Src& src : list[d].srcs)
                if (src.temp < needed.size())
                    needed[src.temp] |= 1u << src.c[0];  // discard reads one component
            for (size_t j = d; j-- > 0;) {
                const Ins& in = list[j];
                if (in.dest < 0 || static_cast<size_t>(in.dest) >= needed.size())
                    continue;
                const uint32_t hit = needed[in.dest] & in.destMask;
                if (!hit)
                    continue;
                if (in.op == kOpSample || in.op == kOpSampleB) {
                    fedMask[j] |= hit;  // the sample itself is biased; its coordinates aren't followed
                    continue;
                }
                for (const Src& src : in.srcs) {
                    if (src.temp >= needed.size())
                        continue;
                    for (int c = 0; c < 4; ++c)
                        if (src.all || (hit & (1u << c)))
                            needed[src.temp] |= 1u << src.c[c];
                }
            }
        }
        for (size_t j = 0; j < list.size(); ++j)
            if (fedMask[j])
                fedSamples.push_back({list[j].at, fedMask[j]});
        r.samples = static_cast<int>(fedSamples.size());
        if (fedSamples.empty()) {
            r.error = "no samples feed a discard";
            return r;
        }
    }
    r.positionRead = positionDclAt != 0;
    const uint32_t tempB = temps, tempC = temps + 1;  // B: the bias (x; y a sample_b's sum), C: the biased copies
    const uint32_t newTemps = options.discardOnly ? 2 : 1;

    // The new declarations: the constant buffer, and SV_Position when the shader didn't read it.
    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbSlot, 2};
    std::vector<uint32_t> positionDcl;
    if (!r.positionRead) {  // dcl_input_ps_siv linear noperspective v<p>.xy, position
        positionDcl.push_back(instruction(kOpDclInputPsSiv, 4) | (kInterpolationLinearNoPerspective << 11));
        dst(positionDcl, kInput, r.positionRegister, 0x3);
        positionDcl.push_back(kNamePosition);
    }
    // B.xy = pos.xy >= (x0, y0); B.zw = pos.xy < (x1, y1); B.x = all four ? the focus view's bias : the eye view's.
    std::vector<uint32_t> prologue;
    prologue.push_back(instruction(kOpGe, 8));
    dst(prologue, kTemp, tempB, 0x3);
    src_input(prologue, r.positionRegister, swizzle(0, 1, 0, 0));
    src_cb(prologue, options.cbSlot, 0, swizzle(0, 1, 0, 0));
    prologue.push_back(instruction(kOpLt, 8));
    dst(prologue, kTemp, tempB, 0xc);
    src_input(prologue, r.positionRegister, swizzle(0, 0, 0, 1));
    src_cb(prologue, options.cbSlot, 0, swizzle(0, 0, 2, 3));
    prologue.push_back(instruction(kOpAnd, 7));
    dst(prologue, kTemp, tempB, 0x3);
    src_temp(prologue, tempB, swizzle(0, 1, 0, 0));
    src_temp(prologue, tempB, swizzle(2, 3, 2, 2));
    prologue.push_back(instruction(kOpAnd, 7));
    dst(prologue, kTemp, tempB, 0x1);
    src_temp(prologue, tempB, swizzle(0, 0, 0, 0));
    src_temp(prologue, tempB, swizzle(1, 1, 1, 1));
    prologue.push_back(instruction(kOpMovc, 11));
    dst(prologue, kTemp, tempB, 0x1);
    src_temp(prologue, tempB, swizzle(0, 0, 0, 0));
    src_cb(prologue, options.cbSlot, 1, swizzle(0, 0, 0, 0));
    src_cb(prologue, options.cbSlot, 1, swizzle(1, 1, 1, 1));
    const uint32_t bias[2] = {operand(2, 2, 0, kTemp, 1), tempB};  // B.x, select-1

    // Second pass: copy, with the declarations, the prologue and each sample made a sample_b.
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    const size_t positionAt = lastInputDcl    ? lastInputDcl
                              : firstOutputDcl ? firstOutputDcl
                              : tempsAt        ? tempsAt
                                               : firstInstruction;
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        if (i == positionAt)
            out.insert(out.end(), positionDcl.begin(), positionDcl.end());
        if (i == firstInstruction) {
            if (!tempsAt)
                out.insert(out.end(), {instruction(kOpDclTemps, 2), newTemps});
            out.insert(out.end(), prologue.begin(), prologue.end());
        }
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (options.discardOnly && (op == kOpSample || op == kOpSampleB)) {
            const auto fed = std::find_if(fedSamples.begin(), fedSamples.end(), [&](const Fed& f) { return f.at == i; });
            std::vector<Op> ops;
            if (fed != fedSamples.end() && operands_of(tokens + i, n, ops) && ops.size() >= 4 && plain(ops[0], kTemp) &&
                (op == kOpSample || ops.size() >= 5)) {
                // the biased copy into C: sample -> sample_b C, ..., B.x; sample_b -> B.y = its bias + B.x first
                std::vector<uint32_t> copy(tokens + i, tokens + i + ops[0].at);
                dst(copy, kTemp, tempC, mask_of(ops[0]));
                const size_t restEnd = op == kOpSample ? n : ops[4].at;
                copy.insert(copy.end(), tokens + i + ops[1].at, tokens + i + restEnd);
                if (op == kOpSampleB) {
                    std::vector<uint32_t> sum = {0};
                    dst(sum, kTemp, tempB, 0x2);
                    sum.insert(sum.end(), tokens + i + ops[4].at, tokens + i + ops[4].at + ops[4].len);
                    src_temp(sum, tempB, swizzle(0, 0, 0, 0));
                    sum[0] = instruction(0 /* add */, static_cast<uint32_t>(sum.size()));
                    out.insert(out.end(), sum.begin(), sum.end());
                    copy.push_back(operand(2, 2, 1, kTemp, 1));  // B.y
                    copy.push_back(tempB);
                    copy.insert(copy.end(), tokens + i + ops[4].at + ops[4].len, tokens + i + n);
                } else {
                    copy.insert(copy.end(), bias, bias + 2);
                }
                copy[0] = (copy[0] & ~(0x7ffu | (0x7fu << 24))) | kOpSampleB | (static_cast<uint32_t>(copy.size()) << 24);
                out.insert(out.end(), copy.begin(), copy.end());
                out.insert(out.end(), tokens + i, tokens + i + n);  // as it was
                std::vector<uint32_t> take;  // its components that reach the discard, from C
                take.push_back(instruction(kOpMov, 5));
                dst(take, kTemp, ops[0].o.index0, fed->components);
                src_temp(take, tempC, swizzle(0, 1, 2, 3));
                out.insert(out.end(), take.begin(), take.end());
                i += n;
                continue;
            }
        }
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (i == tempsAt)
            out[start + 1] = temps + newTemps;
        if (i == positionDclAt && ((tokens[i + 1] >> 2) & 3) == 0)
            out[start + 1] |= 0x3u << 4;  // its mask gains x and y
        if (op == kOpSample && !options.discardOnly) {
            // (the opcode and length change; extended tokens (offsets, resource kind) stay)
            out[start] = (out[start] & ~(0x7ffu | (0x7fu << 24))) | kOpSampleB | ((n + 2) << 24);
            out.insert(out.end(), bias, bias + 2);
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());

    position->neverWritten |= 0x3;  // in an input signature: the components read
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    signature->data = write_signature(inputs);
    r.bytecode = write_chunks(chunks);
    return r;
}

PixelPositionRemap add_pixel_position_remap(const uint8_t* data, size_t size, const PixelPositionRemapOptions& options) {
    PixelPositionRemap r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    Chunk* signature = nullptr;
    for (Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("ISGN"))
            signature = &c;
    }
    if (!program || !signature || program->data.size() < 8) {
        r.error = !program ? "no SHDR/SHEX" : "no ISGN (ISG1 not handled)";
        return r;
    }
    std::vector<Element> inputs;
    if (!read_signature(signature->data, inputs)) {
        r.error = "unreadable input signature";
        return r;
    }
    const Element* position = nullptr;
    for (const Element& el : inputs)
        if (el.systemValue == kNamePosition)
            position = &el;
    if (!position) {
        r.error = "no SV_Position input";
        return r;
    }
    const uint32_t posReg = position->reg;
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    // First pass: declarations, and every read of SV_Position's register (an input operand with one immediate index).
    uint32_t temps = 0;
    size_t tempsAt = 0, lastCbDcl = 0, firstInstruction = 0, globalFlagsEnd = 2;
    std::vector<std::pair<size_t, size_t>> reads;  // the operands to turn into the temp: their token, their index
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpDclTemps) {
            temps = tokens[i + 1];
            tempsAt = i;
        } else if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            if (tokens[i + 2] == options.cbSlot) {
                r.error = "the remap's constant buffer slot is in use";
                return r;
            }
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (read_operand(tokens + i + 1, n - 1, o) && o.type == kInput && o.index0 <= posReg &&
                posReg < o.index0 + tokens[i + n - 1]) {
                r.error = "SV_Position in an index range";
                return r;
            }
        } else if (!is_declaration(op)) {
            if (!firstInstruction)
                firstInstruction = i;
            if (operands_of(tokens + i, n, ops))
                for (const Op& o : ops)
                    if (o.o.type == kInput && o.o.dims == 1 && o.o.index0Immediate && o.o.index0 == posReg) {
                        // Extended operand tokens stay: a modifier (neg, abs; min precision, non-uniform) means the
                        // same on the temp. Any other kind is refused.
                        size_t index = o.at + 1;
                        for (bool extended = (o.token >> 31) != 0; extended; ++index) {
                            const uint32_t kind = tokens[i + index] & 0x3f;  // 0 empty, 1 modifier
                            if (kind > 1) {
                                r.error = "SV_Position read with an extended operand of type " + std::to_string(kind);
                                return r;
                            }
                            extended = (tokens[i + index] >> 31) != 0;
                        }
                        if (index + 1 != o.at + o.len) {
                            r.error = "SV_Position read with an unexpected operand layout";
                            return r;
                        }
                        reads.push_back({i + o.at, i + index});
                    }
        }
        i += n;
    }
    if (!firstInstruction || reads.empty()) {
        r.error = firstInstruction ? "SV_Position not read" : "no instructions";
        return r;
    }
    r.reads = static_cast<int>(reads.size());
    const uint32_t tempP = temps, tempB = temps + 1;
    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbSlot, 4};
    // P = v_pos; for k in 0, 1: B.xy = P.xy >= R.xy; B.zw = P.xy < R.zw; B.x = all; B.yz = P.xy * S.xy + S.zw;
    // P.xy = B.x ? B.yz : P.xy
    std::vector<uint32_t> prologue;
    prologue.push_back(instruction(kOpMov, 5));
    dst(prologue, kTemp, tempP, 0xf);
    src_input(prologue, posReg, swizzle(0, 1, 2, 3));
    for (uint32_t k = 0; k < 2; ++k) {
        prologue.push_back(instruction(kOpGe, 8));
        dst(prologue, kTemp, tempB, 0x3);
        src_temp(prologue, tempP, swizzle(0, 1, 0, 0));
        src_cb(prologue, options.cbSlot, 2 * k, swizzle(0, 1, 0, 0));
        prologue.push_back(instruction(kOpLt, 8));
        dst(prologue, kTemp, tempB, 0xc);
        src_temp(prologue, tempP, swizzle(0, 0, 0, 1));
        src_cb(prologue, options.cbSlot, 2 * k, swizzle(0, 0, 2, 3));
        prologue.push_back(instruction(kOpAnd, 7));
        dst(prologue, kTemp, tempB, 0x3);
        src_temp(prologue, tempB, swizzle(0, 1, 0, 0));
        src_temp(prologue, tempB, swizzle(2, 3, 2, 2));
        prologue.push_back(instruction(kOpAnd, 7));
        dst(prologue, kTemp, tempB, 0x1);
        src_temp(prologue, tempB, swizzle(0, 0, 0, 0));
        src_temp(prologue, tempB, swizzle(1, 1, 1, 1));
        prologue.push_back(instruction(kOpMad, 11));  // B.yz = P.xy * S.xy + S.zw
        dst(prologue, kTemp, tempB, 0x6);
        src_temp(prologue, tempP, swizzle(0, 0, 1, 0));
        src_cb(prologue, options.cbSlot, 2 * k + 1, swizzle(0, 0, 1, 0));
        src_cb(prologue, options.cbSlot, 2 * k + 1, swizzle(0, 2, 3, 0));
        prologue.push_back(instruction(kOpMovc, 9));  // P.xy = B.x ? B.yz : P.xy
        dst(prologue, kTemp, tempP, 0x3);
        src_temp(prologue, tempB, swizzle(0, 0, 0, 0));
        src_temp(prologue, tempB, swizzle(1, 2, 1, 1));
        src_temp(prologue, tempP, swizzle(0, 1, 0, 0));
    }
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        if (i == firstInstruction) {
            if (!tempsAt)
                out.insert(out.end(), {instruction(kOpDclTemps, 2), 2u});
            out.insert(out.end(), prologue.begin(), prologue.end());
        }
        const uint32_t n = length_of(tokens + i, length - i);
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (i == tempsAt)
            out[start + 1] = temps + 2;
        for (const auto& [at, index] : reads)
            if (at >= i && at < i + n) {  // input -> temp, the index the temp's
                out[start + (at - i)] = (out[start + (at - i)] & ~(0xffu << 12)) | (kTemp << 12);
                out[start + (index - i)] = tempP;
            }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}


namespace {

// The components a source reads into a destination mask, in the mask's order (up to 4).
std::vector<int> read_into(const Op& src, uint32_t mask) {
    std::vector<int> r;
    int c[4];
    if (!swizzle_of(src, c))
        return r;
    for (int k = 0; k < 4; ++k)
        if (mask & (1u << k))
            r.push_back(c[k]);
    return r;
}

}  // namespace

EyeMarch add_eye_march(const uint8_t* data, size_t size, const EyeMarchOptions& options) {
    EyeMarch r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    for (Chunk& c : chunks)
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
    if (!program || program->data.size() < 8) {
        r.error = "no SHDR/SHEX";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    const auto moved = [&](uint32_t slot) -> int {
        for (int k = 0; k < 3; ++k)
            if (options.from[k] == slot)
                return k;
        return -1;
    };
    // The first index token of the operand at `at` (past any extended operand tokens).
    const auto index_at = [](const uint32_t* t, size_t at) {
        size_t i = at + 1;
        for (bool extended = (t[at] >> 31) != 0; extended; ++i)
            extended = (t[i] >> 31) != 0;
        return i;
    };
    // First pass: the declarations (the moved slots' own, none of the new slots taken), and what the march reads.
    size_t lastCbDcl = 0, globalFlagsEnd = 2;
    std::vector<std::pair<size_t, uint32_t>> resourceDcls;  // where, its length
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            if (n >= 3 && tokens[i + 2] == options.cbTo) {
                r.error = "the eye View's constant buffer slot is in use";
                return r;
            }
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclResource && n >= 3) {
            for (int k = 0; k < 3; ++k)
                if (tokens[i + 2] == options.to[k]) {
                    r.error = "a resource slot for the eye's textures is in use";
                    return r;
                }
            if (moved(tokens[i + 2]) >= 0)
                resourceDcls.push_back({i, n});
        } else if (op == kOpSampleL && operands_of(tokens + i, n, ops) && ops.size() >= 4) {
            if (ops[1].o.type == kTemp && ops[2].o.type == kResource && ops[2].o.index0Immediate && moved(ops[2].o.index0) >= 0)
                ++r.marchReads;
        } else if (!is_declaration(op) && operands_of(tokens + i, n, ops)) {
            for (const Op& o : ops)
                if (o.o.type == kConstantBuffer && o.o.index0Immediate && o.o.index0 == options.cbFrom &&
                    o.o.dims >= 2 && (o.o.index1Representation == 0) && o.o.index1 == options.cbRegister)
                    ++r.biasReads;
        }
        i += n;
    }
    if (resourceDcls.size() != 3 || r.marchReads == 0 || r.biasReads == 0) {
        r.error = r.marchReads == 0 ? "no march reads (sample_l at a computed position)" : r.biasReads == 0 ? "no screen-position bias read"
                                                                                                         : "the moved resources undeclared";
        return r;
    }
    // Second pass: copy; each moved slot's declaration repeated for its new slot, the eye View's buffer declared, the
    // march's reads moved to the eye's textures, the screen-position bias read from the eye's View.
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbTo,
                                         options.cbRegister + 1};
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (op == kOpDclResource && n >= 3 && moved(tokens[i + 2]) >= 0) {
            const int k = moved(tokens[i + 2]);
            const size_t copy = out.size();
            out.insert(out.end(), tokens + i, tokens + i + n);
            out[copy + 2] = options.to[k];
        } else if (op == kOpSampleL && operands_of(tokens + i, n, ops) && ops.size() >= 4 && ops[1].o.type == kTemp &&
                   ops[2].o.type == kResource && ops[2].o.index0Immediate && moved(ops[2].o.index0) >= 0) {
            out[start + index_at(tokens + i, ops[2].at)] = options.to[moved(ops[2].o.index0)];
        } else if (!is_declaration(op) && operands_of(tokens + i, n, ops)) {
            for (const Op& o : ops)
                if (o.o.type == kConstantBuffer && o.o.index0Immediate && o.o.index0 == options.cbFrom && o.o.dims >= 2 &&
                    o.o.index1Representation == 0 && o.o.index1 == options.cbRegister)
                    out[start + index_at(tokens + i, o.at)] = options.cbTo;
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}

EyeTrace add_eye_trace(const uint8_t* data, size_t size, const EyeTraceOptions& options) {
    EyeTrace r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    for (Chunk& ch : chunks)
        if (ch.fourcc == fourcc("SHDR") || ch.fourcc == fourcc("SHEX"))
            program = &ch;
    if (!program || program->data.size() < 8) {
        r.error = "no SHDR/SHEX";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    constexpr uint32_t kOpIf = 31, kOpElse = 18, kOpEndIf = 21;
    const auto index_at = [](const uint32_t* t, size_t at) {
        size_t i = at + 1;
        for (bool extended = (t[at] >> 31) != 0; extended; ++i)
            extended = (t[i] >> 31) != 0;
        return i;
    };
    // First pass: declarations, the block (the innermost `if` around the first read of the parameters' register).
    std::map<uint32_t, size_t> cbDcl, resDcl;  // slot -> where its declaration is
    std::vector<size_t> ifStack;
    size_t blockStart = 0, blockEnd = 0;
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpDclConstantBuffer && n >= 4) {
            cbDcl[tokens[i + 2]] = i;
        } else if (op == kOpDclResource && n >= 3) {
            resDcl[tokens[i + 2]] = i;
        } else if (op == kOpIf) {
            ifStack.push_back(i);
        } else if (op == kOpEndIf) {
            if (ifStack.empty()) {
                r.error = "unbalanced if";
                return r;
            }
            if (blockStart && ifStack.back() == blockStart && !blockEnd)
                blockEnd = i + n;
            ifStack.pop_back();
        } else if (!blockStart && !is_declaration(op) && operands_of(tokens + i, n, ops)) {
            for (const Op& o : ops)
                if (o.o.type == kConstantBuffer && o.o.index0Immediate && o.o.index0 == options.paramsSlot && o.o.dims >= 2 &&
                    o.o.index1Representation == 0 && o.o.index1 == options.paramsRegister) {
                    if (ifStack.empty()) {
                        r.error = "the trace's parameters read outside an if block";
                        return r;
                    }
                    blockStart = ifStack.back();
                }
        }
        i += n;
    }
    if (!blockStart || !blockEnd) {
        r.error = blockStart ? "the trace's block never closes" : "no read of the trace's parameters";
        return r;
    }
    // The block's slots, each given a free one.
    std::set<uint32_t> usedCb, usedRes;
    for (size_t i = blockStart; i < blockEnd;) {
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (op != kOpElse && !is_declaration(op) && operands_of(tokens + i, n, ops))
            for (const Op& o : ops) {
                if (o.o.type == kConstantBuffer && o.o.index0Immediate)
                    usedCb.insert(o.o.index0);
                else if (o.o.type == kResource && o.o.index0Immediate)
                    usedRes.insert(o.o.index0);
            }
        ++r.blockInstructions;
        i += n;
    }
    std::map<uint32_t, uint32_t> cbTo, resTo;
    uint32_t nextCb = options.firstFreeCb, nextRes = options.firstFreeResource;
    for (const uint32_t s : usedCb) {
        if (!cbDcl.count(s)) {
            r.error = "a constant buffer read without a declaration";
            return r;
        }
        while (nextCb <= 13 && cbDcl.count(nextCb))
            ++nextCb;
        if (nextCb > 13) {
            r.error = "no free constant buffer slots for the trace";
            return r;
        }
        cbTo[s] = nextCb++;
    }
    for (const uint32_t s : usedRes) {
        if (!resDcl.count(s)) {
            r.error = "a texture read without a declaration";
            return r;
        }
        while (nextRes <= 127 && resDcl.count(nextRes))
            ++nextRes;
        if (nextRes > 127) {
            r.error = "no free texture slots for the trace";
            return r;
        }
        resTo[s] = nextRes++;
    }
    for (const auto& kv : cbTo)
        r.cbs.push_back(kv);
    for (const auto& kv : resTo)
        r.resources.push_back(kv);
    // Second pass: each moved slot's declaration repeated for its new slot; the block's operands moved.
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (op == kOpDclConstantBuffer && n >= 4 && cbTo.count(tokens[i + 2])) {
            const size_t copy = out.size();
            out.insert(out.end(), tokens + i, tokens + i + n);
            out[copy + 2] = cbTo[tokens[i + 2]];
        } else if (op == kOpDclResource && n >= 3 && resTo.count(tokens[i + 2])) {
            const size_t copy = out.size();
            out.insert(out.end(), tokens + i, tokens + i + n);
            out[copy + 2] = resTo[tokens[i + 2]];
        } else if (i >= blockStart && i < blockEnd && op != kOpElse && !is_declaration(op) && operands_of(tokens + i, n, ops)) {
            for (const Op& o : ops) {
                if (o.o.type == kConstantBuffer && o.o.index0Immediate && cbTo.count(o.o.index0)) {
                    out[start + index_at(tokens + i, o.at)] = cbTo[o.o.index0];
                    ++r.operandsMoved;
                } else if (o.o.type == kResource && o.o.index0Immediate && resTo.count(o.o.index0)) {
                    out[start + index_at(tokens + i, o.at)] = resTo[o.o.index0];
                    ++r.operandsMoved;
                }
            }
        }
        i += n;
    }
    out[1] = static_cast<uint32_t>(out.size());
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}

MsDims add_ms_dims(const uint8_t* data, size_t size, const MsDimsOptions& options) {
    constexpr uint32_t kOpResinfo = 61, kOpUtof = 86;
    constexpr uint32_t kDimTexture2DMS = 4, kDimTexture2DMSArray = 9;
    constexpr uint32_t kResinfoFloat = 0, kResinfoRcpFloat = 1, kResinfoUint = 2;
    MsDims r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    for (Chunk& c : chunks)
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
    if (!program || program->data.size() < 8) {
        r.error = "no SHDR/SHEX";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    struct Read {
        size_t at = 0, n = 0;          // the resinfo instruction
        size_t destAt = 0, destLen = 0;
        uint32_t mask = 0, type = 0, reg = 0;
        int swz[4] = {};
    };
    std::vector<bool> multisampled(128, false);
    std::vector<Read> reads;
    size_t lastCbDcl = 0, globalFlagsEnd = 2;
    bool slotInUse = false;
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpDclResource) {
            const uint32_t dim = (tokens[i] >> 11) & 0x1f;
            Operand o;
            if (n >= 3 && read_operand(tokens + i + 1, n - 1, o) && o.type == kResource && o.index0Immediate &&
                o.index0 < 128 && (dim == kDimTexture2DMS || dim == kDimTexture2DMSArray))
                multisampled[o.index0] = true;
        } else if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            slotInUse = slotInUse || (n >= 3 && tokens[i + 2] == options.cbSlot);
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpResinfo) {
            // resinfo[_type] dest.mask, mip, t#.swizzle
            if (!operands_of(tokens + i, n, ops) || ops.size() != 3) {
                r.error = "an unreadable resinfo";
                return r;
            }
            const Op& res = ops[2];
            if (res.o.type == kResource && res.o.index0Immediate && res.o.index0 < 128 && multisampled[res.o.index0]) {
                Read rd;
                rd.at = i;
                rd.n = n;
                rd.destAt = ops[0].at;
                rd.destLen = ops[0].len;
                rd.mask = mask_of(ops[0]);
                rd.type = (tokens[i] >> 11) & 3;
                rd.reg = res.o.index0;
                if (!swizzle_of(res, rd.swz) || ((ops[0].token >> 2) & 3) != 0) {
                    r.error = "a resinfo with an unexpected operand selection";
                    return r;
                }
                if (rd.type != kResinfoFloat && rd.type != kResinfoRcpFloat && rd.type != kResinfoUint) {
                    r.error = "a resinfo of an unknown return type";
                    return r;
                }
                reads.push_back(rd);
                r.registers[rd.reg / 32] |= 1u << (rd.reg % 32);
            }
        }
        i += n;
    }
    r.reads = static_cast<int>(reads.size());
    if (reads.empty()) {
        r.error = "no resinfo on a multisampled texture";
        return r;
    }
    if (slotInUse) {
        r.error = "the remap's constant buffer slot is in use";
        return r;
    }
    uint32_t highest = 0;
    for (const Read& rd : reads)
        highest = std::max(highest, rd.reg);
    r.rows = options.firstRow + highest + 1;
    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbSlot, r.rows};
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    std::vector<uint32_t> out(tokens, tokens + 2);
    size_t next = 0;
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        const uint32_t n = length_of(tokens + i, length - i);
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (next < reads.size() && reads[next].at == i) {
            const Read& rd = reads[next++];
            // The components the width and height went to, and where each reads it in the row.
            uint32_t mask = 0;
            int pick[4] = {0, 0, 0, 0};
            for (int c = 0; c < 4; ++c)
                if ((rd.mask >> c) & 1 && rd.swz[c] <= 1) {
                    mask |= 1u << c;
                    pick[c] = rd.swz[c] + (rd.type == kResinfoRcpFloat ? 2 : 0);
                }
            if (mask) {
                const uint32_t len = static_cast<uint32_t>(1 + rd.destLen + 3);
                out.push_back(instruction(rd.type == kResinfoFloat ? kOpUtof : kOpMov, len));
                const size_t destStart = out.size();
                out.insert(out.end(), tokens + i + rd.destAt, tokens + i + rd.destAt + rd.destLen);
                out[destStart] = (out[destStart] & ~(0xfu << 4)) | (mask << 4);
                src_cb(out, options.cbSlot, options.firstRow + rd.reg, swizzle(pick[0], pick[1], pick[2], pick[3]));
            }
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}

SampleScale add_sample_scale(const uint8_t* data, size_t size, const SampleScaleOptions& options) {
    constexpr uint32_t kOpGather4 = 109, kOpGather4C = 126, kOpGather4Po = 127, kOpGather4PoC = 128;
    constexpr uint32_t kDimTexture2D = 3;
    SampleScale r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    for (Chunk& c : chunks)
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
    if (!program || program->data.size() < 8) {
        r.error = "no SHDR/SHEX";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    // A sample to change: the instruction, its address operand (where and how long) and its Texture2D register.
    struct Site {
        size_t at = 0, n = 0, addrAt = 0, addrLen = 0;
        uint32_t reg = 0;
    };
    std::vector<bool> texture2d(128, false);
    std::vector<Site> sites;
    uint32_t temps = 0;
    size_t tempsAt = 0, lastCbDcl = 0, firstInstruction = 0, globalFlagsEnd = 2;
    bool slotInUse = false;
    std::string refused;
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpDclResource) {
            const uint32_t dim = (tokens[i] >> 11) & 0x1f;
            Operand o;
            if (n >= 3 && read_operand(tokens + i + 1, n - 1, o) && o.type == kResource && o.index0Immediate &&
                o.index0 < 128 && dim == kDimTexture2D)
                texture2d[o.index0] = true;
        } else if (op == kOpDclConstantBuffer) {
            lastCbDcl = i + n;
            slotInUse = slotInUse || (n >= 3 && tokens[i + 2] == options.cbSlot);
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclTemps) {
            temps = n >= 2 ? tokens[i + 1] : 0;
            tempsAt = i;
        } else if (!is_declaration(op)) {
            if (!firstInstruction)
                firstInstruction = i;
            const bool plainSample = (op >= kOpSample && op <= kOpSampleB && op != kOpSampleD) || op == kOpGather4 ||
                                     op == kOpGather4C;
            const bool offsetGather = op == kOpGather4Po || op == kOpGather4PoC;
            if (plainSample || offsetGather || op == kOpSampleD) {
                // dest, address, [offset,] resource, sampler, ...
                if (!operands_of(tokens + i, n, ops) || ops.size() < (offsetGather ? 5u : 4u)) {
                    r.error = "an unreadable sample";
                    return r;
                }
                const Op& res = ops[offsetGather ? 3 : 2];
                if (res.o.type == kResource && (!res.o.index0Immediate || res.o.dims != 1)) {
                    refused = "a sample of a resource indexed at run time";
                } else if (res.o.type == kResource && res.o.index0 < 128 && texture2d[res.o.index0]) {
                    if (op == kOpSampleD) {
                        refused = "sample_d on a Texture2D (explicit gradients not scaled)";
                    } else {
                        Site s;
                        s.at = i;
                        s.n = n;
                        s.addrAt = ops[1].at;
                        s.addrLen = ops[1].len;
                        s.reg = res.o.index0;
                        sites.push_back(s);
                        r.registers[s.reg / 32] |= 1u << (s.reg % 32);
                    }
                }
            }
        }
        i += n;
    }
    r.samples = static_cast<int>(sites.size());
    if (sites.empty()) {
        r.error = refused.empty() ? "no sample on a Texture2D" : refused;
        return r;
    }
    if (!refused.empty()) {
        r.error = refused;
        return r;
    }
    if (slotInUse) {
        r.error = "the remap's constant buffer slot is in use";
        return r;
    }
    uint32_t highest = 0;
    for (const Site& s : sites) {
        highest = std::max(highest, s.reg);
        if (s.n - s.addrLen + 2 > kMaxInstructionLength || 1 + 2 + s.addrLen + 3 > kMaxInstructionLength) {
            r.error = "an instruction grown past its length field";
            return r;
        }
    }
    r.rows = options.firstRow + highest + 1;
    const uint32_t temp = temps;  // the twin's own temp: one past the shader's
    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbSlot, r.rows};
    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    std::vector<uint32_t> out(tokens, tokens + 2);
    size_t next = 0;
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        if (i == firstInstruction && !tempsAt)
            out.insert(out.end(), {instruction(kOpDclTemps, 2), 1u});
        const uint32_t n = length_of(tokens + i, length - i);
        if (next < sites.size() && sites[next].at == i) {
            const Site& s = sites[next++];
            // mul temp.xyzw, <the address as the shader wrote it>, cb[slot][firstRow + t].xyzw
            out.push_back(instruction(kOpMul, static_cast<uint32_t>(1 + 2 + s.addrLen + 3)));
            dst(out, kTemp, temp, 0xf);
            out.insert(out.end(), tokens + i + s.addrAt, tokens + i + s.addrAt + s.addrLen);
            src_cb(out, options.cbSlot, options.firstRow + s.reg, swizzle(0, 1, 2, 3));
            // The sample, its address now the temp (the opcode token's length field rewritten).
            const size_t start = out.size();
            out.insert(out.end(), tokens + i, tokens + i + s.addrAt);
            src_temp(out, temp, swizzle(0, 1, 2, 3));
            out.insert(out.end(), tokens + i + s.addrAt + s.addrLen, tokens + i + n);
            const uint32_t len = static_cast<uint32_t>(out.size() - start);
            out[start] = (out[start] & ~(0x7fu << 24)) | (len << 24);
        } else {
            const size_t start = out.size();
            out.insert(out.end(), tokens + i, tokens + i + n);
            if (i == tempsAt)
                out[start + 1] = temps + 1;
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}

ShaderResources shader_resources(const uint8_t* data, size_t size) {
    constexpr uint32_t kOpDclResourceRaw = 161, kOpDclResourceStructured = 162;
    constexpr uint32_t kDimTexture2DMS = 4, kDimTexture2DMSArray = 9;
    ShaderResources r;
    if (!data || size < 32)
        return r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks))
        return r;
    const Chunk* program = nullptr;
    for (const Chunk& c : chunks)
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
    if (!program || program->data.size() < 8)
        return r;
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t length = tokens[1];
    if (size_t{length} * 4 > program->data.size() || length < 2)
        return r;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length)
            return ShaderResources{};
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpDclResource || op == kOpDclResourceRaw || op == kOpDclResourceStructured) {
            Operand o;
            if (n < 2 || !read_operand(tokens + i + 1, n - 1, o) || o.type != kResource || o.dims != 1 ||
                !o.index0Immediate || o.index0 >= 128)
                return ShaderResources{};
            r.declared[o.index0 / 32] |= 1u << (o.index0 % 32);
            const uint32_t dim = (tokens[i] >> 11) & 0x1f;
            if (op == kOpDclResource && (dim == kDimTexture2DMS || dim == kDimTexture2DMSArray))
                r.multisampled[o.index0 / 32] |= 1u << (o.index0 % 32);
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (n >= 2 && read_operand(tokens + i + 1, n - 1, o) && o.type == kResource)
                return ShaderResources{};
        }
        i += n;
    }
    r.ok = true;
    return r;
}

OwnPixelLoads add_own_pixel_loads(const uint8_t* data, size_t size) {
    OwnPixelLoads r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    Chunk* signature = nullptr;
    for (Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("ISGN"))
            signature = &c;
    }
    if (!program || !signature || program->data.size() < 8) {
        r.error = !program ? "no SHDR/SHEX" : "no ISGN";
        return r;
    }
    std::vector<Element> inputs;
    if (!read_signature(signature->data, inputs)) {
        r.error = "unreadable input signature";
        return r;
    }
    Element* position = nullptr;
    for (Element& el : inputs)
        if (el.systemValue == kNamePosition)
            position = &el;
    if (!position) {
        r.error = "no SV_Position input";
        return r;
    }
    const uint32_t posReg = position->reg;
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    constexpr uint32_t kOpFtoi = 27;
    struct Chain {
        uint32_t mask = 0;   // rA's components holding the screen texel
        int comps[2] = {};   // in the mask's order
    };
    struct Site {
        size_t srcAt = 0;    // the ftoi's source operand, in program tokens
        uint32_t dstReg = 0, dstMask = 0;
        bool confirmed = false;
    };
    std::map<uint32_t, Chain> chains;  // temp -> its chain
    std::vector<Site> sites, done;
    size_t lastInputDcl = 0, firstOutputDcl = 0, tempsAt = 0, firstInstruction = 0, positionDclAt = 0;
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (is_declaration(op)) {
            if (op == kOpDclInputPs || op == kOpDclInputPsSgv || op == kOpDclInputPsSiv) {
                lastInputDcl = i + n;
                Operand o;
                if (read_operand(tokens + i + 1, n - 1, o) && o.type == kInput && o.index0Immediate && o.index0 == posReg)
                    positionDclAt = i;
            } else if ((op == kOpDclOutput || op == kOpDclOutputSgv || op == kOpDclOutputSiv) && !firstOutputDcl) {
                firstOutputDcl = i;
            } else if (op == kOpDclTemps) {
                tempsAt = i;
            } else if (op == kOpDclIndexRange) {
                Operand o;
                if (read_operand(tokens + i + 1, n - 1, o) && o.type == kInput && o.index0 <= posReg &&
                    posReg < o.index0 + tokens[i + n - 1]) {
                    r.error = "SV_Position in an index range";
                    return r;
                }
            }
            i += n;
            continue;
        }
        if (!firstInstruction)
            firstInstruction = i;
        const bool parsed = operands_of(tokens + i, n, ops);
        // An ld reading a pending site's register confirms it (the coordinate is its first source).
        if (parsed && op == kOpLd && ops.size() >= 2 && plain(ops[1], kTemp))
            for (Site& s : sites)
                if (s.dstReg == ops[1].o.index0)
                    s.confirmed = true;
        // What this instruction writes (its first operand, a temp): chains and pending sites it breaks.
        uint32_t wReg = ~0u, wMask = 0;
        if (parsed && !ops.empty() && ops[0].o.type == kTemp && ops[0].o.index0Immediate) {
            wReg = ops[0].o.index0;
            wMask = mask_of(ops[0]);
        }
        bool keep = false;
        if (parsed && op == kOpDiv && ops.size() == 3 && plain(ops[0], kTemp) && plain(ops[1], kInput) &&
            plain(ops[2], kInput) && ops[1].o.index0 == ops[2].o.index0 && ops[1].o.index0 != posReg) {
            const uint32_t m = mask_of(ops[0]);
            const std::vector<int> num = read_into(ops[1], m), den = read_into(ops[2], m);
            if (num.size() == 2 && den.size() == 2 && den[0] == den[1] && num[0] != den[0] && num[1] != den[0] &&
                num[0] != num[1]) {
                Chain c;
                c.mask = m;
                int k = 0;
                for (int b = 0; b < 4; ++b)
                    if (m & (1u << b))
                        c.comps[k++] = b;
                chains[wReg] = c;
                keep = true;
            }
        } else if (parsed && op == kOpMul && ops.size() == 3 && wReg != ~0u && chains.count(wReg) &&
                   wMask == chains[wReg].mask) {
            // rA.ab = rA.ab * x (either order): the chain goes on.
            for (int s = 1; s <= 2; ++s)
                if (plain(ops[s], kTemp) && ops[s].o.index0 == wReg) {
                    const std::vector<int> in = read_into(ops[s], wMask);
                    const Chain& c = chains[wReg];
                    if (in.size() == 2 && in[0] == c.comps[0] && in[1] == c.comps[1])
                        keep = true;
                }
        } else if (parsed && op == kOpFtoi && ops.size() == 2 && plain(ops[0], kTemp) && plain(ops[1], kTemp) &&
                   chains.count(ops[1].o.index0)) {
            const Chain& c = chains[ops[1].o.index0];
            const uint32_t m = mask_of(ops[0]);
            const std::vector<int> in = read_into(ops[1], m);
            if (in.size() == 2 && in[0] == c.comps[0] && in[1] == c.comps[1]) {
                Site s;
                s.srcAt = i + ops[1].at;
                s.dstReg = wReg;
                s.dstMask = m;
                // A site on the same register replaced: the older one stands or falls as it is.
                for (auto it = sites.begin(); it != sites.end();)
                    if (it->dstReg == wReg) {
                        if (it->confirmed)
                            done.push_back(*it);
                        it = sites.erase(it);
                    } else {
                        ++it;
                    }
                sites.push_back(s);
                wReg = ~0u;  // the new site's own write
            }
        }
        if (!keep && wReg != ~0u) {
            if (auto it = chains.find(wReg); it != chains.end() && (it->second.mask & wMask))
                chains.erase(it);
            for (auto it = sites.begin(); it != sites.end();)
                if (it->dstReg == wReg && (it->dstMask & wMask)) {
                    if (it->confirmed)
                        done.push_back(*it);
                    it = sites.erase(it);
                } else {
                    ++it;
                }
        }
        // Control flow ends a straight run: keep it simple (only what one block shows).
        if (op == kOpRet || op == kOpRetc)
            for (const Site& s : sites)
                if (s.confirmed)
                    done.push_back(s);
        if (op == kOpRet || op == kOpRetc)
            sites.clear();
        i += n;
    }
    for (const Site& s : sites)
        if (s.confirmed)
            done.push_back(s);
    if (done.empty()) {
        r.error = "no ld at a projected screen position";
        return r;
    }
    std::vector<uint32_t> prog(tokens, tokens + length);
    std::set<size_t> patched;
    for (const Site& s : done) {
        if (!patched.insert(s.srcAt).second)
            continue;
        int sw[4] = {0, 0, 0, 0};
        int k = 0;
        for (int b = 0; b < 4; ++b)
            if (s.dstMask & (1u << b))
                sw[b] = k++;  // the mask's first component takes x, its second y
        prog[s.srcAt] = operand(2, 1, swizzle(sw[0], sw[1], sw[2], sw[3]), kInput, 1);
        prog[s.srcAt + 1] = posReg;
        ++r.loads;
    }
    // SV_Position declared where the shader didn't (its mask gains x and y where it had none).
    std::vector<uint32_t> positionDcl;
    if (!positionDclAt) {
        positionDcl.push_back(instruction(kOpDclInputPsSiv, 4) | (kInterpolationLinearNoPerspective << 11));
        dst(positionDcl, kInput, posReg, 0x3);
        positionDcl.push_back(kNamePosition);
    }
    const size_t positionAt = lastInputDcl ? lastInputDcl : firstOutputDcl ? firstOutputDcl : tempsAt ? tempsAt : firstInstruction;
    std::vector<uint32_t> out(prog.begin(), prog.begin() + 2);
    for (size_t i = 2; i < length;) {
        if (i == positionAt)
            out.insert(out.end(), positionDcl.begin(), positionDcl.end());
        const uint32_t n = length_of(prog.data() + i, length - i);
        const size_t start = out.size();
        out.insert(out.end(), prog.begin() + i, prog.begin() + i + n);
        if (i == positionDclAt && ((prog[i + 1] >> 2) & 3) == 0)
            out[start + 1] |= 0x3u << 4;
        i += n;
    }
    out[1] = static_cast<uint32_t>(out.size());
    position->neverWritten |= 0x3;
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    signature->data = write_signature(inputs);
    r.bytecode = write_chunks(chunks);
    return r;
}

SlotOutput add_slot_output(const uint8_t* data, size_t size, const SlotOutputOptions& options) {
    SlotOutput r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    Chunk* signature = nullptr;
    for (Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("OSGN"))
            signature = &c;
    }
    if (!program || !signature || program->data.size() < 8) {
        r.error = !program ? "no SHDR/SHEX" : "no OSGN (OSG1/OSG5 not handled)";
        return r;
    }
    std::vector<Element> outputs;
    if (!read_signature(signature->data, outputs)) {
        r.error = "unreadable output signature";
        return r;
    }
    uint32_t targetName = kNameTarget;
    bool normalTaken = false, detailTaken = false;
    for (const Element& el : outputs) {
        if (el.reg == options.reg || (el.name == "SV_Target" && el.index == options.reg)) {
            r.error = "the slot's render target is written already";
            return r;
        }
        if (options.normalReg != ~0u &&
            (el.reg == options.normalReg || (el.name == "SV_Target" && el.index == options.normalReg)))
            normalTaken = true;
        if (options.detailReg != ~0u &&
            (el.reg == options.detailReg || (el.name == "SV_Target" && el.index == options.detailReg)))
            detailTaken = true;
        if (el.name == "SV_Target")
            targetName = el.systemValue;  // as the compiler records it
    }
    // The normal's inputs: TEXCOORD<first..first+2> with z in the input signature.
    uint32_t normalInputs[3] = {~0u, ~0u, ~0u};
    bool wantNormal = options.normalReg != ~0u && !normalTaken;
    if (wantNormal) {
        std::vector<Element> inputs;
        const Chunk* isgn = nullptr;
        for (const Chunk& c : chunks)
            if (c.fourcc == fourcc("ISGN"))
                isgn = &c;
        if (isgn && read_signature(isgn->data, inputs))
            for (const Element& el : inputs)
                if (el.name == "TEXCOORD" && el.index >= options.normalFirst && el.index < options.normalFirst + 3 &&
                    (el.mask & 0x4))
                    normalInputs[el.index - options.normalFirst] = el.reg;
        wantNormal = normalInputs[0] != ~0u && normalInputs[1] != ~0u && normalInputs[2] != ~0u;
    }
    bool normalDeclared[3] = {};
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    // Where the declarations go: the resource after the last resource-like declaration (or the global flags), the output
    // after the last output declaration (or before the temps / the first instruction).
    size_t globalFlagsEnd = 2, lastResourceDcl = 0, lastOutputDcl = 0, tempsAt = 0, firstInstruction = 0;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (!firstInstruction && !is_declaration(op))
            firstInstruction = i;
        if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclResource || op == kOpDclConstantBuffer || op == 90 /* dcl_sampler */ ||
                   (op >= 143 && op <= 162)) {  // D3D11's resource, UAV and structured declarations among these
            if (op == kOpDclResource && n >= 3 && tokens[i + 2] == options.srvSlot) {
                r.error = "the slot's resource is declared already";
                return r;
            }
            lastResourceDcl = i + n;
        } else if (op == kOpDclOutput || op == kOpDclOutputSgv || op == kOpDclOutputSiv) {
            lastOutputDcl = i + n;
        } else if (op == kOpDclTemps) {
            tempsAt = i;
        } else if (wantNormal && (op == kOpDclInputPs || op == kOpDclInputPsSgv || op == kOpDclInputPsSiv) && n >= 3) {
            // The normal's inputs declared with their z (the shader reads them): the z is interpolated for us too.
            const uint32_t token = tokens[i + 1];
            const uint32_t mask = ((token >> 2) & 3) == 0 ? (token >> 4) & 0xf : 0;
            for (int k = 0; k < 3; ++k)
                if (((token >> 12) & 0xff) == kInput && tokens[i + 2] == normalInputs[k] && (mask & 0x4))
                    normalDeclared[k] = true;
        }
        i += n;
    }
    if (!firstInstruction) {
        r.error = "no instructions";
        return r;
    }
    wantNormal = wantNormal && normalDeclared[0] && normalDeclared[1] && normalDeclared[2];
    // The baked ambient occlusion: the first sample of `aoResource` into a temp whose mask has the component, copied to
    // the normal's w right after it.
    size_t aoAfter = 0;
    uint32_t aoTemp = 0, aoComp = 0;
    if (wantNormal && options.aoResource != ~0u && options.aoComponent < 4) {
        for (size_t i = firstInstruction; i < length && !aoAfter;) {
            const uint32_t n = length_of(tokens + i, length - i);
            if (!n || i + n > length)
                break;
            const uint32_t op = opcode_of(tokens[i]);
            if (op >= kOpSample && op <= kOpSampleB) {
                const size_t first = operands_at(tokens + i, n);
                Operand dst0, coord, res;
                const size_t l0 = first ? read_operand(tokens + i + first, n - first, dst0) : 0;
                const size_t l1 = l0 ? read_operand(tokens + i + first + l0, n - first - l0, coord) : 0;
                const size_t l2 = l1 ? read_operand(tokens + i + first + l0 + l1, n - first - l0 - l1, res) : 0;
                const uint32_t dtok = first ? tokens[i + first] : 0;
                const uint32_t rtok = l2 ? tokens[i + first + l0 + l1] : 0;
                if (l2 && res.type == kResource && res.index0Immediate && res.index0 == options.aoResource &&
                    dst0.type == kTemp && dst0.index0Immediate && ((dtok >> 2) & 3) == 0) {
                    // The destination component the texture's component lands in (the resource operand's swizzle
                    // picks the texel's component for each: `sample r0.x, ..., t0.yxzw` puts its .y in r0.x).
                    const uint32_t mask = (dtok >> 4) & 0xf;
                    const bool swizzled = ((rtok >> 2) & 3) == 1;
                    for (uint32_t c = 0; c < 4 && !aoAfter; ++c)
                        if ((mask & (1u << c)) &&
                            (swizzled ? ((rtok >> (4 + 2 * c)) & 3) : c) == options.aoComponent) {
                            aoAfter = i + n;
                            aoTemp = dst0.index0;
                            aoComp = c;
                        }
                }
            }
            i += n;
        }
    }
    // The bent normal: the coordinate operand of the first sample of `detailResource` (copied as it is: its register,
    // swizzle and any modifier), written right before that sample (its result may go to the coordinate's register).
    size_t detailAt = 0;
    std::vector<uint32_t> detailCoord;
    if (wantNormal && !detailTaken && options.detailReg != ~0u && options.detailResource != ~0u) {
        for (size_t i = firstInstruction; i < length && !detailAt;) {
            const uint32_t n = length_of(tokens + i, length - i);
            if (!n || i + n > length)
                break;
            const uint32_t op = opcode_of(tokens[i]);
            if (op >= kOpSample && op <= kOpSampleB) {
                const size_t first = operands_at(tokens + i, n);
                Operand dst0, coord, res;
                const size_t l0 = first ? read_operand(tokens + i + first, n - first, dst0) : 0;
                const size_t l1 = l0 ? read_operand(tokens + i + first + l0, n - first - l0, coord) : 0;
                const size_t l2 = l1 ? read_operand(tokens + i + first + l0 + l1, n - first - l0 - l1, res) : 0;
                const uint32_t ctok = l1 ? tokens[i + first + l0] : 0;
                if (l2 && res.type == kResource && res.index0Immediate && res.index0 == options.detailResource &&
                    (coord.type == kTemp || coord.type == kInput) && (ctok & 3) == 2 && ((ctok >> 2) & 3) == 1) {
                    detailAt = i;
                    detailCoord.assign(tokens + i + first + l0, tokens + i + first + l0 + l1);
                }
            }
            i += n;
        }
    }
    const bool wantDetail = !detailCoord.empty();
    const std::vector<uint32_t> resourceDcl = {instruction(kOpDclResource, 4) | (kResourceDimensionBuffer << 11),
                                               operand(0, 0, 0, kResource, 1), options.srvSlot,
                                               kReturnTypeUint | (kReturnTypeUint << 4) | (kReturnTypeUint << 8) |
                                                   (kReturnTypeUint << 12)};
    const std::vector<uint32_t> outputDcl = {instruction(kOpDclOutput, 3), operand(2, 0, 0x1, kOutput, 1), options.reg};
    // ld o<reg>.x, l(0, 0, 0, 0), t<srvSlot>.xxxx
    const std::vector<uint32_t> load = {instruction(kOpLd, 10),
                                        operand(2, 0, 0x1, kOutput, 1), options.reg,
                                        operand(2, 0, 0, kImm32, 0), 0u, 0u, 0u, 0u,
                                        operand(2, 1, swizzle(0, 0, 0, 0), kResource, 1), options.srvSlot};
    std::vector<uint32_t> normalDcl, normalCode;
    if (wantNormal) {
        normalDcl = {instruction(kOpDclOutput, 3), operand(2, 0, 0xf, kOutput, 1), options.normalReg};
        constexpr uint32_t kHalf = 0x3f000000u, kOne = 0x3f800000u;
        // mad o<n>.<c>, v<row c>.z, l(0.5), l(0.5) for c = x, y, z; mov o<n>.w, l(1)
        for (uint32_t k = 0; k < 3; ++k) {
            normalCode.push_back(instruction(kOpMad, 15));
            dst(normalCode, kOutput, options.normalReg, 1u << k);
            normalCode.push_back(operand(2, 2, 2, kInput, 1));  // select-1: .z
            normalCode.push_back(normalInputs[k]);
            normalCode.insert(normalCode.end(), {operand(2, 0, 0, kImm32, 0), kHalf, kHalf, kHalf, kHalf});
            normalCode.insert(normalCode.end(), {operand(2, 0, 0, kImm32, 0), kHalf, kHalf, kHalf, kHalf});
        }
        normalCode.push_back(instruction(kOpMov, 8));
        dst(normalCode, kOutput, options.normalReg, 0x8);
        normalCode.insert(normalCode.end(), {operand(2, 0, 0, kImm32, 0), kOne, kOne, kOne, kOne});
        if (wantDetail) {  // the bent normal's target (a float target: as it is): the vertex shader's normal until the sample
            normalDcl.insert(normalDcl.end(), {instruction(kOpDclOutput, 3), operand(2, 0, 0xf, kOutput, 1), options.detailReg});
            for (uint32_t k = 0; k < 3; ++k) {
                normalCode.push_back(instruction(kOpMov, 5));
                dst(normalCode, kOutput, options.detailReg, 1u << k);
                normalCode.push_back(operand(2, 2, 2, kInput, 1));
                normalCode.push_back(normalInputs[k]);
            }
            normalCode.push_back(instruction(kOpMov, 8));
            dst(normalCode, kOutput, options.detailReg, 0x8);
            normalCode.insert(normalCode.end(), {operand(2, 0, 0, kImm32, 0), kOne, kOne, kOne, kOne});
        }
    }
    std::vector<uint32_t> detailCode;
    if (wantDetail) {  // mov o<detail>.xyz, <the sample's coordinate>: as it is (a cube map's needn't be unit length; a
                       // UNORM target's x 0.5 + 0.5 clamped one past 1 and bent its direction)
        detailCode.push_back(instruction(kOpMov, static_cast<uint32_t>(1 + 2 + detailCoord.size())));
        dst(detailCode, kOutput, options.detailReg, 0x7);
        detailCode.insert(detailCode.end(), detailCoord.begin(), detailCoord.end());
    }
    const size_t resourceAt = lastResourceDcl ? lastResourceDcl : globalFlagsEnd;
    const size_t outputAt = lastOutputDcl ? lastOutputDcl : tempsAt ? tempsAt : firstInstruction;
    std::vector<uint32_t> out(tokens, tokens + 2);
    for (size_t i = 2; i < length;) {
        if (i == resourceAt)
            out.insert(out.end(), resourceDcl.begin(), resourceDcl.end());
        if (i == outputAt) {
            out.insert(out.end(), outputDcl.begin(), outputDcl.end());
            out.insert(out.end(), normalDcl.begin(), normalDcl.end());
        }
        if (i == firstInstruction) {
            out.insert(out.end(), load.begin(), load.end());
            out.insert(out.end(), normalCode.begin(), normalCode.end());
        }
        if (detailAt && i == detailAt)
            out.insert(out.end(), detailCode.begin(), detailCode.end());
        if (aoAfter && i == aoAfter) {  // mov o<n>.w, r<ao>.<component>
            const uint32_t c = aoComp;
            out.push_back(instruction(kOpMov, 5));
            dst(out, kOutput, options.normalReg, 0x8);
            src_temp(out, aoTemp, swizzle(static_cast<int>(c), static_cast<int>(c), static_cast<int>(c), static_cast<int>(c)));
        }
        const uint32_t n = length_of(tokens + i, length - i);
        out.insert(out.end(), tokens + i, tokens + i + n);
        i += n;
    }
    out[1] = static_cast<uint32_t>(out.size());

    size_t at = 0;  // by register (a depth output, register ~0, stays last)
    while (at < outputs.size() && outputs[at].reg < options.reg)
        ++at;
    outputs.insert(outputs.begin() + static_cast<std::ptrdiff_t>(at),
                   Element{"SV_Target", options.reg, targetName, kComponentUint32, options.reg, 0x1, 0xe});
    if (wantNormal) {
        size_t nat = 0;
        while (nat < outputs.size() && outputs[nat].reg < options.normalReg)
            ++nat;
        outputs.insert(outputs.begin() + static_cast<std::ptrdiff_t>(nat),
                       Element{"SV_Target", options.normalReg, targetName, kComponentFloat32, options.normalReg, 0xf, 0x0});
        r.normal = true;
        r.ao = aoAfter != 0;
        if (wantDetail) {
            size_t dat = 0;
            while (dat < outputs.size() && outputs[dat].reg < options.detailReg)
                ++dat;
            outputs.insert(outputs.begin() + static_cast<std::ptrdiff_t>(dat),
                           Element{"SV_Target", options.detailReg, targetName, kComponentFloat32, options.detailReg, 0xf, 0x0});
            r.detail = true;
        }
    }
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    signature->data = write_signature(outputs);
    r.bytecode = write_chunks(chunks);
    return r;
}

bool vertex_normal_rows(const uint8_t* data, size_t size, uint32_t first) {
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks))
        return false;
    const Chunk* program = nullptr;
    const Chunk* signature = nullptr;
    for (const Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("OSGN"))
            signature = &c;
    }
    std::vector<Element> outputs;
    if (!program || !signature || program->data.size() < 8 || !read_signature(signature->data, outputs))
        return false;
    uint32_t rows[3] = {~0u, ~0u, ~0u};
    for (const Element& el : outputs)
        if (el.name == "TEXCOORD" && el.index >= first && el.index < first + 3)
            rows[el.index - first] = el.reg;
    if (rows[0] == ~0u || rows[1] == ~0u || rows[2] == ~0u)
        return false;
    const size_t words = program->data.size() / 4;
    std::vector<uint32_t> t(words);
    std::memcpy(t.data(), program->data.data(), words * 4);
    if ((t[0] >> 16) != 1 || t[1] > words)  // a vertex shader
        return false;
    // Per row: the temp register whose component k (x, y, z for the rows) a `mov o<row>.z, r<T>.<k>` copies.
    int temp[3] = {-1, -1, -1};
    bool clash = false;
    for (size_t i = 2; i < t[1];) {
        const uint32_t n = length_of(&t[i], t[1] - i);
        if (!n || i + n > t[1])
            return false;
        if (opcode_of(t[i]) == kOpMov && !(t[i] >> 31) && n >= 5) {
            Operand d, s;
            const size_t dl = read_operand(&t[i + 1], n - 1, d);
            const size_t sl = dl ? read_operand(&t[i + 1 + dl], n - 1 - dl, s) : 0;
            const uint32_t dtok = t[i + 1], stok = dl ? t[i + 1 + dl] : 0;
            if (dl && sl && d.type == kOutput && d.index0Immediate && ((dtok >> 2) & 3) == 0) {
                const uint32_t mask = (dtok >> 4) & 0xf;
                for (int k = 0; k < 3; ++k) {
                    if (d.index0 != rows[k] || !(mask & 0x4))
                        continue;
                    // The z of this row: from one temp's component k (the swizzle's z slot picks k, or select-1 k).
                    const uint32_t mode = (stok >> 2) & 3;
                    const uint32_t comp = mode == 1 ? (stok >> (4 + 2 * 2)) & 3 : mode == 2 ? (stok >> 4) & 3 : 9;
                    if (s.type == kTemp && s.index0Immediate && comp == static_cast<uint32_t>(k))
                        temp[k] = temp[k] < 0 || temp[k] == static_cast<int>(s.index0) ? static_cast<int>(s.index0) : -2;
                    else
                        clash = true;  // the row's z from anything else
                }
            }
        }
        i += n;
    }
    return !clash && temp[0] >= 0 && temp[0] == temp[1] && temp[1] == temp[2];
}

bool constant_buffer_static_rows(const uint8_t* data, size_t size, uint32_t slot, uint64_t (&rows)[64]) {
    std::fill(std::begin(rows), std::end(rows), 0ull);
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks))
        return false;
    for (const Chunk& c : chunks) {
        if (c.fourcc != fourcc("SHDR") && c.fourcc != fourcc("SHEX"))
            continue;
        const size_t words = c.data.size() / 4;
        if (words < 2)
            return false;
        std::vector<uint32_t> t(words);
        std::memcpy(t.data(), c.data.data(), words * 4);
        for (size_t i = 2; i < words;) {
            const uint32_t n = length_of(&t[i], words - i);
            if (!n || i + n > words)
                return false;
            const uint32_t op = opcode_of(t[i]);
            if (!is_declaration(op)) {
                const size_t first = operands_at(&t[i], n);
                if (!first)
                    return false;
                for (size_t at = i + first; at < i + n;) {
                    Operand o;
                    const size_t len = read_operand(&t[at], i + n - at, o);
                    if (!len)
                        return false;
                    if (o.type == kConstantBuffer && o.dims == 2 && o.index0Immediate && o.index0 == slot &&
                        o.index1Representation == 0 && o.index1 < 4096)
                        rows[o.index1 / 64] |= 1ull << (o.index1 % 64);
                    at += len;
                }
            }
            i += n;
        }
        return true;
    }
    return false;
}

bool constant_buffer_colour_rows(const uint8_t* data, size_t size, uint32_t slot, uint64_t (&rows)[64]) {
    std::fill(std::begin(rows), std::end(rows), 0ull);
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks))
        return false;
    for (const Chunk& c : chunks) {
        if (c.fourcc != fourcc("SHDR") && c.fourcc != fourcc("SHEX"))
            continue;
        const size_t words = c.data.size() / 4;
        if (words < 2)
            return false;
        std::vector<uint32_t> t(words);
        std::memcpy(t.data(), c.data.data(), words * 4);
        for (size_t i = 2; i < words;) {
            const uint32_t n = length_of(&t[i], words - i);
            if (!n || i + n > words)
                return false;
            const uint32_t op = opcode_of(t[i]);
            if (!is_declaration(op)) {
                const size_t first = operands_at(&t[i], n);
                if (!first)
                    return false;
                for (size_t at = i + first; at < i + n;) {
                    Operand o;
                    const size_t len = read_operand(&t[at], i + n - at, o);
                    if (!len)
                        return false;
                    const uint32_t token = t[at];
                    if (o.type == kConstantBuffer && o.dims == 2 && o.index0Immediate && o.index0 == slot &&
                        o.index1Representation == 0 && o.index1 < 4096 && (token & 3) == 2 && ((token >> 2) & 3) == 1) {
                        const uint32_t s = (token >> 4) & 0xff;
                        unsigned seen = 0;
                        for (int k = 0; k < 4; ++k)
                            seen |= 1u << ((s >> (2 * k)) & 3);
                        if (((seen & 1) + ((seen >> 1) & 1) + ((seen >> 2) & 1) + ((seen >> 3) & 1)) >= 3)
                            rows[o.index1 / 64] |= 1ull << (o.index1 % 64);
                    }
                    at += len;
                }
            }
            i += n;
        }
        return true;
    }
    return false;
}

uint32_t constant_buffer_vectors(const uint8_t* data, size_t size, uint32_t slot) {
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks))
        return 0;
    for (const Chunk& c : chunks) {
        if (c.fourcc != fourcc("SHDR") && c.fourcc != fourcc("SHEX"))
            continue;
        const size_t words = c.data.size() / 4;
        if (words < 2)
            return 0;
        std::vector<uint32_t> t(words);
        std::memcpy(t.data(), c.data.data(), words * 4);
        for (size_t i = 2; i < words;) {
            const uint32_t n = length_of(&t[i], words - i);
            if (!n || i + n > words)
                break;
            // dcl_constantbuffer cbN[size]: the operand (a constant buffer, two immediate indices), N, size.
            if (opcode_of(t[i]) == kOpDclConstantBuffer && n >= 4 && ((t[i + 1] >> 12) & 0xff) == kConstantBuffer &&
                ((t[i + 1] >> 20) & 3) == 2 && t[i + 2] == slot)
                return t[i + 3];
            i += n;
        }
    }
    return 0;
}

PositionRemap add_position_remap(const uint8_t* data, size_t size, const PositionRemapOptions& options) {
    PositionRemap r;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    int programAt = -1, outputsAt = -1;
    for (size_t c = 0; c < chunks.size(); ++c)
        if (chunks[c].fourcc == fourcc("SHDR") || chunks[c].fourcc == fourcc("SHEX"))
            programAt = static_cast<int>(c);
        else if (chunks[c].fourcc == fourcc("OSGN"))
            outputsAt = static_cast<int>(c);
    if (programAt < 0 || outputsAt < 0 || chunks[programAt].data.size() < 8) {
        r.error = programAt < 0 ? "no SHDR/SHEX" : "no OSGN";
        return r;
    }
    std::vector<Element> outputs;
    if (!read_signature(chunks[outputsAt].data, outputs)) {
        r.error = "unreadable output signature";
        return r;
    }
    uint32_t positionRegister = ~0u;
    for (const Element& el : outputs)
        if (el.systemValue == kNamePosition)
            positionRegister = el.reg;
    if (positionRegister == ~0u) {
        r.error = "no SV_Position output";
        return r;
    }
    const size_t words = chunks[programAt].data.size() / 4;
    std::vector<uint32_t> tokens(words);
    std::memcpy(tokens.data(), chunks[programAt].data.data(), words * 4);
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 1) {
        r.error = "not a vertex shader";
        return r;
    }
    if (length < 2 || length > words) {
        r.error = "program length";
        return r;
    }
    const uint32_t reg = options.inputRegister;
    // The operand at `at` (its token) of an instruction: its immediate values' place (kImm32), else 0.
    const auto imm_values = [&](size_t at, size_t len) -> size_t {
        const uint32_t comps = tokens[at] & 3;
        const size_t values = comps == 1 ? 1 : comps == 2 ? 4 : 0;
        return values && len > values ? at + len - values : 0;
    };
    const auto has_value = [&](size_t at, size_t len, float want) {
        const size_t v = imm_values(at, len);
        if (!v)
            return false;
        for (size_t k = v; k < at + len; ++k) {
            float f;
            std::memcpy(&f, &tokens[k], 4);
            if (f == want)
                return true;
        }
        return false;
    };

    // First pass: the declarations, and every read of the input classified.
    uint32_t temps = 0;
    size_t tempsAt = 0, lastCbDcl = 0, globalFlagsEnd = 2, firstInstruction = 0;
    int reads = 0, positionWrites = 0;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(&tokens[i], length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (!firstInstruction && !is_declaration(op))
            firstInstruction = i;
        if (op == kOpDclTemps) {
            if (n < 2) {
                r.error = "malformed declaration";
                return r;
            }
            temps = tokens[i + 1];
            tempsAt = i;
        } else if (op == kOpDclConstantBuffer) {
            if (n < 4) {
                r.error = "malformed declaration";
                return r;
            }
            lastCbDcl = i + n;
            if (tokens[i + 2] == options.cbSlot) {
                r.error = "the remap's constant buffer slot is in use";
                return r;
            }
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (read_operand(&tokens[i + 1], n - 1, o) && ((o.type == kInput && o.index0 <= reg && reg < o.index0 + tokens[i + n - 1]) ||
                                                           (o.type == kOutput && o.index0 <= positionRegister &&
                                                            positionRegister < o.index0 + tokens[i + n - 1]))) {
                r.error = "the input or the position in an index range";
                return r;
            }
        } else if (!is_declaration(op)) {
            const size_t first = operands_at(&tokens[i], n);
            if (!first) {
                r.error = "extended opcode chain past the instruction";
                return r;
            }
            struct Read {
                Operand o;
                size_t at, len;
            } ops[6];
            int count = 0;
            bool input = false;
            for (size_t at = i + first; at < i + n;) {
                Operand o;
                const size_t len = read_operand(&tokens[at], i + n - at, o);
                if (!len) {
                    r.error = "unreadable operand (opcode " + std::to_string(op) + ")";
                    return r;
                }
                if (o.type == kOutput && (!o.index0Immediate || o.index0 == positionRegister)) {
                    if (count != 0 || !o.index0Immediate) {
                        r.error = "SV_Position written other than as a first operand";
                        return r;
                    }
                    ++positionWrites;
                }
                if (o.type == kInput) {
                    if (!o.index0Immediate) {
                        r.error = "an input read by a relative index";
                        return r;
                    }
                    if (o.index0 == reg) {
                        if ((tokens[at] >> 31) != 0) {
                            r.error = "the input read with a modifier";
                            return r;
                        }
                        input = true;
                    }
                }
                if (count < 6)
                    ops[count] = {o, at, len};
                ++count;
                at += len;
            }
            if (input) {
                ++reads;
                const auto is_input = [&](int k) { return ops[k].o.type == kInput && ops[k].o.index0 == reg; };
                const auto cb0_row = [&](int k) {
                    const Operand& o = ops[k].o;
                    return o.type == kConstantBuffer && o.dims == 2 && o.index0Immediate && o.index0 == 0 &&
                                   o.index1Representation == 0
                               ? static_cast<int>(o.index1)
                               : -1;
                };
                bool known = false;
                if (op == kOpMad && count == 4 && is_input(1) && !is_input(2) && !is_input(3)) {
                    if (ops[2].o.type == kImm32 && ops[3].o.type == kImm32)  // the clip position
                        known = has_value(ops[2].at, ops[2].len, 2.0f) && has_value(ops[3].at, ops[3].len, -1.0f);
                    else if (const int k = cb0_row(2); k >= 0 && k == cb0_row(3) && (r.rectRow < 0 || r.rectRow == k)) {
                        r.rectRow = k;  // a rectangle: v * row.zw + row.xy
                        known = true;
                    }
                } else if (op == kOpMul && count == 3 && (is_input(1) != is_input(2))) {
                    if (const int s = cb0_row(is_input(1) ? 2 : 1); s >= 0 && (r.sizeRow < 0 || r.sizeRow == s)) {
                        r.sizeRow = s;  // screen pixels: v * the viewport size
                        known = true;
                    }
                }
                if (!known) {
                    r.error = "the input read other than as a position, rectangle or screen size (opcode " +
                              std::to_string(op) + ")";
                    return r;
                }
            }
        }
        i += n;
    }
    if (!firstInstruction || reads == 0) {
        r.error = reads ? "no instructions" : "the input never read";
        return r;
    }
    if (r.rectRow >= 0 && r.rectRow == r.sizeRow) {
        r.error = "one row as rectangle and size";
        return r;
    }
    // The caller rewrites those two rows for the region, so nothing else may read them: the rectangle row nowhere else,
    // the size row only as size.zw / size.xy (a texel size: the caller keeps that ratio).
    for (size_t i = firstInstruction; (r.rectRow >= 0 || r.sizeRow >= 0) && i < length;) {
        const uint32_t n = length_of(&tokens[i], length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (!is_declaration(op)) {
            bool input = false;
            int rect = 0, sized = 0, operands = 0;
            for (size_t at = i + operands_at(&tokens[i], n); at < i + n; ++operands) {
                Operand o;
                const size_t len = read_operand(&tokens[at], i + n - at, o);
                if (!len)
                    break;
                input = input || (o.type == kInput && o.index0 == reg);
                if (o.type == kConstantBuffer && o.dims == 2 && o.index0 == 0 && o.index1Representation == 0) {
                    rect += static_cast<int>(o.index1) == r.rectRow ? 1 : 0;
                    sized += static_cast<int>(o.index1) == r.sizeRow ? 1 : 0;
                }
                at += len;
            }
            if (!input && rect) {
                r.error = "the rectangle row read elsewhere";
                return r;
            }
            if (!input && sized && !(op == kOpDiv && sized == 2 && operands == 3)) {
                r.error = "the size row read elsewhere";
                return r;
            }
        }
        i += n;
    }
    if (positionWrites == 0) {
        r.error = "SV_Position never written";
        return r;
    }
    const uint32_t tempP = temps, tempT = temps + 1;  // the remapped vertex; the position before its undo

    const std::vector<uint32_t> cbDcl = {instruction(kOpDclConstantBuffer, 4),
                                         operand(2, 1, swizzle(0, 1, 2, 3), kConstantBuffer, 2), options.cbSlot, 2};
    // Before each ret: position.xy = T.xy * cb[1].xy + cb[1].zw (the remap's effect on the clip position undone, so
    // the draw covers the pixels it did); position.zw = T.zw.
    std::vector<uint32_t> epilogue;
    epilogue.push_back(instruction(kOpMad, 11));
    dst(epilogue, kOutput, positionRegister, 0x3);
    src_temp(epilogue, tempT, swizzle(0, 1, 0, 0));
    src_cb(epilogue, options.cbSlot, 1, swizzle(0, 1, 0, 0));
    src_cb(epilogue, options.cbSlot, 1, swizzle(2, 3, 2, 2));
    epilogue.push_back(instruction(kOpMov, 5));
    dst(epilogue, kOutput, positionRegister, 0xc);
    src_temp(epilogue, tempT, swizzle(0, 1, 2, 3));
    // At the start: P.zw = 0; P.xy = v.xy * cb[0].xy + cb[0].zw.
    std::vector<uint32_t> prologue;
    prologue.push_back(instruction(kOpMov, 8));
    dst(prologue, kTemp, tempP, 0xc);
    prologue.insert(prologue.end(), {operand(2, 0, 0, kImm32, 0), 0u, 0u, 0u, 0u});
    prologue.push_back(instruction(kOpMad, 11));  // 1 + dst 2 + input 2 + two constants of 3
    dst(prologue, kTemp, tempP, 0x3);
    src_input(prologue, reg, swizzle(0, 1, 0, 0));
    src_cb(prologue, options.cbSlot, 0, swizzle(0, 1, 0, 0));
    src_cb(prologue, options.cbSlot, 0, swizzle(2, 3, 2, 2));

    const size_t cbAt = lastCbDcl ? lastCbDcl : globalFlagsEnd;
    const auto retarget = [](std::vector<uint32_t>& code, size_t at, uint32_t type, uint32_t index) {
        code[at] = (code[at] & ~(0xffu << 12)) | (type << 12);
        size_t idx = at + 1;  // the first index: past any extended operand tokens
        for (bool extended = (code[at] >> 31) != 0; extended; ++idx)
            extended = (code[idx] >> 31) != 0;
        code[idx] = index;
    };
    std::vector<uint32_t> out(tokens.begin(), tokens.begin() + 2);
    for (size_t i = 2; i < length;) {
        if (i == cbAt)
            out.insert(out.end(), cbDcl.begin(), cbDcl.end());
        if (i == firstInstruction) {
            if (!tempsAt)
                out.insert(out.end(), {instruction(kOpDclTemps, 2), 2u});
            out.insert(out.end(), prologue.begin(), prologue.end());
        }
        const uint32_t n = length_of(&tokens[i], length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (op == kOpRet || op == kOpRetc)
            out.insert(out.end(), epilogue.begin(), epilogue.end());
        const size_t start = out.size();
        out.insert(out.end(), tokens.begin() + i, tokens.begin() + i + n);
        if (i == tempsAt)
            out[start + 1] = temps + 2;
        if (!is_declaration(op)) {
            size_t at = operands_at(&tokens[i], n);
            for (int k = 0; at && at < n; ++k) {
                Operand o;
                const size_t len = read_operand(&tokens[i + at], n - at, o);
                if (!len)
                    break;
                if (o.type == kInput && o.index0Immediate && o.index0 == reg)
                    retarget(out, start + at, kTemp, tempP);
                else if (k == 0 && o.type == kOutput && o.index0Immediate && o.index0 == positionRegister)
                    retarget(out, start + at, kTemp, tempT);
                at += len;
            }
        }
        i += n;
    }
    if (cbAt >= length)
        out.insert(out.end(), cbDcl.begin(), cbDcl.end());
    out[1] = static_cast<uint32_t>(out.size());
    chunks[programAt].data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                                  reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}

uint32_t shader_facts(const uint8_t* data, size_t size) {
    // The bits are mod_multi_view.hpp's kMultiViewFact* (this file doesn't include the SDK's headers).
    enum : uint32_t {
        kExamined = 1u << 0, kVertex = 1u << 1, kResinfo = 1u << 2, kResinfoMs = 1u << 3, kSampleInfo = 1u << 4,
        kSamplePos = 1u << 5, kLoadMs = 1u << 6, kLoad = 1u << 7, kLoadOffset = 1u << 8, kSampleAny = 1u << 9,
        kPosition = 1u << 10
    };
    constexpr uint32_t kOpLdMs = 46, kOpResinfo = 61, kOpGather4 = 109, kOpSamplePos = 110, kOpSampleInfo = 111,
                       kOpGather4C = 126, kOpGather4Po = 127, kOpGather4PoC = 128;
    constexpr uint32_t kDimTexture2DMS = 4, kDimTexture2DMSArray = 9;
    if (!data || size < 32)
        return 0;
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks))
        return 0;
    const Chunk* program = nullptr;
    for (const Chunk& c : chunks)
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
    if (!program || program->data.size() < 8)
        return 0;
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    const uint32_t stage = version >> 16;  // 0 pixel, 1 vertex
    if (size_t{length} * 4 > program->data.size() || length < 2 || stage > 1)
        return 0;
    uint32_t facts = kExamined | (stage == 1 ? kVertex : 0);
    std::vector<bool> multisampled(128, false);
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length)
            return facts;  // what was found before the walk broke off
        const uint32_t op = opcode_of(tokens[i]);
        // An extended opcode token of sample controls (type 1) with a non-zero offset: an immediate texel offset.
        bool offset = false;
        for (size_t at = 1, more = tokens[i] >> 31; more && at < n; ++at) {
            const uint32_t ext = tokens[i + at];
            if ((ext & 0x3f) == 1 && ((ext >> 9) & 0xfff) != 0)
                offset = true;
            more = ext >> 31;
        }
        if (op == kOpDclResource) {
            const uint32_t dim = (tokens[i] >> 11) & 0x1f;
            Operand o;
            if (n >= 3 && read_operand(tokens + i + 1, n - 1, o) && o.type == kResource && o.index0Immediate &&
                o.index0 < 128 && (dim == kDimTexture2DMS || dim == kDimTexture2DMSArray))
                multisampled[o.index0] = true;
        } else if (op == kOpDclInputPsSiv) {
            if (n >= 2 && tokens[i + n - 1] == kNamePosition)
                facts |= kPosition;
        } else if (op == kOpResinfo) {
            facts |= kResinfo;
            // resinfo dest, mip, t#: the resource is the last operand.
            size_t at = operands_at(tokens + i, n);
            Operand o;
            for (int k = 0; at && k < 3 && at < n; ++k) {
                const size_t len = read_operand(tokens + i + at, n - at, o);
                if (!len)
                    break;
                if (k == 2 && o.type == kResource && o.index0Immediate && o.index0 < 128 && multisampled[o.index0])
                    facts |= kResinfoMs;
                at += len;
            }
        } else if (op == kOpSampleInfo) {
            facts |= kSampleInfo;
        } else if (op == kOpSamplePos) {
            facts |= kSamplePos;
        } else if (op == kOpLd || op == kOpLdMs) {
            facts |= op == kOpLd ? kLoad : kLoadMs;
            if (offset)
                facts |= kLoadOffset;
        } else if ((op >= kOpSample && op <= kOpSampleB) || op == kOpGather4 || op == kOpGather4C || op == kOpGather4Po ||
                   op == kOpGather4PoC) {
            facts |= kSampleAny;
        }
        i += n;
    }
    return facts;
}

InputEcho make_input_echo(const uint8_t* data, size_t size) {
    InputEcho r;
    std::vector<Chunk> chunks;
    if (!data || !read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    const Chunk* program = nullptr;
    const Chunk* inputs = nullptr;
    for (const Chunk& c : chunks) {
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX"))
            program = &c;
        else if (c.fourcc == fourcc("ISGN"))
            inputs = &c;
    }
    if (!program || program->data.size() < 8) {
        r.error = "no SHDR/SHEX";
        return r;
    }
    uint32_t version = 0;
    std::memcpy(&version, program->data.data(), 4);
    if ((version >> 16) != 1) {
        r.error = "not a vertex shader";
        return r;
    }
    std::vector<Element> in;
    if (!inputs) {  // (ISG1 not handled; a shader with no input signature reads nothing)
        bool isg1 = false;
        for (const Chunk& c : chunks)
            isg1 = isg1 || c.fourcc == fourcc("ISG1");
        if (isg1) {
            r.error = "ISG1 not handled";
            return r;
        }
        r.readsNothing = true;
        return r;
    }
    if (!read_signature(inputs->data, in)) {
        r.error = "the input signature couldn't be read";
        return r;
    }
    std::vector<Element> echoed;
    for (Element e : in)
        if (e.systemValue == 0 && e.mask) {
            e.neverWritten = e.mask;  // (an input signature's "used" mask: the echo reads every component it declares)
            echoed.push_back(e);
        }
    if (echoed.empty()) {
        r.readsNothing = true;
        return r;
    }
    if (echoed.size() > 32) {
        r.error = "more than 32 inputs";
        return r;
    }
    std::vector<Element> out;
    for (size_t k = 0; k < echoed.size(); ++k) {
        const Element& e = echoed[k];
        int first = -1, count = 0;
        for (int c = 0; c < 4; ++c)
            if (e.mask & (1u << c)) {
                if (first < 0)
                    first = c;
                else if (!(e.mask & (1u << (c - 1)))) {
                    r.error = "an input with gaps in its components";
                    return r;
                }
                ++count;
            }
        if (e.reg >= 32) {
            r.error = "an input register past 31";
            return r;
        }
        Element o;
        o.name = "ECHO";
        o.index = static_cast<uint32_t>(k);
        o.systemValue = 0;
        o.componentType = e.componentType;
        o.reg = static_cast<uint32_t>(k);
        o.mask = e.mask;
        o.neverWritten = 0;
        out.push_back(o);
        r.fields.push_back({static_cast<uint32_t>(k), static_cast<uint8_t>(first), static_cast<uint8_t>(count)});
        r.stride += 4u * static_cast<uint32_t>(count);
    }
    // The program (vs_5_0): dcl_globalFlags refactoringAllowed; dcl_input v<r>.<mask> once per register (the union of
    // its elements' masks); dcl_output o<k>.<mask>; mov o<k>.<mask>, v<r>.xyzw; ret.
    std::vector<uint32_t> t = {0x00010050u, 0u, 0x0100086Au};
    uint32_t regMask[32] = {};
    for (const Element& e : echoed)
        regMask[e.reg] |= e.mask;
    for (uint32_t reg = 0; reg < 32; ++reg)
        if (regMask[reg]) {
            t.push_back(0x0300005Fu);
            t.push_back(0x00101002u | (regMask[reg] << 4));
            t.push_back(reg);
        }
    for (const Element& o : out) {
        t.push_back(0x03000065u);
        t.push_back(0x00102002u | (static_cast<uint32_t>(o.mask) << 4));
        t.push_back(o.reg);
    }
    for (size_t k = 0; k < echoed.size(); ++k) {
        t.push_back(0x05000036u);
        t.push_back(0x00102002u | (static_cast<uint32_t>(echoed[k].mask) << 4));
        t.push_back(static_cast<uint32_t>(k));
        t.push_back(0x00101E46u);
        t.push_back(echoed[k].reg);
    }
    t.push_back(0x0100003Eu);
    t[1] = static_cast<uint32_t>(t.size());
    Chunk isgn = {fourcc("ISGN"), write_signature(echoed)};
    Chunk osgn = {fourcc("OSGN"), write_signature(out)};
    Chunk shex = {fourcc("SHEX"), std::vector<uint8_t>(t.size() * 4)};
    std::memcpy(shex.data.data(), t.data(), t.size() * 4);
    r.bytecode = write_chunks({isgn, osgn, shex});
    return r;
}

ScreenMark add_screen_mark(const uint8_t* data, size_t size, const ScreenMarkOptions& options) {
    constexpr uint32_t kOpAdd = 0, kOpEndIf = 21, kOpIf = 31, kOpIEq = 32, kOpOr = 60, kSampler = 6, kDimTexture2D = 3,
                       kReturnTypeFloat = 5;
    ScreenMark r;
    std::fill(std::begin(r.samplers), std::end(r.samplers), uint8_t{0xff});
    std::vector<Chunk> chunks;
    if (!read_chunks(data, size, chunks)) {
        r.error = "not a DXBC container";
        return r;
    }
    Chunk* program = nullptr;
    for (Chunk& c : chunks)
        if (c.fourcc == fourcc("SHDR") || c.fourcc == fourcc("SHEX")) program = &c;
    if (!program || program->data.size() < 8) {
        r.error = "no SHDR/SHEX";
        return r;
    }
    const auto* tokens = reinterpret_cast<const uint32_t*>(program->data.data());
    const uint32_t version = tokens[0], length = tokens[1];
    if ((version >> 16) != 0) {
        r.error = "not a pixel shader";
        return r;
    }
    if (((version >> 4) & 0xf) > 5 || (((version >> 4) & 0xf) == 5 && (version & 0xf) > 0)) {
        r.error = "shader model 5.1 or later";  // (its resources carry ranges)
        return r;
    }
    if (size_t{length} * 4 > program->data.size() || length < 2) {
        r.error = "program length";
        return r;
    }
    // First pass: the declarations' ends, the 2D textures, the slot's load, the samples of a 2D texture.
    struct Site {
        size_t at;
        uint32_t op, reg;
        std::vector<Op> ops;
    };
    std::vector<Site> sites;
    uint32_t temps = 0, texture2d[4] = {};
    size_t tempsAt = 0, lastResourceDcl = 0, globalFlagsEnd = 2, firstInstruction = 0, slotAt = 0;
    int slotWrites = 0;
    std::vector<Op> ops;
    for (size_t i = 2; i < length;) {
        const uint32_t n = length_of(tokens + i, length - i);
        if (n == 0 || i + n > length) {
            r.error = "instruction walk";
            return r;
        }
        const uint32_t op = opcode_of(tokens[i]);
        if (!firstInstruction && !is_declaration(op)) firstInstruction = i;
        if (op == kOpDclTemps) {
            if (n < 2) {
                r.error = "malformed declaration";
                return r;
            }
            temps = tokens[i + 1];
            tempsAt = i;
        } else if (op == kOpDclGlobalFlags) {
            globalFlagsEnd = i + n;
        } else if (op == kOpDclResource || op == kOpDclConstantBuffer || op == 90 /* dcl_sampler */ ||
                   (op >= 143 && op <= 162)) {
            if ((op == kOpDclResource || op == 161 || op == 162) && n >= 3 &&
                (tokens[i + 2] == options.maskResource || tokens[i + 2] == options.selectorResource)) {
                r.error = "the mask's or the selector's resource is declared already";
                return r;
            }
            if (op == kOpDclResource && n >= 3 && ((tokens[i] >> 11) & 0x1f) == kDimTexture2D && tokens[i + 2] < 128)
                texture2d[tokens[i + 2] / 32] |= 1u << (tokens[i + 2] % 32);
            lastResourceDcl = i + n;
        } else if (op == kOpDclIndexRange) {
            Operand o;
            if (n >= 2 && read_operand(tokens + i + 1, n - 1, o) && o.type == kResource) {
                r.error = "a resource index range";
                return r;
            }
        } else if (!is_declaration(op) && operands_of(tokens + i, n, ops) && !ops.empty()) {
            const bool writes = ops[0].o.type == kOutput && ops[0].o.index0Immediate &&
                                ops[0].o.index0 == options.slotReg && op != kOpRet && op != kOpRetc;
            if (writes) {
                ++slotWrites;
                if (op == kOpLd && mask_of(ops[0]) == 0x1 && !slotAt) slotAt = i;
            }
            const bool sampleKind = op == kOpSample || op == kOpSampleB || op == kOpSampleL || op == kOpSampleD ||
                                    op == kOpSampleC || op == kOpSampleCLz || op == 109 || (op >= 126 && op <= 128);
            if (sampleKind && ops.size() >= 3 && ops[2].o.type == kResource && ops[2].o.index0Immediate &&
                ops[2].o.index0 < 128 && (texture2d[ops[2].o.index0 / 32] >> (ops[2].o.index0 % 32) & 1)) {
                const bool site =
                    (op == kOpSample && ops.size() == 4) || ((op == kOpSampleB || op == kOpSampleL) && ops.size() == 5);
                if (site && ops[3].o.type == kSampler && ops[3].o.index0Immediate && ops[2].o.index0 < 32 &&
                    n + 24 <= kMaxInstructionLength)
                    sites.push_back({i, op, ops[2].o.index0, ops});
                else
                    ++r.leftAlone;
            }
        }
        i += n;
    }
    if (!firstInstruction) {
        r.error = "no instructions";
        return r;
    }
    if (!slotAt || slotWrites != 1) {
        r.error = slotAt ? "the slot output is written more than once" : "no slot output (not a slot twin)";
        return r;
    }
    if (sites.empty()) {
        r.error = "no sample of a Texture2D";
        return r;
    }
    if (sites.front().at < slotAt) {
        r.error = "a sample before the slot's load";
        return r;
    }
    const uint32_t tempW = temps, tempM = temps + 1;  // W: the slot word (x), the selector (y); M: the mask's look
    const uint32_t threshold = std::bit_cast<uint32_t>(options.threshold),
                   lodBias = std::bit_cast<uint32_t>(options.lodBias);
    const auto scalar = [](std::vector<uint32_t>& out, uint32_t value) {
        out.push_back(operand(1, 0, 0, kImm32, 0));
        out.push_back(value);
    };
    const auto select = [](std::vector<uint32_t>& out, uint32_t reg, uint32_t component) {
        out.push_back(operand(2, 2, component, kTemp, 1));
        out.push_back(reg);
    };
    const std::vector<uint32_t> declarations = {
        instruction(kOpDclResource, 4) | (kDimTexture2D << 11),
        operand(0, 0, 0, kResource, 1),
        options.maskResource,
        kReturnTypeFloat | (kReturnTypeFloat << 4) | (kReturnTypeFloat << 8) | (kReturnTypeFloat << 12),
        instruction(kOpDclResource, 4) | (kResourceDimensionBuffer << 11),
        operand(0, 0, 0, kResource, 1),
        options.selectorResource,
        kReturnTypeUint | (kReturnTypeUint << 4) | (kReturnTypeUint << 8) | (kReturnTypeUint << 12)};
    // After the slot's load (now into W.x): ld W.y, l(0, 0, 0, 0), t<selector>.xxxx
    const std::vector<uint32_t> selector = {instruction(kOpLd, 10),
                                            operand(2, 0, 0x2, kTemp, 1),
                                            tempW,
                                            operand(2, 0, 0, kImm32, 0),
                                            0u,
                                            0u,
                                            0u,
                                            0u,
                                            operand(2, 1, swizzle(0, 0, 0, 0), kResource, 1),
                                            options.selectorResource};
    std::vector<uint32_t> write;  // before each ret: mov o<slot>.x, W.x
    write.push_back(instruction(kOpMov, 5));
    dst(write, kOutput, options.slotReg, 0x1);
    src_temp(write, tempW, swizzle(0, 0, 0, 0));
    // A site: if (W.y == reg) { M.x = the mask at the sample's coordinates and sampler, lodBias mips coarser;
    // W.x |= M.x > threshold ? markBit : 0 }.
    const auto site_code = [&](const Site& s) {
        std::vector<uint32_t> c;
        c.push_back(instruction(kOpIEq, 7));
        dst(c, kTemp, tempM, 0x1);
        select(c, tempW, 1);
        scalar(c, s.reg);
        c.push_back(instruction(kOpIf, 3) | (1u << 18));  // if_nz
        select(c, tempM, 0);
        // The game's texel offset (aoffimmi: its sample-controls extended token) counts in texels of the mip it samples:
        // carried to a look at that same mip (no lodBias there), it lands on the same texel.
        uint32_t controls = 0;
        for (size_t e = 1; e < s.ops[0].at; ++e)  // (the extended tokens between the opcode and its operands)
            if ((tokens[s.at + e] & 0x3f) == 1 /* sample controls */) controls = tokens[s.at + e] & ~(1u << 31);
        const uint32_t siteBias = controls ? 0u : lodBias;
        if (s.op != kOpSample) {  // M.x = its bias or LOD + siteBias
            const Op& b = s.ops[4];
            std::vector<uint32_t> add = {0};
            dst(add, kTemp, tempM, 0x1);
            add.insert(add.end(), tokens + s.at + b.at, tokens + s.at + b.at + b.len);
            scalar(add, siteBias);
            add[0] = instruction(kOpAdd, static_cast<uint32_t>(add.size()));
            c.insert(c.end(), add.begin(), add.end());
        }
        std::vector<uint32_t> look = {0};
        if (controls) look.push_back(controls);
        dst(look, kTemp, tempM, 0x1);
        const Op& coord = s.ops[1];
        const Op& sampler = s.ops[3];
        look.insert(look.end(), tokens + s.at + coord.at, tokens + s.at + coord.at + coord.len);
        look.push_back(operand(2, 1, swizzle(0, 0, 0, 0), kResource, 1));
        look.push_back(options.maskResource);
        look.insert(look.end(), tokens + s.at + sampler.at, tokens + s.at + sampler.at + sampler.len);
        if (s.op == kOpSample)
            scalar(look, siteBias);
        else
            select(look, tempM, 0);
        look[0] = instruction(s.op == kOpSampleL ? kOpSampleL : kOpSampleB, static_cast<uint32_t>(look.size())) |
                  (controls ? 1u << 31 : 0u);
        c.insert(c.end(), look.begin(), look.end());
        c.push_back(instruction(kOpLt, 7));
        dst(c, kTemp, tempM, 0x1);
        scalar(c, threshold);
        select(c, tempM, 0);
        c.push_back(instruction(kOpAnd, 7));
        dst(c, kTemp, tempM, 0x1);
        select(c, tempM, 0);
        scalar(c, options.markBit);
        c.push_back(instruction(kOpOr, 7));
        dst(c, kTemp, tempW, 0x1);
        select(c, tempW, 0);
        select(c, tempM, 0);
        c.push_back(instruction(kOpEndIf, 1));
        return c;
    };
    const size_t resourceAt = lastResourceDcl ? lastResourceDcl : globalFlagsEnd;
    std::vector<uint32_t> out(tokens, tokens + 2);
    size_t next = 0;
    for (size_t i = 2; i < length;) {
        if (i == resourceAt) out.insert(out.end(), declarations.begin(), declarations.end());
        if (i == firstInstruction && !tempsAt) out.insert(out.end(), {instruction(kOpDclTemps, 2), 2u});
        const uint32_t n = length_of(tokens + i, length - i);
        const uint32_t op = opcode_of(tokens[i]);
        if (next < sites.size() && sites[next].at == i) {
            const std::vector<uint32_t> c = site_code(sites[next]);
            out.insert(out.end(), c.begin(), c.end());
            const Site& s = sites[next++];
            ++r.sites;
            for (size_t e = 1; e < s.ops[0].at; ++e) r.offsetSites += (tokens[s.at + e] & 0x3f) == 1 ? 1 : 0;
            r.registers |= 1u << s.reg;
            if (r.samplers[s.reg] == 0xff)
                r.samplers[s.reg] = static_cast<uint8_t>(std::min<uint32_t>(s.ops[3].o.index0, 0xfe));
        }
        if (op == kOpRet || op == kOpRetc) out.insert(out.end(), write.begin(), write.end());
        const size_t start = out.size();
        out.insert(out.end(), tokens + i, tokens + i + n);
        if (i == tempsAt) out[start + 1] = temps + 2;
        if (i == slotAt) {  // its destination: W.x instead of o<slot>.x
            operands_of(tokens + i, n, ops);
            out[start + ops[0].at] = operand(2, 0, 0x1, kTemp, 1);
            out[start + ops[0].at + 1] = tempW;
            out.insert(out.end(), selector.begin(), selector.end());
        }
        i += n;
    }
    if (resourceAt >= length) out.insert(out.end(), declarations.begin(), declarations.end());
    out[1] = static_cast<uint32_t>(out.size());
    program->data.assign(reinterpret_cast<const uint8_t*>(out.data()),
                         reinterpret_cast<const uint8_t*>(out.data()) + out.size() * 4);
    r.bytecode = write_chunks(chunks);
    return r;
}

}  // namespace simqvfr::dxbc
