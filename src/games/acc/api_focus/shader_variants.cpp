// ACC's API route: patched shader twins (glass trace, leaf edges, MVR pixel position).

#include "games/acc/api_focus/shader_variants.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <utility>
#include <cstdint>

#include "dev_build.h"
#include "engine/dxbc_patch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr.h"
#include "games/acc/api_focus/shader_diag.h"

namespace acc {

namespace api_focus_impl {

std::unordered_map<ID3D11PixelShader*, GlassTwin> glassTwins;  // by the game's shader (an empty twin: refused)

std::map<std::string, unsigned> glassRefusals;

unsigned glassTwinsMade = 0, glassLogged = 0;

unsigned long long glassDraws = 0;

bool glassTraceOn = true;  // Ctrl+Alt+O (development builds): off for the A/B

// A constant buffer's contents read back (a dump frame: the stall is fine), empty when it can't be.
std::vector<float> buffer_floats(ID3D11Buffer* b) {
    std::vector<float> out;
    if (!b)
        return out;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    D3D11_BUFFER_DESC sd = {d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> st;
    if (FAILED(device->CreateBuffer(&sd, nullptr, &st)))
        return out;
    context1->CopyResource(st.Get(), b);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return out;
    out.assign(static_cast<const float*>(m.pData), static_cast<const float*>(m.pData) + d.ByteWidth / 4);
    context1->Unmap(st.Get(), 0);
    return out;
}

void write_floats(const std::string& name, const std::vector<float>& v) {
    const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" + std::wstring(name.begin(), name.end()) + L".bin");
    if (FILE* f = open_write(path.c_str(), L"wb")) {
        std::fwrite(v.data(), 4, v.size(), f);
        std::fclose(f);
    }
}

ID3D11Texture2D* view_texture(ID3D11View* v, ComPtr<ID3D11Resource>& hold) {
    if (!v)
        return nullptr;
    v->GetResource(&hold);
    D3D11_RESOURCE_DIMENSION dim{};
    if (hold)
        hold->GetType(&dim);
    return dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D ? static_cast<ID3D11Texture2D*>(hold.Get()) : nullptr;
}

unsigned glassDumpsThisFrame = 0;

uint64_t glassDumpFrame = ~0ull;

const GlassTwin* glass_twin(ID3D11PixelShader* game, uint32_t paramsSlot) {
    if (!game)
        return nullptr;
    if (const auto it = glassTwins.find(game); it != glassTwins.end())
        return it->second.ps ? &it->second : nullptr;
    GlassTwin& t = glassTwins[game];
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(game); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++glassRefusals["its code not kept"];
        return nullptr;
    }
    simqvfr::dxbc::EyeTraceOptions o;
    o.paramsSlot = paramsSlot;
    const simqvfr::dxbc::EyeTrace r = simqvfr::dxbc::add_eye_trace(code.data(), code.size(), o);
    if (r.bytecode.empty()) {
        ++glassRefusals[r.error];
        return nullptr;
    }
    if (originalCreatePs)
        originalCreatePs(device.Get(), r.bytecode.data(), r.bytecode.size(), nullptr, reinterpret_cast<void**>(t.ps.GetAddressOf()));
    if (!t.ps) {
        ++glassRefusals["not created"];
        return nullptr;
    }
    t.cbs = r.cbs;
    t.resources = r.resources;
    ++glassTwinsMade;
    if (glassLogged++ < 6) {
        std::string m;
        for (const auto& [a, b] : r.cbs)
            m += " b" + std::to_string(a) + "->b" + std::to_string(b);
        for (const auto& [a, b] : r.resources)
            m += " t" + std::to_string(a) + "->t" + std::to_string(b);
        simqvfr::logf("acc api focus: the glass's reflection trace over the eye's image: a twin (%d instructions in its "
                      "block, %d operands moved:%s)", r.blockInstructions, r.operandsMoved, m.c_str());
    }
    return &t;
}

ID3D11PixelShader* eye_march_ps(ID3D11PixelShader* ps) {
    if (!ps)
        return nullptr;
    if (const auto it = eyeMarchPs.find(ps); it != eyeMarchPs.end())
        return it->second.Get();
    ComPtr<ID3D11PixelShader>& slot = eyeMarchPs[ps];
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(ps); k != shaderCode.end())
            code = k->second;
    }
    const simqvfr::dxbc::EyeMarch m = code.empty() ? simqvfr::dxbc::EyeMarch{} : simqvfr::dxbc::add_eye_march(code.data(), code.size());
    if (!m.bytecode.empty() && originalCreatePs)
        originalCreatePs(device.Get(), m.bytecode.data(), m.bytecode.size(), nullptr, reinterpret_cast<void**>(slot.GetAddressOf()));
    if (eyeMarchLogged++ < 4)
        simqvfr::logf("acc api focus: the deferred light's eye-march twin %s (%d march reads, %d bias reads%s%s)",
                      slot ? "made" : "NOT made", m.marchReads, m.biasReads, m.error.empty() ? "" : ": ",
                      code.empty() ? "its code not kept (made before the session)" : m.error.c_str());
    return slot.Get();
}

