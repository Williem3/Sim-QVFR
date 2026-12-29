// The D3D12 paced engine's optical flow (layer/framegen_paced_d3d12/flow.h) without a headset runtime:
//   flow_cs      a made-up field of the unit's vectors through flow_cs, and the tone and turned passes, on WARP: D3D12
//                (our queue, the fake unit on a copy queue of its own) against D3D11 (the shared shader on its own);
//                control: flow_cs's sizes wrong.
//   refuse_*     a fake library that refuses, or fails at each step: the flow off with one line naming the step, no
//                picture waits for it, our queue never held up; control: a library that works.
//   late_off     a fake that never signals: drawn without it, off after 100 ms, our queue never held up; control: the
//                100 ms check removed (the Wait queued at once), which holds our queue up.
//   card_moved   local only, SIM_QVFR_NVOF_CARD=1: NVIDIA's unit on the system's card, an image moved by a known amount;
//                control: flow_cs's sizes wrong.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "layer/framegen_paced/warp.h"
#include "layer/framegen_paced/warp_shader.h"
#include "layer/framegen_paced_d3d12/flow.h"
#include "log.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace w11 = simqvfr::layer::framegen_paced::warp;
namespace w12 = simqvfr::layer::framegen_paced_d3d12::warp12;
namespace f12 = simqvfr::layer::framegen_paced_d3d12::flow12;

constexpr const char* kName = "framegen_paced_d3d12_flow";
constexpr float kTan[4] = {-1.3448f, 1.1249f, 1.0307f, -1.0307f};
constexpr DXGI_FORMAT kColour = DXGI_FORMAT_R32G32B32A32_FLOAT;
constexpr float kMapLimitPx = 1.0f / 1024;
constexpr int kToneLimit = 1;  // of 255

ComPtr<ID3D11Device> d11;
ComPtr<ID3D11DeviceContext> c11;
ComPtr<ID3D12Device> d12;
ComPtr<ID3D12CommandQueue> q12;
ComPtr<ID3D12Fence> fence12;
ComPtr<ID3D12CommandAllocator> a12;
ComPtr<ID3D12GraphicsCommandList> l12;
uint64_t fenceValue = 0;
HANDLE fenceEvent = nullptr;

// ---------------------------------------------------------------- D3D12 helpers

int debug_errors() {
    ComPtr<ID3D12InfoQueue> q;
    if (!d12 || FAILED(d12.As(&q))) return 0;
    int errors = 0;
    const UINT64 count = q->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T size = 0;
        q->GetMessage(i, nullptr, &size);
        std::vector<char> b(size);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
        if (SUCCEEDED(q->GetMessage(i, m, &size)) &&
            (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
            if (errors < 3) std::printf("     debug layer: %s\n", m->pDescription);
            ++errors;
        }
    }
    q->ClearStoredMessages();
    return errors;
}

bool open12(IDXGIAdapter* adapter) {
    q12.Reset(), fence12.Reset(), a12.Reset(), l12.Reset(), d12.Reset();
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)))) return false;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12));
    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence12));
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a12));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a12.Get(), nullptr, IID_PPV_ARGS(&l12));
    if (!q12 || !fence12 || !l12) return false;
    l12->Close();
    fenceValue = 0;
    return true;
}

// A wait that timed out leaves its event registered: a later one resets it and checks the value, not the wake-up.
bool wait12(uint64_t value, DWORD ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    while (fence12->GetCompletedValue() < value) {
        const ULONGLONG now = GetTickCount64();
        if (now >= until) return false;
        ResetEvent(fenceEvent);
        fence12->SetEventOnCompletion(value, fenceEvent);
        if (fence12->GetCompletedValue() >= value) break;
        WaitForSingleObject(fenceEvent, (DWORD)(until - now));
    }
    return true;
}

// Records with `f`, sends on our queue, waits up to `ms`: false if it isn't done by then (`value` what it was sent with).
bool submit(const std::function<void(ID3D12GraphicsCommandList*)>& f, uint64_t& value, DWORD ms = 10000) {
    a12->Reset();
    l12->Reset(a12.Get(), nullptr);
    f(l12.Get());
    l12->Close();
    ID3D12CommandList* lists[1] = {l12.Get()};
    q12->ExecuteCommandLists(1, lists);
    q12->Signal(fence12.Get(), value = ++fenceValue);
    return wait12(value, ms);
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

ComPtr<ID3D12Resource> buffer12(ID3D12Device* d, D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{type};
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = std::max<uint64_t>(bytes, 256);
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, state, nullptr, IID_PPV_ARGS(&r));
    return r;
}

// An upload buffer holding `bytes` (rows tight, `texelBytes` a texel) as `texture`'s footprint.
ComPtr<ID3D12Resource> upload_of(ID3D12Device* d, ID3D12Resource* texture, const std::vector<uint8_t>& bytes,
                                 UINT texelBytes, D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    d->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    ComPtr<ID3D12Resource> up = buffer12(d, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* p = nullptr;
    up->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(p + fp.Offset + (size_t)y * fp.Footprint.RowPitch,
                    bytes.data() + (size_t)y * desc.Width * texelBytes, (size_t)desc.Width * texelBytes);
    up->Unmap(0, nullptr);
    return up;
}

ComPtr<ID3D12Resource> tex12(UINT w, UINT h, DXGI_FORMAT f, const std::vector<uint8_t>& bytes, UINT texelBytes,
                             D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&r))))
        return nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    const ComPtr<ID3D12Resource> up = upload_of(d12.Get(), r.Get(), bytes, texelBytes, fp);
    uint64_t v = 0;
    submit(
        [&](ID3D12GraphicsCommandList* l) {
            D3D12_TEXTURE_COPY_LOCATION dst{r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = fp;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            const D3D12_RESOURCE_BARRIER b = transition(r.Get(), D3D12_RESOURCE_STATE_COPY_DEST, state);
            l->ResourceBarrier(1, &b);
        },
        v);
    return r;
}