std::unordered_map<ID3D11PixelShader*, LeafTwin> leafTwins;

std::map<std::string, unsigned> leafRefusals;  // by reason

ComPtr<ID3D11Buffer> leafCbAll[2], leafCbRoom[2];  // by kind of draw

uint64_t leafCbFrame = ~0ull;

float leafBias[2] = {};

uint64_t leafBinds[2] = {};

unsigned leafLogged = 0, leafTwinsMade = 0, leafTwinsRefused = 0;

ID3D11PixelShader* leaf_twin(ID3D11PixelShader* ps, UINT* cbSlot) {
    if (!ps || (leafMipPercent[0] <= 0 && leafMipPercent[1] <= 0 && !simqvfr::kDevBuild))  // (dev builds make them at 0% too: dumped, not bound)
        return nullptr;
    if (late_twin_gated(ps))
        return nullptr;  // (acc_mvr_late_twins: as mvr_twin)
    if (const auto it = leafTwins.find(ps); it != leafTwins.end()) {
        if (cbSlot)
            *cbSlot = it->second.slot;
        return it->second.ps.Get();
    }
    LeafTwin& made = leafTwins[ps];
    ComPtr<ID3D11PixelShader>& slot = made.ps;
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(ps); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++leafRefusals["its code not kept"];
        ++leafTwinsRefused;
        return nullptr;
    }
    simqvfr::dxbc::FocusMipBiasOptions o;
    o.discardOnly = true;
    simqvfr::dxbc::FocusMipBias b;
    for (UINT cb = 13; cb >= 8; --cb) {  // UE's masked materials can take b13: the highest free slot of the batch's 14
        o.cbSlot = cb;
        b = simqvfr::dxbc::add_focus_mip_bias(code.data(), code.size(), o);
        made.slot = cb;
        if (b.error != "the bias's constant buffer slot is in use")
            break;
    }
    if (b.bytecode.empty()) {
        const unsigned n = ++leafRefusals[b.error];
        // (a refusal other than "nothing to bias": the shader kept for the offline look, a few of each)
        if constexpr (simqvfr::kDevBuild)
            if (n <= 3 && b.error != "no samples feed a discard" && b.error != "no plain samples") {
                const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
                CreateDirectoryW(dir.c_str(), nullptr);
                wchar_t name[64];
                swprintf(name, 64, L"\\leaf-refused-%u.dxbc", leafTwinsRefused);
                if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                    fwrite(code.data(), 1, code.size(), f);
                    fclose(f);
                }
                simqvfr::logf("acc api focus: leaf edges: refused %u: %s", leafTwinsRefused, b.error.c_str());
            }
    }
    if (cbSlot)
        *cbSlot = made.slot;
    if constexpr (simqvfr::kDevBuild) {  // each twin's code before it is bound (local only): the offline look after a hang
        if (!b.bytecode.empty() && leafTwinsMade < 64) {
            const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
            CreateDirectoryW(dir.c_str(), nullptr);
            wchar_t name[64];
            for (int k = 0; k < 2; ++k) {
                swprintf(name, 64, k ? L"\\leaf-%u-twin.dxbc" : L"\\leaf-%u.dxbc", leafTwinsMade);
                const std::vector<uint8_t>& c = k ? b.bytecode : code;
                if (FILE* f = open_write((dir + name).c_str(), L"wb")) {
                    fwrite(c.data(), 1, c.size(), f);
                    fflush(f);
                    fclose(f);
                }
            }
        }
    }
    if (!b.bytecode.empty() && originalCreatePs)
        originalCreatePs(device.Get(), b.bytecode.data(), b.bytecode.size(), nullptr, reinterpret_cast<void**>(slot.GetAddressOf()));
    if (slot)
        made.code = b.bytecode;
    if (slot && leafTwinsMade < 64)
        simqvfr::logf("acc api focus: leaf edges: twin %u made (%d samples feed a discard, its bias in b%u)", leafTwinsMade,
                      b.samples, made.slot);
    ++(slot ? leafTwinsMade : leafTwinsRefused);
    return slot.Get();
}