std::vector<uint8_t> read12(ID3D12Resource* r, D3D12_RESOURCE_STATES state, UINT texelBytes) {
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    d12->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    const ComPtr<ID3D12Resource> back =
        buffer12(d12.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    uint64_t v = 0;
    submit(
        [&](ID3D12GraphicsCommandList* l) {
            D3D12_RESOURCE_BARRIER b = transition(r, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            l->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                src{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            dst.PlacedFootprint = fp;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
        },
        v);
    std::vector<uint8_t> out((size_t)d.Width * d.Height * texelBytes);
    uint8_t* p = nullptr;
    back->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(out.data() + (size_t)y * d.Width * texelBytes, p + (size_t)y * fp.Footprint.RowPitch,
                    (size_t)d.Width * texelBytes);
    back->Unmap(0, nullptr);
    return out;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? INFINITY : std::ldexp((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}
// A R16G16_FLOAT map's texels.
std::vector<w11::Vec2> vec2_of(const std::vector<uint8_t>& bytes) {
    std::vector<w11::Vec2> v(bytes.size() / 4);
    for (size_t i = 0; i < v.size(); ++i) {
        uint16_t x, y;
        std::memcpy(&x, &bytes[i * 4], 2);
        std::memcpy(&y, &bytes[i * 4 + 2], 2);
        v[i] = {half_to_float(x), half_to_float(y)};
    }
    return v;
}

// ---------------------------------------------------------------- the fake unit

// NVIDIA's unit as a test sees it: a copy queue of its own that waits for the fences it is given, writes the vectors
// the test made up into the output, and sets the run's fence (or, `never`, doesn't). `fail`: the step that refuses.
enum class Fail {
    None,
    Load,
    Create,
    Formats,
    FormatsMissing,
    Caps,
    NoGrid4,
    Size,
    Init,
    Register,
    RegisterLate,
    Execute,
    Never
};
const char* fail_name(Fail f) {
    constexpr const char* kNames[] = {"none", "load", "create",   "formats",       "formats_missing", "caps", "grid_4",
                                      "size", "init", "register", "register_late", "execute",         "never"};
    return kNames[(int)f];
}

class Fake final : public f12::Library {
  public:
    explicit Fake(Fail fail, std::vector<int16_t> vectors = {}) : fail_(fail), vectors_(std::move(vectors)) {}
    const char* name() const override { return "the test's fake unit"; }
    int load(uint32_t& offered, uint32_t& built) override {
        offered = built = (5 << 4) | 0;
        return fail_ == Fail::Load ? f12::kNoLibrary : f12::kOk;
    }
    int create(ID3D12Device* device, void*& session) override {
        if (fail_ == Fail::Create) return f12::kNotAvailable;
        device_ = device;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator_))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator_.Get(), nullptr,
                                             IID_PPV_ARGS(&list_))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&own_))))
            return f12::kGeneric;
        list_->Close();
        session = this;
        ++sessions;
        ++creates;
        return f12::kOk;
    }
    int formats(void*, f12::Usage usage, std::vector<DXGI_FORMAT>& out) override {
        if (fail_ == Fail::Formats) return f12::kGeneric;
        out.clear();
        if (fail_ == Fail::FormatsMissing) return f12::kOk;
        if (usage == f12::Usage::Input)
            out = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8_UNORM};
        else
            out = {DXGI_FORMAT_R16G16_SINT};
        return f12::kOk;
    }
    int caps(void*, f12::Cap cap, std::vector<uint32_t>& out) override {
        if (fail_ == Fail::Caps) return f12::kGeneric;
        switch (cap) {
            case f12::Cap::OutputGridSizes:
                out = fail_ == Fail::NoGrid4 ? std::vector<uint32_t>{1, 2} : std::vector<uint32_t>{1, 2, 4};
                break;
            case f12::Cap::WidthMin:
            case f12::Cap::HeightMin:
                out = {32};
                break;
            case f12::Cap::WidthMax:
            case f12::Cap::HeightMax:
                out = {fail_ == Fail::Size ? 48u : 8192u};  // 48: under the 64 x 48 tone of refuse_run
                break;
        }
        return f12::kOk;
    }
    int init(void*, uint32_t, uint32_t) override { return fail_ == Fail::Init ? f12::kInvalidParam : f12::kOk; }
    int register_texture(void*, ID3D12Resource* t, f12::FencePoint, f12::FencePoint out, void*& handle) override {
        if (fail_ == Fail::Register) return f12::kInvalidParam;
        handle = t;
        ++registered;
        if (fail_ != Fail::RegisterLate && out.fence) queue_->Signal(out.fence, out.value);  // (the unit has it)
        return f12::kOk;
    }
    int unregister_texture(void*) override {
        --registered;
        return f12::kOk;
    }
    int execute(void*, void* input, void* reference, void* output, const f12::FencePoint* waits, uint32_t count,
                f12::FencePoint done) override {
        if (fail_ == Fail::Execute) return f12::kInvalidParam;
        if (!input || !reference || !output || !count) return f12::kInvalidPtr;
        auto* out = static_cast<ID3D12Resource*>(output);
        // The previous run's copy is done before its allocator is used again.
        if (own_->GetCompletedValue() < ownValue_) {
            const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            own_->SetEventOnCompletion(ownValue_, e);
            WaitForSingleObject(e, 5000);
            CloseHandle(e);
        }
        for (uint32_t i = 0; i < count; ++i) queue_->Wait(waits[i].fence, waits[i].value);
        const D3D12_RESOURCE_DESC d = out->GetDesc();
        std::vector<uint8_t> bytes((size_t)d.Width * d.Height * 4);
        for (size_t i = 0; i < bytes.size() / 2 && i < vectors_.size(); ++i)
            std::memcpy(&bytes[i * 2], &vectors_[i], 2);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        uploads_.push_back(upload_of(device_, out, bytes, 4, fp));
        allocator_->Reset();
        list_->Reset(allocator_.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION dst{out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{uploads_.back().Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = fp;
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);  // COMMON promoted to COPY_DEST, and back
        list_->Close();
        ID3D12CommandList* lists[1] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        queue_->Signal(own_.Get(), ++ownValue_);
        if (fail_ != Fail::Never) queue_->Signal(done.fence, done.value);
        ++runs;
        return f12::kOk;
    }
    int destroy(void*) override {
        --sessions;
        return f12::kOk;
    }
    std::string last_error(void*) override { return fail_ == Fail::None ? "" : "the fake refused"; }

    int sessions = 0, registered = 0, runs = 0, creates = 0;

  private:
    Fail fail_;
    std::vector<int16_t> vectors_;
    ID3D12Device* device_ = nullptr;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> own_;
    uint64_t ownValue_ = 0;
    std::vector<ComPtr<ID3D12Resource>> uploads_;
};

// ---------------------------------------------------------------- the scenes' inputs

w11::Pose look(float yaw, float pitch) {
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {{cy * sp, sy * cp, -sy * sp, cy * cp}, {0, 0, 0}};
}

// Soft blobs without a period, the top half shifted right by `moved` pixels (the D3D11 warp test's optical_flow).
std::vector<float> image(uint32_t w, uint32_t h, int moved) {
    auto at = [](int i, int j) {
        uint32_t n = (uint32_t)i * 374761393u + (uint32_t)j * 668265263u;
        n = (n ^ n >> 13) * 1274126177u;
        return 0.1f + 0.8f * (float)((n ^ n >> 16) & 255) / 255;
    };
    auto blob = [&](int x, int y) {
        const int i = x / 16, j = y / 16;
        const float u = (float)(x % 16) / 16, v = (float)(y % 16) / 16;
        return (at(i, j) * (1 - u) + at(i + 1, j) * u) * (1 - v) + (at(i, j + 1) * (1 - u) + at(i + 1, j + 1) * u) * v;
    };
    std::vector<float> px;
    for (int y = 0; y < (int)h; ++y)
        for (int x = 0; x < (int)w; ++x) {
            const float v = blob(y < (int)h / 2 ? x + 4096 - moved : x + 4096, y);
            px.insert(px.end(), {v, v, v, 1});
        }
    return px;
}
std::vector<uint8_t> bytes_of(const std::vector<float>& v) {
    std::vector<uint8_t> b(v.size() * 4);
    std::memcpy(b.data(), v.data(), b.size());
    return b;
}
// The unit's made-up vectors (1/32 pixel), with outliers for the median.
std::vector<int16_t> made_up(uint32_t cw, uint32_t ch) {
    std::vector<int16_t> v;
    for (uint32_t y = 0; y < ch; ++y)
        for (uint32_t x = 0; x < cw; ++x) {
            int16_t vx = (int16_t)(((x * 37 + y * 11) % 97) - 48), vy = (int16_t)(((x * 5 + y * 23) % 61) - 30);
            if ((x * 7 + y * 3) % 13 == 0) vx = (int16_t)(vx * 40), vy = (int16_t)(-vy * 40);  // outliers
            v.push_back(vx);
            v.push_back(vy);
        }
    return v;
}

w12::EyeSource eye_of(ID3D12Resource* colour, uint32_t w, uint32_t h, int64_t time, int64_t before,
                      const w11::Pose& pose, const w11::Pose& was) {
    w12::EyeSource s;
    s.colour = colour;
    s.colourState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s.w = w;
    s.h = h;
    std::memcpy(s.tan, kTan, sizeof(s.tan));
    s.pose = pose;
    s.before = was;
    s.time = time;
    s.beforeTime = before;
    return s;
}

// One game frame through the flow's steps 1 and 2 (record and sent) on our queue. False: our queue was held up.
// `sent` false: the list is told to the flow as not sent (sent(0)), as a presenter whose submit failed would.
bool take(f12::Flow& f, int eye, const w12::EyeSource& s, bool& asked, DWORD ms = 2000, bool sent = true) {
    uint64_t v = 0;
    const bool done = submit(
        [&](ID3D12GraphicsCommandList* l) {
            asked = f.record(l, eye, s, kColour);
            f.close_list(l);
        },
        v, ms);
    f.sent(fence12.Get(), sent ? v : 0);
    return done;
}
// Steps 3 to 5 for the eye's draw, tried for up to `ms`. `gated`: gate() said yes; `input`: record_map() handed one.
// False: our queue was held up (`heldMs` how long it was waited for).
bool draw(f12::Flow& f, int eye, const w12::EyeSource& s, int ms, bool& gated, bool& input, DWORD heldMs = 2000) {
    gated = input = false;
    for (int t = 0; t <= ms && !gated; t += 2) {
        gated = f.gate(q12.Get(), eye, s.time);
        if (!gated && t < ms) Sleep(2);
    }
    uint64_t v = 0;
    const bool done = submit(
        [&](ID3D12GraphicsCommandList* l) {
            if (gated) input = f.record_map(l, eye, s) != nullptr;
            f.close_list(l);
        },
        v, heldMs);
    f.sent(fence12.Get(), v);
    return done;
}

size_t logMark = 0;
void mark_log() {
    logMark = read_text(simqvfr::log_file()).size();
}
// The lines logged since the mark that hold `what`; `first` the first of them.
int lines_with(const char* what, std::string* first = nullptr) {
    const std::string log = read_text(simqvfr::log_file());
    int n = 0;
    size_t at = std::min(logMark, log.size());
    while ((at = log.find(what, at)) != std::string::npos) {
        const size_t from = log.rfind('\n', at), to = log.find('\n', at);
        if (first && !n) *first = log.substr(from == std::string::npos ? 0 : from + 1, to - (from + 1));
        ++n;
        at = to == std::string::npos ? log.size() : to;
    }
    return n;
}

// ---------------------------------------------------------------- the D3D11 reference

struct Ref {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> tone, turned;
    ComPtr<ID3D11ComputeShader> flow;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> samplers[2];
} ref;

bool make_ref() {
    auto compile = [](const char* entry, const char* profile, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errors;
        return SUCCEEDED(D3DCompile(w11::kShader, sizeof(w11::kShader) - 1, "ref", nullptr, nullptr, entry, profile,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors));
    };
    ComPtr<ID3DBlob> vs, tone, turned, flow;
    if (!compile("full_vs", "vs_5_0", vs) || !compile("tone_ps", "ps_5_0", tone) ||
        !compile("turned_ps", "ps_5_0", turned) || !compile("flow_cs", "cs_5_0", flow))
        return false;
    d11->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &ref.vs);
    d11->CreatePixelShader(tone->GetBufferPointer(), tone->GetBufferSize(), nullptr, &ref.tone);
    d11->CreatePixelShader(turned->GetBufferPointer(), turned->GetBufferSize(), nullptr, &ref.turned);
    d11->CreateComputeShader(flow->GetBufferPointer(), flow->GetBufferSize(), nullptr, &ref.flow);
    D3D11_BUFFER_DESC b{};
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    b.ByteWidth = sizeof(w12::WarpCb);
    d11->CreateBuffer(&b, nullptr, &ref.cb);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    d11->CreateSamplerState(&sd, &ref.samplers[0]);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    d11->CreateSamplerState(&sd, &ref.samplers[1]);
    return ref.vs && ref.tone && ref.turned && ref.flow && ref.cb;
}