// The bias for this frame, and the two rectangles' buffers: (x0, y0, x1, y1), (focus bias, eye bias, -, -).
void leaf_update(int roomX, int pairW, int h) {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (leafCbFrame == now)
        return;
    leafCbFrame = now;
    const double a = std::max(1.0, static_cast<double>(eyes[0].now.a));
    const double eyeW = cutW > 16 && (cutScale < 0.999 || roomScale > 1.001) ? cutW : eyes[0].eyeSize[0];
    const double density = eyeW > 0 ? a * focusW / eyeW : 1;  // focus pixels per eye pixel
    for (int k = 0; k < 2; ++k) {
        leafBias[k] = static_cast<float>(leafMipPercent[k] / 100.0 * std::log2(std::max(1.0, density)));
        // 256 bytes: bound by range in the batched redraws (PSSetConstantBuffers1 takes 16-constant multiples only)
        const float all[64] = {-1e9f, -1e9f, 1e9f, 1e9f, leafBias[k], 0, 0, 0};
        const float room[64] = {static_cast<float>(roomX), 0, static_cast<float>(roomX + pairW), static_cast<float>(h),
                                leafBias[k], 0, 0, 0};
        const D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (!leafCbAll[k])
            device->CreateBuffer(&bd, nullptr, &leafCbAll[k]);
        if (!leafCbRoom[k])
            device->CreateBuffer(&bd, nullptr, &leafCbRoom[k]);
        if (leafCbAll[k])
            context1->UpdateSubresource(leafCbAll[k].Get(), 0, nullptr, all, 0, 0);
        if (leafCbRoom[k])
            context1->UpdateSubresource(leafCbRoom[k].Get(), 0, nullptr, room, 0, 0);
    }
    if (leafLogged++ == 0 || (leafLogged % 5400) == 0) {
        std::string why;
        for (const auto& [reason, n] : leafRefusals)
            why += (why.empty() ? "" : ", ") + std::to_string(n) + " " + reason;
        simqvfr::logf("acc api focus: leaf edges: the opacity masks' mip bias, foliage %.2f (%d%%), the rest %.2f (%d%%) of "
                      "log2 %.2f focus pixels per eye pixel; draws so far: foliage %llu, the rest %llu; %u shader twins "
                      "made, %u refused (%s)",
                      leafBias[0], leafMipPercent[0], leafBias[1], leafMipPercent[1], density,
                      static_cast<unsigned long long>(leafBinds[0]), static_cast<unsigned long long>(leafBinds[1]),
                      leafTwinsMade, leafTwinsRefused, why.c_str());
    }
}

bool leaf_bind(ID3D11PixelShader* game, int cls, UINT& slot, ComPtr<ID3D11Buffer>& gameCb) {
    ID3D11PixelShader* lt = leaf_twin(game, &slot);
    if (!lt || leafMipPercent[cls] <= 0)
        return false;
    leaf_update(mvr_room_x(), pair_width(), focusH);
    if (!leafCbAll[cls])
        return false;
    ++leafBinds[cls];
    context1->PSGetConstantBuffers(slot, 1, gameCb.ReleaseAndGetAddressOf());
    context1->PSSetShader(lt, nullptr, 0);
    ID3D11Buffer* cb = leafCbAll[cls].Get();
    context1->PSSetConstantBuffers(slot, 1, &cb);
    return true;
}

// ---- MVR's focus pixels at the eye's screen position (dxbc::add_pixel_position_remap) ----
// 2026-11-26 dumps 4345/5148: ACC's ground (grass, sand, the track) works out its world position from SV_Position with
// the bound View's SvPositionToTranslatedWorld. In MVR's draws that View is the eye's, so the focus views' pixels (in the
// room) landed at the wrong world points: the ground's normals and layers from elsewhere, the light on the sand and the
// grass shifting as the car moved (GBuffer 80-85% agreeing with MVR, 92-94% without). Each such pixel shader gets a
// twin whose SV_Position, inside a focus view's rectangle, is the eye's pixel at the same direction.
struct PosTwin {
    ComPtr<ID3D11PixelShader> ps;
    UINT slot = 12;
};

std::unordered_map<ID3D11PixelShader*, PosTwin> posTwins;  // by the shader it is made from (the game's or a leaf twin)

std::map<std::string, unsigned> posRefusals;

unsigned posTwinsMade = 0, posLogged = 0;

bool posRemapOn = true;  // Ctrl+Alt+P (development builds): off for the A/B

ComPtr<ID3D11Buffer> posCb;

uint64_t posCbFrame = ~0ull;

ID3D11PixelShader* pos_twin(ID3D11PixelShader* base, const std::vector<uint8_t>* baseCode, UINT* cbSlot) {
    if (!base)
        return nullptr;
    if (late_twin_gated(base))
        return nullptr;  // (acc_mvr_late_twins: as mvr_twin)
    if (const auto it = posTwins.find(base); it != posTwins.end()) {
        if (cbSlot)
            *cbSlot = it->second.slot;
        return it->second.ps.Get();
    }
    PosTwin& made = posTwins[base];
    std::vector<uint8_t> code;
    if (baseCode) {
        code = *baseCode;
    } else {
        std::lock_guard guard(shaderMutex);
        if (const auto k = shaderCode.find(base); k != shaderCode.end())
            code = k->second;
    }
    if (code.empty()) {
        ++posRefusals["its code not kept"];
        return nullptr;
    }
    simqvfr::dxbc::PixelPositionRemap r;
    for (UINT cb = 12; cb >= 8; --cb) {
        simqvfr::dxbc::PixelPositionRemapOptions o;
        o.cbSlot = cb;
        r = simqvfr::dxbc::add_pixel_position_remap(code.data(), code.size(), o);
        made.slot = cb;
        if (r.error != "the remap's constant buffer slot is in use")
            break;
    }
    if (r.bytecode.empty()) {
        ++posRefusals[r.error];
        return nullptr;
    }
    if (originalCreatePs)
        originalCreatePs(device.Get(), r.bytecode.data(), r.bytecode.size(), nullptr, reinterpret_cast<void**>(made.ps.GetAddressOf()));
    if (made.ps)
        ++posTwinsMade;
    if (cbSlot)
        *cbSlot = made.slot;
    return made.ps.Get();
}

// The two focus views' rectangles in the room and each one's map onto its eye's drawn pixels (drawn_eye: the cut's
// corner), from its clip remap: eye NDC = (focus NDC - b) / a, y likewise with c, d.
bool pos_cb_update() {
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (posCbFrame == now && posCb)
        return true;
    if (!eyes[0].valid || !eyes[1].valid || !focusW || !focusH)
        return false;
    float v[16] = {};
    for (int e = 0; e < 2; ++e) {
        const simqvfr::ClipRemap& r = eyes[e].now;
        if (!(r.a > 0) || !(r.c > 0))
            return false;
        float dmin[2], dsize[2];
        drawn_eye(e, dmin, dsize);
        const double x0 = mvr_room_x() + (e == 0 ? 0 : focusW + kGap), fw = focusW, fh = focusH;
        const double sx = dsize[0] / (r.a * fw), sy = dsize[1] / (r.c * fh);
        const double ox = dmin[0] + dsize[0] / 2.0 - dsize[0] / (2.0 * r.a) * (1 + r.b) - sx * x0;
        const double oy = dmin[1] + dsize[1] / 2.0 - dsize[1] / (2.0 * r.c) * (1 - r.d);
        float* q = v + 8 * e;
        q[0] = static_cast<float>(x0);
        q[1] = 0;
        q[2] = static_cast<float>(x0 + fw);
        q[3] = static_cast<float>(fh);
        q[4] = static_cast<float>(sx);
        q[5] = static_cast<float>(sy);
        q[6] = static_cast<float>(ox);
        q[7] = static_cast<float>(oy);
    }
    if (!posCb) {
        const D3D11_BUFFER_DESC d = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &posCb)))
            return false;
    }
    context1->UpdateSubresource(posCb.Get(), 0, nullptr, v, 0, 0);
    posCbFrame = now;
    if (posLogged++ == 0 || posLogged % 5400 == 0) {
        std::string why;
        for (const auto& [reason, n] : posRefusals)
            why += (why.empty() ? "" : ", ") + std::to_string(n) + " " + reason;
        simqvfr::logf("acc api focus: MVR's focus pixels at the eye's screen position: left x*%.4f%+.1f y*%.4f%+.1f, right "
                      "x*%.4f%+.1f y*%.4f%+.1f; %u shader twins made (refused: %s)", v[4], v[6], v[5], v[7], v[12], v[14],
                      v[13], v[15], posTwinsMade, why.empty() ? "none" : why.c_str());
    }
    return true;
}