ComPtr<ID3D11Texture2D> tex11(UINT w, UINT h, DXGI_FORMAT f, const void* data, UINT rowBytes, UINT bind) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA init{data, rowBytes, 0};
    ComPtr<ID3D11Texture2D> t;
    d11->CreateTexture2D(&d, data ? &init : nullptr, &t);
    return t;
}
std::vector<uint8_t> read11(ID3D11Texture2D* t, UINT texelBytes) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> s;
    d11->CreateTexture2D(&d, nullptr, &s);
    c11->CopyResource(s.Get(), t);
    std::vector<uint8_t> out((size_t)d.Width * d.Height * texelBytes);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c11->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(out.data() + (size_t)y * d.Width * texelBytes, (const uint8_t*)m.pData + (size_t)y * m.RowPitch,
                    (size_t)d.Width * texelBytes);
    c11->Unmap(s.Get(), 0);
    return out;
}
void bind_ref(const w12::WarpCb& k) {
    c11->UpdateSubresource(ref.cb.Get(), 0, nullptr, &k, 0, 0);
    ID3D11Buffer* cbs[2] = {ref.cb.Get(), ref.cb.Get()};
    ID3D11SamplerState* ss[2] = {ref.samplers[0].Get(), ref.samplers[1].Get()};
    c11->VSSetShader(ref.vs.Get(), nullptr, 0);
    c11->PSSetConstantBuffers(0, 2, cbs);
    c11->CSSetConstantBuffers(0, 2, cbs);
    c11->PSSetSamplers(0, 2, ss);
    c11->CSSetSamplers(0, 2, ss);
    c11->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}
// A half-size R8 map of `ps` reading `srv` at slot `slot`.
std::vector<uint8_t> ref_pass(ID3D11PixelShader* ps, UINT slot, ID3D11ShaderResourceView* srv, UINT w, UINT h,
                              const w12::WarpCb& k) {
    const ComPtr<ID3D11Texture2D> t = tex11(w, h, DXGI_FORMAT_R8_UNORM, nullptr, 0, D3D11_BIND_RENDER_TARGET);
    ComPtr<ID3D11RenderTargetView> rtv;
    d11->CreateRenderTargetView(t.Get(), nullptr, &rtv);
    bind_ref(k);
    const D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    c11->RSSetViewports(1, &vp);
    c11->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    c11->PSSetShaderResources(slot, 1, &srv);
    c11->PSSetShader(ps, nullptr, 0);
    c11->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c11->PSSetShaderResources(slot, 1, &none);
    c11->OMSetRenderTargets(0, nullptr, nullptr);
    return read11(t.Get(), 1);
}
ComPtr<ID3D11ShaderResourceView> colour_srv11(const std::vector<float>& px, UINT w, UINT h) {
    const ComPtr<ID3D11Texture2D> t = tex11(w, h, kColour, px.data(), w * 16, D3D11_BIND_SHADER_RESOURCE);
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = kColour;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;  // t0 is a Texture2DArray
    d.Texture2DArray = {0, 1, 0, 1};
    ComPtr<ID3D11ShaderResourceView> srv;
    d11->CreateShaderResourceView(t.Get(), &d, &srv);
    return srv;
}
ComPtr<ID3D11ShaderResourceView> srv11_of(const std::vector<uint8_t>& bytes, UINT w, UINT h, DXGI_FORMAT f,
                                          UINT texel) {
    const ComPtr<ID3D11Texture2D> t = tex11(w, h, f, bytes.data(), w * texel, D3D11_BIND_SHADER_RESOURCE);
    ComPtr<ID3D11ShaderResourceView> srv;
    d11->CreateShaderResourceView(t.Get(), nullptr, &srv);
    return srv;
}
std::vector<uint8_t> ref_flow(const std::vector<int16_t>& vectors, UINT cw, UINT ch, const w12::WarpCb& k) {
    std::vector<uint8_t> vb(vectors.size() * 2);
    std::memcpy(vb.data(), vectors.data(), vb.size());
    const ComPtr<ID3D11ShaderResourceView> in = srv11_of(vb, cw, ch, DXGI_FORMAT_R16G16_SINT, 4);
    const ComPtr<ID3D11Texture2D> out = tex11(cw, ch, f12::kMapFormat, nullptr, 0, D3D11_BIND_UNORDERED_ACCESS);
    ComPtr<ID3D11UnorderedAccessView> uav;
    d11->CreateUnorderedAccessView(out.Get(), nullptr, &uav);
    bind_ref(k);
    ID3D11ShaderResourceView* srv = in.Get();
    c11->CSSetShaderResources(10, 1, &srv);
    c11->CSSetUnorderedAccessViews(1, 1, uav.GetAddressOf(), nullptr);
    c11->CSSetShader(ref.flow.Get(), nullptr, 0);
    c11->Dispatch((cw + 7) / 8, (ch + 7) / 8, 1);
    ID3D11ShaderResourceView* noSrv = nullptr;
    ID3D11UnorderedAccessView* noUav = nullptr;
    c11->CSSetShaderResources(10, 1, &noSrv);
    c11->CSSetUnorderedAccessViews(1, 1, &noUav, nullptr);
    return read11(out.Get(), 4);
}

int byte_max(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 256;
    int most = 0;
    for (size_t i = 0; i < a.size(); ++i) most = std::max(most, std::abs((int)a[i] - (int)b[i]));
    return most;
}
float vec_max(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return INFINITY;
    const std::vector<w11::Vec2> x = vec2_of(a), y = vec2_of(b);
    float most = 0;
    for (size_t i = 0; i < x.size(); ++i)
        most = std::max({most, std::fabs(x[i].x - y[i].x), std::fabs(x[i].y - y[i].y)});
    return most;
}

// ---------------------------------------------------------------- flow_cs, tone and turned: D3D12 against D3D11

struct Seen12 {
    bool drawn = false;
    int tone = 256, turned = 256;
    float map = INFINITY;
    int debug = 0;
};

// Frames A then B (the head turned a little between them) through the whole flow with the fake unit, B's maps read
// back and compared with D3D11's.
Seen12 flow_cs_run(const f12::Faults& faults) {
    constexpr UINT w = 192, h = 144, hw = (w + 1) / 2, hh = (h + 1) / 2;
    const UINT cw = f12::cells(hw), ch = f12::cells(hh);
    const std::vector<int16_t> vectors = made_up(cw, ch);
    const std::vector<float> pxA = image(w, h, 0), pxB = image(w, h, 10);
    const ComPtr<ID3D12Resource> a = tex12(w, h, kColour, bytes_of(pxA), 16, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_RENDER_TARGET),
                                 b = tex12(w, h, kColour, bytes_of(pxB), 16, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_RENDER_TARGET);
    const w11::Pose was = look(0.00f, 0.00f), now = look(0.03f, -0.01f);
    const w12::EyeSource sa = eye_of(a.Get(), w, h, 1000, 0, was, was),
                         sb = eye_of(b.Get(), w, h, 2000, 1000, now, was);
    Seen12 seen;
    {
        f12::Flow f;
        auto fake = std::make_unique<Fake>(Fail::None, vectors);
        f.set_library(std::move(fake));
        f.set_wanted(true);
        f.set_faults(faults);
        bool askedA = false, askedB = false, gated = false, input = false;
        const bool ok = take(f, 0, sa, askedA) && take(f, 0, sb, askedB) && draw(f, 0, sb, 2000, gated, input);
        seen.drawn = ok && !askedA && askedB && gated && input;
        f12::MapView tone, turned, map;
        if (f.map_for_tests(f12::MapKind::Tone, 0, tone) && f.map_for_tests(f12::MapKind::Turned, 0, turned) &&
            f.map_for_tests(f12::MapKind::Map, 0, map)) {
            const w12::WarpCb kt = w12::warp_constants(sb, nullptr, true, false, w11::kFraction,
                                                       w11::head_of(sb.pose, sb.before), true, w, h);
            const w12::WarpCb kf = w12::warp_constants(sb, nullptr, true, true, w11::kFraction,
                                                       w11::head_of(sb.pose, sb.before), true, 0, 0);
            const ComPtr<ID3D11ShaderResourceView> ca = colour_srv11(pxA, w, h), cb = colour_srv11(pxB, w, h);
            const std::vector<uint8_t> toneA11 = ref_pass(ref.tone.Get(), 0, ca.Get(), hw, hh, kt),
                                       toneB11 = ref_pass(ref.tone.Get(), 0, cb.Get(), hw, hh, kt);
            const ComPtr<ID3D11ShaderResourceView> before = srv11_of(toneA11, hw, hh, DXGI_FORMAT_R8_UNORM, 1);
            const std::vector<uint8_t> turned11 = ref_pass(ref.turned.Get(), 5, before.Get(), hw, hh, kt);
            const std::vector<uint8_t> map11 = ref_flow(vectors, cw, ch, kf);
            seen.tone = byte_max(read12(tone.texture, tone.state, 1), toneB11);
            seen.turned = byte_max(read12(turned.texture, turned.state, 1), turned11);
            seen.map = vec_max(read12(map.texture, map.state, 4), map11);
        }
        uint64_t v = 0;
        submit([](ID3D12GraphicsCommandList*) {}, v);
        f.sent(fence12.Get(), v);
        f.release();
    }
    seen.debug = debug_errors();
    return seen;
}