struct MvrCensus {
    std::unordered_map<void*, bool> shaders;  // seen: code kept or not
    uint64_t draws[4] = {}, drawsKnown[4] = {};
    unsigned written = 0;
} mvrCensus;

const char* const kMvrKind[4] = {"prepass", "base pass", "velocity", "translucency"};

void mvr_census_draw(ID3D11DeviceContext* context, int kind) {
    ComPtr<ID3D11VertexShader> vs;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (!vs)
        return;
    auto it = mvrCensus.shaders.find(vs.Get());
    if (it == mvrCensus.shaders.end()) {
        std::vector<uint8_t> code;
        {
            std::lock_guard guard(shaderMutex);
            if (const auto k = shaderCode.find(vs.Get()); k != shaderCode.end())
                code = k->second;
        }
        it = mvrCensus.shaders.emplace(vs.Get(), !code.empty()).first;
        if (!code.empty() && mvrCensus.written < 4000) {
            const uint64_t h = hash_words(code.data(), static_cast<unsigned>(code.size() & ~3u), 0x4d5652ull);
            wchar_t name[64];
            swprintf(name, 64, L"acc-vs-%016llx.dxbc", static_cast<unsigned long long>(h));
            const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\shaders";
            CreateDirectoryW(dir.c_str(), nullptr);
            if (FILE* f = open_write((dir + L"\\" + name).c_str(), L"wb")) {
                fwrite(code.data(), 1, code.size(), f);
                fclose(f);
                ++mvrCensus.written;
            }
        }
    }
    ++mvrCensus.draws[kind];
    if (it->second)
        ++mvrCensus.drawsKnown[kind];
}

void mvr_census_log() {
    if (mvrCensus.shaders.empty())
        return;
    size_t known = 0;
    for (const auto& [k, v] : mvrCensus.shaders)
        known += v ? 1 : 0;
    std::string t;
    char one[96];
    for (int k = 0; k < 4; ++k) {
        std::snprintf(one, sizeof(one), "%s%s %llu of %llu", k ? ", " : "", kMvrKind[k],
                      static_cast<unsigned long long>(mvrCensus.drawsKnown[k]), static_cast<unsigned long long>(mvrCensus.draws[k]));
        t += one;
    }
    simqvfr::logf("acc api focus: MVR census: %zu vertex shaders in ACC's two-eye scene draws, %zu with their code kept (made "
                  "after the session; %u written to logs\\shaders); draws with a known shader: %s", mvrCensus.shaders.size(),
                  known, mvrCensus.written, t.c_str());
}

// The bound vertex and pixel shaders' disassembly into logs\<name>-vs.txt and -ps.txt, once per name.
void dump_bound_shaders(ID3D11DeviceContext* context, const wchar_t* name) {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    context->VSGetShader(&vs, nullptr, nullptr);
    context->PSGetShader(&ps, nullptr, nullptr);
    const std::pair<void*, const wchar_t*> stages[2] = {{vs.Get(), L"-vs.txt"}, {ps.Get(), L"-ps.txt"}};
    for (const auto& [shader, suffix] : stages) {
        std::vector<uint8_t> code;
        {
            std::lock_guard guard(shaderMutex);
            if (const auto it = shaderCode.find(shader); it != shaderCode.end())
                code = it->second;
        }
        const std::filesystem::path path = std::filesystem::path(simqvfr::log_directory()) / (std::wstring(name) + suffix);
        ComPtr<ID3DBlob> text;
        if (code.empty() || FAILED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text)) || !text) {
            simqvfr::logf("acc api focus: %ls%ls: no disassembly (%s)", name, suffix,
                          code.empty() ? "the shader was made before the session, or keeping is off" : "D3DDisassemble failed");
            continue;
        }
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
            std::fwrite(text->GetBufferPointer(), 1, text->GetBufferSize() ? text->GetBufferSize() - 1 : 0, f);
            std::fclose(f);
            simqvfr::logf("acc api focus: %ls (%zu bytes of code)", path.c_str(), code.size());
        }
    }
}

bool toneShadersDumped = false;

}  // namespace api_focus_impl

}  // namespace acc