void flow_cs() {
    std::printf(" flow_cs, the tone and turned: D3D12 against D3D11, the fake unit's made-up vectors\n");
    auto refs = [] {
        d12->AddRef();
        return d12->Release();
    };
    const ULONG before = refs();
    const Seen12 s = flow_cs_run({});
    const ULONG after = refs();
    const bool ok = s.drawn && s.tone <= kToneLimit && s.turned <= kToneLimit && s.map <= kMapLimitPx && s.debug == 0 &&
                    after == before;
    char what[512];
    std::snprintf(what, sizeof(what),
                  "%s gate flow_cs: drawn=%d tone_max=%d/255 turned_max=%d/255 map_max_px=%.6g debug_errors=%d "
                  "device_refs=%lu/%lu -> %s",
                  kName, s.drawn, s.tone, s.turned, s.map, s.debug, after, before,
                  ok ? "PASS" : "CHECK (the D3D12 flow's maps differ from D3D11's, or it was not drawn)");
    check(ok, what);
    f12::Faults wrong;
    wrong.scaleWrong = true;
    const Seen12 c = flow_cs_run(wrong);
    const bool differs = !(c.drawn && c.map <= kMapLimitPx);
    std::snprintf(what, sizeof(what), "%s gate flow_cs control: fault=scale_wrong map_max_px=%.6g -> %s", kName, c.map,
                  differs ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(differs, what);
}

// ---------------------------------------------------------------- refusals

struct Refused {
    bool off = true, queue = true, asked = false;
    int offLines = 0, gated = 0, inputs = 0, debug = 0;
    std::string line;
};
// Three frames with a fake that fails at `fail` (`noLibrary`: none at all, as a build without the headers).
Refused refuse_run(Fail fail, bool noLibrary, const char* step) {
    constexpr UINT w = 128, h = 96;
    const ComPtr<ID3D12Resource> c = tex12(w, h, kColour, bytes_of(image(w, h, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Refused r;
    mark_log();
    {
        f12::Flow f;
        if (noLibrary)
            f.set_library(nullptr);
        else
            f.set_library(std::make_unique<Fake>(fail, made_up(f12::cells(w / 2), f12::cells(h / 2))));
        f.set_wanted(true);
        const w11::Pose p = look(0, 0);
        for (int n = 0; n < 3; ++n) {
            const w12::EyeSource s = eye_of(c.Get(), w, h, 1000 * (n + 1), n ? 1000 * n : 0, p, p);
            bool asked = false, gated = false, input = false;
            r.queue &= take(f, 0, s, asked);
            r.asked |= asked && n == 0;  // the first frame never asks
            r.queue &= draw(f, 0, s, n == 2 ? 20 : 0, gated, input);
            r.gated += gated;
            r.inputs += input;
        }
        r.off = !f.on();
        f.release();
    }
    r.offLines = lines_with("framegen paced d3d12: optical flow off:", &r.line);
    r.offLines -= step && r.line.find(step) == std::string::npos ? 100 : 0;  // the line must name the step
    r.debug = debug_errors();
    return r;
}

void refuse(Fail fail, bool noLibrary, const char* step) {
    const char* name = noLibrary ? "not_built" : fail_name(fail);
    const Refused r = refuse_run(fail, noLibrary, step);
    const bool ok = r.off && r.offLines == 1 && r.gated == 0 && r.inputs == 0 && r.queue && !r.asked && r.debug == 0;
    char what[768];
    std::snprintf(what, sizeof(what),
                  "%s gate refuse_%s: off=%d off_lines=%d gated=%d inputs=%d queue_ok=%d debug_errors=%d -> %s", kName,
                  name, r.off, r.offLines, r.gated, r.inputs, r.queue, r.debug,
                  ok ? "PASS" : "CHECK (not off with one line naming the step, or a picture waited for it)");
    check(ok, what);
    if (!r.line.empty()) std::printf("     %s\n", r.line.c_str());
    // Control: the same frames with a library that works must not pass as refused.
    const Refused c = refuse_run(Fail::None, false, step);
    const bool fails = !(c.off && c.offLines == 1 && c.gated == 0);
    std::snprintf(what, sizeof(what), "%s gate refuse_%s control: fault=none off=%d off_lines=%d gated=%d -> %s", kName,
                  name, c.off, std::max(c.offLines, 0), c.gated,
                  fails ? "FAIL as it must" : "PASS (CHECK: a working library looked refused)");
    check(fails, what);
}

void refusals() {
    std::printf(" refusals: a fake that fails at each step\n");
    refuse(Fail::None, true, "not in this build");
    refuse(Fail::Load, false, "its library");
    refuse(Fail::Create, false, "its session");
    refuse(Fail::Formats, false, "its input formats (nvOFGetSurfaceFormatD3D12)");
    refuse(Fail::FormatsMissing, false, "no 8-bit grey");
    refuse(Fail::Caps, false, "its vector grids (nvOFGetCaps)");
    refuse(Fail::NoGrid4, false, "none of 4 x 4");
    refuse(Fail::Size, false, "its size range (");
    refuse(Fail::Init, false, "its settings (nvOFInit)");
    refuse(Fail::Register, false, "a texture's registration (nvOFRegisterResourceD3D12)");
    refuse(Fail::RegisterLate, false, "its fence not reached in 500 ms");
    refuse(Fail::Execute, false, "a run (nvOFExecuteD3D12)");
}

// ---------------------------------------------------------------- two eyes of different sizes

struct Sizes {
    int creates = 0, lines = 0, gated0 = 0, gated1 = 0;
    uint64_t otherSize = 0;
    bool queue = true;
};
// Six frames of two eyes, 128 x 96 and 96 x 64: one session, at the first eye's size; the other eye goes without.
Sizes sizes_run(bool ruleOff) {
    const ComPtr<ID3D12Resource> big =
                                     tex12(128, 96, kColour, bytes_of(image(128, 96, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                 narrow =
                                     tex12(96, 64, kColour, bytes_of(image(96, 64, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Sizes r;
    mark_log();
    {
        f12::Flow f;
        auto fake = std::make_unique<Fake>(Fail::None, made_up(f12::cells(64), f12::cells(48)));
        Fake* unit = fake.get();
        f.set_library(std::move(fake));
        f.set_wanted(true);
        f12::Faults faults;
        faults.sizeRuleOff = ruleOff;
        f.set_faults(faults);
        const w11::Pose p = look(0, 0);
        for (int n = 0; n < 6; ++n) {
            const int64_t t = 1000 * (n + 1), before = n ? 1000 * n : 0;
            const w12::EyeSource s0 = eye_of(big.Get(), 128, 96, t, before, p, p),
                                 s1 = eye_of(narrow.Get(), 96, 64, t, before, p, p);
            uint64_t v = 0;
            r.queue &= submit(
                [&](ID3D12GraphicsCommandList* l) {
                    f.record(l, 0, s0, kColour);
                    f.record(l, 1, s1, kColour);
                    f.close_list(l);
                },
                v, 2000);
            f.sent(fence12.Get(), v);
            Sleep(5);
            bool gated = false, input = false;
            r.queue &= draw(f, 0, s0, 20, gated, input);
            r.gated0 += gated;
            r.queue &= draw(f, 1, s1, 0, gated, input);
            r.gated1 += gated;
        }
        r.creates = unit->creates;
        r.otherSize = f.counts().otherSize;
        f.release();
    }
    r.lines = lines_with("goes without it (one session");
    debug_errors();
    return r;
}

void eye_sizes() {
    std::printf(" two eyes of different sizes\n");
    const Sizes r = sizes_run(false);
    const bool ok = r.queue && r.creates == 1 && r.lines == 1 && r.otherSize >= 5 && r.gated0 >= 4 && r.gated1 == 0;
    char what[512];
    std::snprintf(what, sizeof(what),
                  "%s gate eye_sizes: sessions_made=%d size_lines=%d other_size=%llu gated_eye0=%d gated_eye1=%d "
                  "queue_ok=%d -> %s",
                  kName, r.creates, r.lines, (unsigned long long)r.otherSize, r.gated0, r.gated1, r.queue,
                  ok ? "PASS" : "CHECK (the session was made anew for the other eye, or eye 0 lost its flow)");
    check(ok, what);
    const Sizes c = sizes_run(true);
    const bool fails = c.creates > 1;
    std::snprintf(what, sizeof(what), "%s gate eye_sizes control: fault=size_rule_off sessions_made=%d -> %s", kName,
                  c.creates, fails ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(fails, what);
}

// ---------------------------------------------------------------- our own queue's backlog

struct Backlog {
    bool on = false, gated = false, queue = true, finished = false;
    int offLines = 0;
};
// Frame B's list sent behind a Wait our queue holds for 250 ms (a track load's backlog), then let go: the unit's run
// starts only then, so its 100 ms aren't spent waiting for our queue.
Backlog backlog_run(bool clockAtSent) {
    constexpr UINT w = 128, h = 96;
    const ComPtr<ID3D12Resource> c = tex12(w, h, kColour, bytes_of(image(w, h, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ComPtr<ID3D12Fence> blocker;
    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker));
    Backlog r;
    mark_log();
    {
        f12::Flow f;
        f.set_library(std::make_unique<Fake>(Fail::None, made_up(f12::cells(w / 2), f12::cells(h / 2))));
        f.set_wanted(true);
        f12::Faults faults;
        faults.clockAtSent = clockAtSent;
        f.set_faults(faults);
        const w11::Pose p = look(0, 0);
        const w12::EyeSource a = eye_of(c.Get(), w, h, 1000, 0, p, p), b = eye_of(c.Get(), w, h, 2000, 1000, p, p);
        bool asked = false, gated = false, input = false;
        r.queue &= take(f, 0, a, asked);
        q12->Wait(blocker.Get(), 1);  // our queue held up
        take(f, 0, b, asked, 0);      // (behind it: not done yet)
        for (int t = 0; t < 25; ++t) {
            Sleep(10);
            f.gate(q12.Get(), 0, b.time);  // (looked at while held: drawn without it, not late)
        }
        blocker->Signal(1);
        r.queue &= wait12(fenceValue, 5000);
        for (int t = 0; t < 500 && f.fence_for_tests()->GetCompletedValue() < 1; ++t) Sleep(2);
        r.finished = f.fence_for_tests()->GetCompletedValue() >= 1;
        r.queue &= draw(f, 0, b, 200, gated, input);
        r.gated = gated && input;
        r.on = f.on();
        f.release();
    }
    r.offLines = lines_with("framegen paced d3d12: optical flow off:");
    debug_errors();
    return r;
}

void backlog() {
    std::printf(" our own queue's backlog\n");
    const Backlog r = backlog_run(false);
    const bool ok = r.queue && r.finished && r.gated && r.on && r.offLines == 0;
    char what[512];
    std::snprintf(what, sizeof(what),
                  "%s gate backlog: held_ms=250 run_finished=%d gated_after=%d on=%d off_lines=%d queue_ok=%d -> %s",
                  kName, r.finished, r.gated, r.on, r.offLines, r.queue,
                  ok ? "PASS" : "CHECK (our queue's backlog was counted against the unit)");
    check(ok, what);
    const Backlog c = backlog_run(true);
    const bool fails = !(c.on && c.offLines == 0);
    std::snprintf(what, sizeof(what), "%s gate backlog control: fault=clock_at_sent on=%d off_lines=%d -> %s", kName,
                  c.on, c.offLines, fails ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(fails, what);
}

// ---------------------------------------------------------------- a tone whose list wasn't sent

// Frame A's tone drawn in a list the presenter couldn't send (sent(0)), then frame B: A is not its frame before.
bool unsent_asks(bool keep) {
    constexpr UINT w = 128, h = 96;
    const ComPtr<ID3D12Resource> c = tex12(w, h, kColour, bytes_of(image(w, h, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    f12::Flow f;
    f.set_library(std::make_unique<Fake>(Fail::None, made_up(f12::cells(w / 2), f12::cells(h / 2))));
    f.set_wanted(true);
    f12::Faults faults;
    faults.keepUnsentTone = keep;
    f.set_faults(faults);
    const w11::Pose p = look(0, 0);
    bool asked = false;
    take(f, 0, eye_of(c.Get(), w, h, 1000, 0, p, p), asked, 2000, false);
    take(f, 0, eye_of(c.Get(), w, h, 2000, 1000, p, p), asked);
    uint64_t v = 0;
    submit([](ID3D12GraphicsCommandList*) {}, v);
    f.sent(fence12.Get(), v);
    f.release();
    return asked;
}

void unsent_tone() {
    std::printf(" a tone whose list wasn't sent\n");
    const bool asked = unsent_asks(false);
    char what[256];
    std::snprintf(what, sizeof(what), "%s gate unsent_tone: run_asked_on_it=%d -> %s", kName, asked,
                  !asked ? "PASS" : "CHECK (a tone that was never drawn served as the frame before)");
    check(!asked, what);
    const bool control = unsent_asks(true);
    std::snprintf(what, sizeof(what), "%s gate unsent_tone control: fault=keep_unsent_tone run_asked_on_it=%d -> %s",
                  kName, control, control ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(control, what);
}

// ---------------------------------------------------------------- made on the warp maker's thread

// set_made_by_worker: the first frames ask (no flow, nothing made in record()); once make_on_worker ran on a thread of
// its own, the next frames run. `worker` false: the control, made in record() at once.
struct Worker {
    bool askedFirst = false, wanted = false, ranAfter = false;
};
Worker worker_run(bool worker) {
    constexpr UINT w = 128, h = 96;
    const ComPtr<ID3D12Resource> c = tex12(w, h, kColour, bytes_of(image(w, h, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Worker r;
    f12::Flow f;
    f.set_library(std::make_unique<Fake>(Fail::None, made_up(f12::cells(w / 2), f12::cells(h / 2))));
    f.set_wanted(true);
    f.set_made_by_worker(worker);
    const w11::Pose p = look(0, 0);
    bool asked = false;
    take(f, 0, eye_of(c.Get(), w, h, 1000, 0, p, p), asked);
    take(f, 0, eye_of(c.Get(), w, h, 2000, 1000, p, p), asked);
    r.askedFirst = asked;
    r.wanted = f.wants_making();
    if (r.wanted) {
        std::thread maker([&f] { f.make_on_worker(); });
        maker.join();
    }
    take(f, 0, eye_of(c.Get(), w, h, 3000, 0, p, p), asked);
    take(f, 0, eye_of(c.Get(), w, h, 4000, 3000, p, p), asked);
    r.ranAfter = asked;
    uint64_t v = 0;
    submit([](ID3D12GraphicsCommandList*) {}, v);
    f.sent(fence12.Get(), v);
    f.release();
    return r;
}

void worker() {
    std::printf(" made on the warp maker's thread\n");
    const Worker r = worker_run(true);
    const bool ok = !r.askedFirst && r.wanted && r.ranAfter;
    char what[256];
    std::snprintf(what, sizeof(what), "%s gate worker: asked_before=%d wants_making=%d runs_after=%d -> %s", kName,
                  r.askedFirst, r.wanted, r.ranAfter,
                  ok ? "PASS" : "CHECK (the flow made in the refresh, or never made)");
    check(ok, what);
    const Worker c = worker_run(false);
    const bool fails = !(!c.askedFirst && c.wanted);
    std::snprintf(what, sizeof(what), "%s gate worker control: made in record() asked_before=%d wants_making=%d -> %s",
                  kName, c.askedFirst, c.wanted, fails ? "FAIL as it must" : "PASS (CHECK: the control went unseen)");
    check(fails, what);
}

// ---------------------------------------------------------------- a unit that never signals

struct Late {
    bool queue = true, gatedEarly = false, gatedLate = false, offEarly = true, off = false, held = false;
    uint64_t late = 0;
    int offLines = 0;
    std::string line;
};
Late late_run(bool noLateCheck) {
    constexpr UINT w = 128, h = 96;
    const ComPtr<ID3D12Resource> c = tex12(w, h, kColour, bytes_of(image(w, h, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Late r;
    mark_log();
    f12::Flow f;
    f.set_library(std::make_unique<Fake>(Fail::Never, made_up(f12::cells(w / 2), f12::cells(h / 2))));
    f.set_wanted(true);
    f12::Faults faults;
    faults.noLateCheck = noLateCheck;
    f.set_faults(faults);
    const w11::Pose p = look(0, 0);
    const w12::EyeSource a = eye_of(c.Get(), w, h, 1000, 0, p, p), b = eye_of(c.Get(), w, h, 2000, 1000, p, p);
    bool asked = false, input = false;
    r.queue &= take(f, 0, a, asked) && take(f, 0, b, asked);
    // At once: not through. The picture goes without it (or, the defect, waits for it).
    const bool drawn = draw(f, 0, b, 0, r.gatedEarly, input, 500);
    r.held = !drawn;
    r.offEarly = !f.on();
    if (!r.held) {
        Sleep(150);  // past the 100 ms
        r.queue &= draw(f, 0, b, 0, r.gatedLate, input);
        r.off = !f.on();
    } else {
        // Let our queue go: the flow fence set from the CPU.
        f.fence_for_tests()->Signal(UINT64_MAX / 2);
        r.queue = wait12(fenceValue, 5000);
    }
    r.late = f.counts().late;
    // One more game frame: the queue must still take work at once.
    uint64_t v = 0;
    r.queue &= submit([](ID3D12GraphicsCommandList*) {}, v, 1000);
    f.sent(fence12.Get(), v);
    f.release();
    r.offLines = lines_with("framegen paced d3d12: optical flow off:", &r.line);
    return r;
}

void late_off() {
    std::printf(" a unit that never signals\n");
    // The control first: the real hang below keeps the unit off for the rest of the process (flow.cpp unitHung).
    const Late c = late_run(true);
    const Late r = late_run(false);
    const bool ok = r.queue && !r.held && !r.gatedEarly && !r.offEarly && !r.gatedLate && r.off && r.late == 1 &&
                    r.offLines == 1 && r.line.find("100 ms") != std::string::npos;
    char what[512];
    std::snprintf(
        what, sizeof(what),
        "%s gate late_off: queue_held=%d gated_at_once=%d off_at_once=%d gated_after_100ms=%d off=%d late=%llu "
        "off_lines=%d queue_ok=%d -> %s",
        kName, r.held, r.gatedEarly, r.offEarly, r.gatedLate, r.off, (unsigned long long)r.late, r.offLines, r.queue,
        ok ? "PASS" : "CHECK (a hung unit held our queue up, or the flow stayed on)");
    check(ok, what);
    if (!r.line.empty()) std::printf("     %s\n", r.line.c_str());
    std::snprintf(what, sizeof(what), "%s gate late_off control: fault=no_late_check queue_held=%d -> %s", kName,
                  c.held, c.held ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(c.held, what);
}

// ---------------------------------------------------------------- on the card

// The median of a map's cells in rows [y0, y1) away from the sides.
w11::Vec2 median(const std::vector<w11::Vec2>& v, UINT cw, UINT y0, UINT y1) {
    std::vector<float> xs, ys;
    for (UINT y = y0; y < y1; ++y)
        for (UINT x = cw / 8; x < cw - cw / 8; ++x) xs.push_back(v[y * cw + x].x), ys.push_back(v[y * cw + x].y);
    if (xs.empty()) return {INFINITY, INFINITY};
    std::nth_element(xs.begin(), xs.begin() + xs.size() / 2, xs.end());
    std::nth_element(ys.begin(), ys.begin() + ys.size() / 2, ys.end());
    return {xs[xs.size() / 2], ys[ys.size() / 2]};
}

struct Card {
    bool drawn = false, on = false;
    w11::Vec2 moving{INFINITY, INFINITY}, still{INFINITY, INFINITY};
};
Card card_run(const f12::Faults& faults, int step) {
    constexpr UINT w = 768, h = 512;
    const ComPtr<ID3D12Resource> a = tex12(w, h, kColour, bytes_of(image(w, h, 0)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                 b = tex12(w, h, kColour, bytes_of(image(w, h, step)), 16,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const w11::Pose p = look(0, 0);
    const w12::EyeSource sa = eye_of(a.Get(), w, h, 1000, 0, p, p), sb = eye_of(b.Get(), w, h, 2000, 1000, p, p);
    Card r;
    f12::Flow f;  // NVIDIA's library
    f.set_wanted(true);
    f.set_faults(faults);
    bool asked = false, gated = false, input = false;
    r.drawn = take(f, 0, sa, asked) && take(f, 0, sb, asked) && asked && draw(f, 0, sb, 90, gated, input) && input;
    r.on = f.on();
    f12::MapView map;
    if (r.drawn && f.map_for_tests(f12::MapKind::Map, 0, map)) {
        const std::vector<w11::Vec2> v = vec2_of(read12(map.texture, map.state, 4));
        r.moving = median(v, map.w, map.h / 8, map.h / 2 - map.h / 8);
        r.still = median(v, map.w, map.h / 2 + map.h / 8, map.h - map.h / 8);
    }
    uint64_t v = 0;
    submit([](ID3D12GraphicsCommandList*) {}, v);
    f.sent(fence12.Get(), v);
    f.release();
    return r;
}

void card_moved() {
    if (!GetEnvironmentVariableA("SIM_QVFR_NVOF_CARD", nullptr, 0)) {
        std::printf("note %s: NVIDIA's unit on the system's card is a local run (SIM_QVFR_NVOF_CARD=1); skipped\n",
                    kName);
        return;
    }
    std::printf(" on the card: an image moved by 24 pixels\n");
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter, nvidia;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    for (UINT i = 0; factory && factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.VendorId == 0x10DE) {
            nvidia = adapter;
            break;
        }
    }
    if (!f12::nvidia_library()) {
        std::printf("note %s: built without NVIDIA's optical flow headers (NVOF_SDK_DIR); card_moved skipped\n", kName);
        return;
    }
    if (!nvidia || !open12(nvidia.Get())) {
        check(false, "card_moved: an NVIDIA graphics card for D3D12");
        return;
    }
    constexpr int kStep = 24;
    const Card r = card_run({}, kStep);
    const bool ok = r.drawn && r.on && std::fabs(r.moving.x - kStep) <= 1.5f && std::fabs(r.moving.y) <= 1.5f &&
                    std::hypot(r.still.x, r.still.y) <= 1.0f;
    char what[512];
    std::snprintf(what, sizeof(what),
                  "%s gate card_moved: drawn=%d on=%d moving_px=(%.2f,%.2f) want=(%d,0) still_px=(%.2f,%.2f) -> %s",
                  kName, r.drawn, r.on, r.moving.x, r.moving.y, kStep, r.still.x, r.still.y,
                  ok ? "PASS" : "CHECK (no flow on this card, or not the known move; see the log's optical flow line)");
    check(ok, what);
    f12::Faults wrong;
    wrong.scaleWrong = true;
    const Card c = card_run(wrong, kStep);
    const bool fails = !(c.drawn && std::fabs(c.moving.x - kStep) <= 1.5f);
    std::snprintf(what, sizeof(what), "%s gate card_moved control: fault=scale_wrong moving_px=(%.2f,%.2f) -> %s",
                  kName, c.moving.x, c.moving.y,
                  fails ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(fails, what);
}

void rules() {
    std::printf(" the CPU's view of a run\n");
    using f12::Seen;
    check(f12::seen_of(5, 5, 0, 200'000'000) == Seen::Done, "reached: done, however late");
    check(f12::seen_of(4, 5, 0, 99'000'000) == Seen::Waiting, "not reached within 100 ms: waiting");
    check(f12::seen_of(4, 5, 0, 101'000'000) == Seen::Late, "not reached after 100 ms: late");
    check(f12::seen_of(4, 5, 0, 101'000'000, false) == Seen::Waiting, "without the check: waits for ever");
    std::printf(" [experiment] framegen_flow\n");
    const std::wstring ini = temp_path(L"sim-qvfr-flow-test.ini");
    DeleteFileW(ini.c_str());
    check(!f12::flow_setting_of(ini.c_str()), "no key: off (the default)");
    WritePrivateProfileStringW(L"experiment", L"framegen_flow", L"1", ini.c_str());
    check(f12::flow_setting_of(ini.c_str()), "framegen_flow=1: wanted");
    WritePrivateProfileStringW(L"experiment", L"framegen_flow", L"0", ini.c_str());
    check(!f12::flow_setting_of(ini.c_str()), "framegen_flow=0: off");
    DeleteFileW(ini.c_str());
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // every line out at once: a crash still shows where it was
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11,
                                 nullptr, &c11)) ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) || !open12(adapter.Get()) || !make_ref()) {
        check(false, "WARP devices and the D3D11 reference");
        return test_result();
    }
    std::printf("debug layer: %s\n", debug ? "on" : "not installed");
    rules();
    flow_cs();
    refusals();
    eye_sizes();
    backlog();
    unsent_tone();
    worker();
    // NVIDIA's unit next, before the fake that hangs.
    card_moved();
    if (!open12(adapter.Get())) check(false, "the WARP device again");
    late_off();
    ref = Ref{};
    CloseHandle(fenceEvent);
    return test_result();
}
