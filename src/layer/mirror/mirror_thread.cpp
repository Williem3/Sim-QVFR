// The clean mirror's own thread (layer/mirror.h): its D3D11 device on the game's GPU, the window (GDI, for OBS's Window
// Capture) and the Spout2 feed, drawing the newest frame the game's side published.
#include "layer/mirror/shared.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "log.h"
#include "quad/mirror_focus.h"
#include "quad/mirror_settings.h"
#include "layer/layer.h"
#include "layer/spout_sender.h"

namespace simqvfr::layer {

namespace mirror_impl {

namespace {

constexpr int64_t kSettingsMs = 500;     // [mirror] re-read
constexpr wchar_t kWindowClass[] = L"SimQvfrMirror";
constexpr wchar_t kWindowTitle[] = L"Sim-QVFR Mirror";
constexpr char kSpoutName[] = "Sim-QVFR";

// ---- formats ----

bool is_srgb(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

bool is_float(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT;
}

// ---- the mirror thread: its device, window and Spout feed ----

constexpr char kShader[] = R"(
cbuffer C : register(b0) { float4 rect; float encode; float3 pad; };
Texture2D t : register(t0);
SamplerState s : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 srgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}
float4 ps(V i) : SV_Target {
    float3 c = t.Sample(s, rect.xy + i.uv * rect.zw).rgb;
    return float4(encode > 0.5 ? srgb(c) : saturate(c), 1);
}
)";

// The same view with the focus layer stacked over it (a frame with one: FrameMeta), the math of quad/mirror_focus.h
// per pixel: the pixel's tangent in the base eye from the crop's box (mirror_crop_dir), then the focus view's uv
// (projection: mirror_focus_projection_uv; quad: mirror_focus_quad_uv), blended by the layer's flags (mirror_blend).
constexpr char kFocusShader[] = R"(
cbuffer F : register(b0) {
    float4 rect;     // the base crop in its slot: offset, extent (uv)
    float encode;    // the output encoded to sRGB (the base's values linear)
    float kind;      // 1 projection, 2 quad
    float blend;     // 0 replace, 1 unpremultiplied alpha, 2 premultiplied alpha
    float convert;   // the focus sample into the base's space: 0 as it is, 1 linear -> sRGB-encoded, 2 the reverse
    float4 crop;     // the crop's tangent box in the base eye: l, r, u, d
    float4 ftan;     // the focus view's tangents: l, r, u, d (projection)
    float4 fuv;      // the focus rect's share of its slot (u, v), half a texel (u, v)
    float4 r0; float4 r1; float4 r2;  // base eye -> focus view, rows (projection)
    float4 qc;       // the quad's centre in the base eye, its width (quad)
    float4 qr;       // its right axis, its height
    float4 qu;       // its up axis
};
Texture2D t : register(t0);
Texture2D f : register(t1);
SamplerState s : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float3 srgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}
float3 linear_of(float3 c) {
    c = saturate(c);
    return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c));
}
float4 psf(V i) : SV_Target {
    float3 c = t.Sample(s, rect.xy + i.uv * rect.zw).rgb;
    float tx = crop.x + i.uv.x * (crop.y - crop.x);
    float ty = crop.z - i.uv.y * (crop.z - crop.w);
    float3 dir = normalize(float3(tx, ty, -1));
    float2 uv = float2(-1, -1);
    if (kind < 1.5) {
        float3 d = float3(dot(r0.xyz, dir), dot(r1.xyz, dir), dot(r2.xyz, dir));
        if (d.z < 0) {
            float2 ft = d.xy / -d.z;
            uv = float2((ft.x - ftan.x) / (ftan.y - ftan.x), (ftan.z - ft.y) / (ftan.z - ftan.w));
        }
    } else {
        float3 n = cross(qr.xyz, qu.xyz);
        float den = dot(dir, n);
        if (abs(den) > 1e-6) {
            float hit = dot(qc.xyz, n) / den;
            if (hit > 0) {
                float3 local = dir * hit - qc.xyz;
                uv = float2(dot(local, qr.xyz) / qc.w + 0.5, 0.5 - dot(local, qu.xyz) / qr.w);
            }
        }
    }
    if (all(uv >= 0) && all(uv <= 1)) {
        float4 fc = f.SampleLevel(s, clamp(uv * fuv.xy, fuv.zw, fuv.xy - fuv.zw), 0);
        if (convert > 1.5)
            fc.rgb = linear_of(fc.rgb);
        else if (convert > 0.5)
            fc.rgb = srgb(fc.rgb);
        c = blend < 0.5 ? fc.rgb : blend < 1.5 ? lerp(c, fc.rgb, fc.a) : c * (1 - fc.a) + fc.rgb;
    }
    return float4(encode > 0.5 ? srgb(c) : saturate(c), 1);
}
)";

constexpr uint32_t kFocusConstants = 44;  // kFocusShader's cbuffer F, floats (11 float4)

struct Mirror {  // the mirror thread's own
    ComPtr<ID3D11Device5> device;
    ComPtr<ID3D11DeviceContext4> ctx;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Fence> readFence;
    HANDLE readHandle = nullptr;
    // the game's slots, opened here
    uint32_t generation = 0, width = 0, height = 0;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> slots[kSlots];
    ComPtr<ID3D11ShaderResourceView> srvs[kSlots];
    ComPtr<ID3D11Fence> written;
    uint64_t shown = 0;
    // the focus slots, opened here (FrameMeta says which frames use them)
    ComPtr<ID3D11PixelShader> psf;
    ComPtr<ID3D11Buffer> focusConstants;
    uint32_t focusGeneration = 0, focusWidth = 0, focusHeight = 0;
    DXGI_FORMAT focusViewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> focusSlots[kSlots];
    ComPtr<ID3D11ShaderResourceView> focusSrvs[kSlots];
    uint64_t focusDrawn = 0;
    // the window
    HWND window = nullptr;
    bool userClosed = false, resize = false;
    // The window is painted by GDI from a DIB, not by a DXGI swapchain: OBS's Window Capture on "Automatic" uses
    // BitBlt, which reads only a window's GDI redirection surface. A DXGI window (flip or blt model) has none
    // that BitBlt sees, so OBS showed a stale frame (flip) or the screen behind the window (blt).
    // Each frame is drawn into windowTex, copied to a staging texture and read back one frame later (no stall).
    ComPtr<ID3D11Texture2D> windowTex;
    ComPtr<ID3D11RenderTargetView> backbuffer;
    ComPtr<ID3D11Texture2D> staging[2];
    bool stagingFull[2] = {};
    uint32_t stagingNext = 0;
    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    void* dibBits = nullptr;
    uint32_t windowW = 0, windowH = 0;
    // the Spout feed
    ComPtr<ID3D11Texture2D> feed;
    ComPtr<ID3D11RenderTargetView> feedRtv;
    HANDLE feedHandle = nullptr;
    uint32_t feedW = 0, feedH = 0;
    SpoutSender spout;
    bool spoutFailed = false;
    // stats
    uint64_t drawn = 0, skipped = 0, presents = 0, spoutFrames = 0;
    int64_t presentTicks = 0, presentMaxTicks = 0, statsAt = 0;
    bool deviceFailed = false;
};

Mirror* mirrorForWindow = nullptr;  // the window procedure's (the mirror thread only)

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (mirrorForWindow)
            mirrorForWindow->resize = true;
        return 0;
    case WM_ERASEBKGND:
        return 1;  // the DIB covers the client area
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (mirrorForWindow && mirrorForWindow->memDc && mirrorForWindow->window == hwnd) {
            RECT c{};
            GetClientRect(hwnd, &c);
            const Mirror& m = *mirrorForWindow;
            if (static_cast<uint32_t>(c.right) == m.windowW && static_cast<uint32_t>(c.bottom) == m.windowH)
                BitBlt(dc, 0, 0, c.right, c.bottom, m.memDc, 0, 0, SRCCOPY);
            else if (SetStretchBltMode(dc, COLORONCOLOR))
                StretchBlt(dc, 0, 0, c.right, c.bottom, m.memDc, 0, 0, m.windowW, m.windowH, SRCCOPY);
        } else {
            FillRect(dc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        if (mirrorForWindow) {
            mirrorForWindow->userClosed = true;
            log_line("mirror: window closed by the player (the Spout feed goes on; it comes back next session or "
                     "when [mirror] window is turned off and on)");
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (mirrorForWindow && mirrorForWindow->window == hwnd)
            mirrorForWindow->window = nullptr;
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // a click never takes focus from the game
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void mirror_close_slots(Mirror& m) {
    for (uint32_t i = 0; i < kSlots; ++i) {
        m.srvs[i].Reset();
        m.slots[i].Reset();
    }
    m.written.Reset();
    m.generation = 0;
    m.width = m.height = 0;
}

void mirror_close_focus_slots(Mirror& m) {
    for (uint32_t i = 0; i < kSlots; ++i) {
        m.focusSrvs[i].Reset();
        m.focusSlots[i].Reset();
    }
    m.focusGeneration = 0;
    m.focusWidth = m.focusHeight = 0;
}

void mirror_free_window_targets(Mirror& m) {
    m.backbuffer.Reset();
    m.windowTex.Reset();
    for (uint32_t i = 0; i < 2; ++i) {
        m.staging[i].Reset();
        m.stagingFull[i] = false;
    }
    if (m.memDc) {
        SelectObject(m.memDc, m.oldBitmap);
        DeleteDC(m.memDc);
    }
    if (m.dib)
        DeleteObject(m.dib);
    m.memDc = nullptr;
    m.dib = nullptr;
    m.oldBitmap = nullptr;
    m.dibBits = nullptr;
    m.windowW = m.windowH = 0;
}

void mirror_close_window(Mirror& m) {
    mirror_free_window_targets(m);
    if (m.window)
        DestroyWindow(m.window);
    m.window = nullptr;
}

void mirror_close_feed(Mirror& m) {
    m.spout.stop();
    m.feedRtv.Reset();
    m.feed.Reset();
    m.feedHandle = nullptr;
    m.feedW = m.feedH = 0;
}

void mirror_close_device(Mirror& m) {
    mirror_close_window(m);
    mirror_close_feed(m);
    mirror_close_slots(m);
    mirror_close_focus_slots(m);
    {
        std::lock_guard guard(pubMutex);
        pub.readFence = nullptr;
        ++pub.readGeneration;
    }
    close_handle(m.readHandle);
    m.readFence.Reset();
    m.constants.Reset();
    m.focusConstants.Reset();
    m.psf.Reset();
    m.sampler.Reset();
    m.ps.Reset();
    m.vs.Reset();
    m.factory.Reset();
    if (m.ctx)
        m.ctx->Flush();
    m.ctx.Reset();
    if (m.device)
        log_line("mirror: own device released");
    m.device.Reset();
}

bool mirror_make_device(Mirror& m) {
    if (m.device)
        return true;
    if (m.deviceFailed)
        return false;
    LUID luid;
    const char* api;
    {
        std::lock_guard guard(pubMutex);
        if (!pub.adapterKnown)
            return false;
        luid = pub.adapter;
        api = pub.api;
    }
    m.deviceFailed = true;  // until it all succeeds
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr))
        hr = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (SUCCEEDED(hr))
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                               2, D3D11_SDK_VERSION, &device, nullptr, &ctx);
    if (SUCCEEDED(hr))
        hr = device.As(&m.device);
    if (SUCCEEDED(hr))
        hr = ctx.As(&m.ctx);
    if (SUCCEEDED(hr))
        hr = factory.As(&m.factory);
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (SUCCEEDED(hr))
        hr = D3DCompile(kShader, sizeof(kShader) - 1, "mirror", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, &errors);
    if (SUCCEEDED(hr))
        hr = D3DCompile(kShader, sizeof(kShader) - 1, "mirror", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, &errors);
    if (SUCCEEDED(hr))
        hr = m.device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &m.vs);
    if (SUCCEEDED(hr))
        hr = m.device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &m.ps);
    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        hr = m.device->CreateSamplerState(&s, &m.sampler);
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC b{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        hr = m.device->CreateBuffer(&b, nullptr, &m.constants);
    }
    if (SUCCEEDED(hr))
        hr = m.device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m.readFence));
    if (SUCCEEDED(hr))
        hr = m.readFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &m.readHandle);
    if (FAILED(hr)) {
        logf("mirror: own D3D11 device on the game's GPU failed (0x%08lx)%s%s: no mirror this session",
             static_cast<unsigned long>(hr), errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        mirror_close_device(m);
        return false;
    }
    m.deviceFailed = false;
    {
        // The focus layer's shader and constants: a failure leaves the mirror as it was, the periphery only.
        ComPtr<ID3DBlob> psfCode, psfErrors;
        HRESULT fhr = D3DCompile(kFocusShader, sizeof(kFocusShader) - 1, "mirror_focus", nullptr, nullptr, "psf", "ps_5_0",
                                 0, 0, &psfCode, &psfErrors);
        if (SUCCEEDED(fhr))
            fhr = m.device->CreatePixelShader(psfCode->GetBufferPointer(), psfCode->GetBufferSize(), nullptr, &m.psf);
        if (SUCCEEDED(fhr)) {
            D3D11_BUFFER_DESC b{static_cast<UINT>(sizeof(float) * kFocusConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
            fhr = m.device->CreateBuffer(&b, nullptr, &m.focusConstants);
        }
        if (FAILED(fhr)) {
            logf("mirror: the focus layer's shader failed (0x%08lx)%s%s: the mirror shows the periphery only",
                 static_cast<unsigned long>(fhr), psfErrors ? ": " : "",
                 psfErrors ? static_cast<const char*>(psfErrors->GetBufferPointer()) : "");
            m.psf.Reset();
            m.focusConstants.Reset();
        }
    }
    {
        std::lock_guard guard(pubMutex);
        pub.readFence = m.readHandle;
        ++pub.readGeneration;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    logf("mirror: own D3D11 device made on %ls (the game's GPU, LUID %08lx:%08lx; the game is %s)", desc.Description,
         static_cast<unsigned long>(luid.HighPart), luid.LowPart, api);
    return true;
}

// Every slot, its view and the game's fence open on the mirror's device.
bool mirror_slots_open(const Mirror& m) {
    if (!m.generation || !m.written)
        return false;
    for (uint32_t i = 0; i < kSlots; ++i)
        if (!m.slots[i] || !m.srvs[i])
            return false;
    return true;
}

bool mirror_focus_slots_open(const Mirror& m) {
    if (!m.focusGeneration)
        return false;
    for (uint32_t i = 0; i < kSlots; ++i)
        if (!m.focusSlots[i] || !m.focusSrvs[i])
            return false;
    return true;
}

bool mirror_open_slots(Mirror& m) {
    Published p;
    {
        std::lock_guard guard(pubMutex);
        p = pub;
    }
    // Open only when every slot and the fence are: a generation that failed to open stays failed (m.generation set,
    // nothing open) until the game makes new ones, and never reads as open (a null fence waited on).
    if (!p.generation || p.generation == m.generation)
        return mirror_slots_open(m);
    mirror_close_slots(m);
    const char* call = "OpenSharedFence";
    uint32_t failedSlot = kSlots;
    HRESULT hr = m.device->OpenSharedFence(p.written, IID_PPV_ARGS(&m.written));
    for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
        call = "OpenSharedResource1";
        failedSlot = i;
        hr = m.device->OpenSharedResource1(p.slots[i], IID_PPV_ARGS(&m.slots[i]));
        if (SUCCEEDED(hr)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = p.viewFormat;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            call = "CreateShaderResourceView";
            hr = m.device->CreateShaderResourceView(m.slots[i].Get(), &v, &m.srvs[i]);
        }
    }
    if (FAILED(hr)) {
        logf("mirror: the game's shared slots (generation %u, %ux%u, format %d shown as %d) couldn't be opened on the "
             "mirror's device (0x%08lx at %s, slot %d): the game side makes them again in the other kind of format",
             p.generation, p.width, p.height, static_cast<int>(p.format), static_cast<int>(p.viewFormat),
             static_cast<unsigned long>(hr), call, failedSlot < kSlots ? static_cast<int>(failedSlot) : -1);
        mirror_close_slots(m);
        m.generation = p.generation;  // not retried until the game makes new ones
        slotsOpenFailed.store(p.generation, std::memory_order_relaxed);
        return false;
    }
    m.generation = p.generation;
    m.width = p.width;
    m.height = p.height;
    m.viewFormat = p.viewFormat;
    m.shown = 0;
    logf("mirror: opened the game's slots (generation %u, %ux%u)", p.generation, p.width, p.height);
    return true;
}

// The game's focus slots, opened when it has made (new) ones. False: none to draw from (the periphery only).
bool mirror_open_focus_slots(Mirror& m) {
    uint32_t generation, w, h;
    DXGI_FORMAT format, view;
    HANDLE handles[kSlots];
    {
        std::lock_guard guard(pubMutex);
        generation = pub.focusGeneration;
        w = pub.focusWidth;
        h = pub.focusHeight;
        format = pub.focusFormat;
        view = pub.focusViewFormat;
        std::memcpy(handles, pub.focusSlots, sizeof(handles));
    }
    if (!generation || generation == m.focusGeneration)
        return mirror_focus_slots_open(m);
    mirror_close_focus_slots(m);
    m.focusGeneration = generation;  // not retried until the game makes new ones
    HRESULT hr = S_OK;
    const char* call = "OpenSharedResource1";
    uint32_t failedSlot = 0;
    for (uint32_t i = 0; i < kSlots && SUCCEEDED(hr); ++i) {
        call = "OpenSharedResource1";
        failedSlot = i;
        hr = m.device->OpenSharedResource1(handles[i], IID_PPV_ARGS(&m.focusSlots[i]));
        if (SUCCEEDED(hr)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = view;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            call = "CreateShaderResourceView";
            hr = m.device->CreateShaderResourceView(m.focusSlots[i].Get(), &v, &m.focusSrvs[i]);
        }
    }
    if (FAILED(hr)) {
        logf("mirror: the game's focus slots (generation %u, %ux%u, format %d shown as %d) couldn't be opened on the "
             "mirror's device (0x%08lx at %s, slot %u): the periphery only until the game makes them again",
             generation, w, h, static_cast<int>(format), static_cast<int>(view), static_cast<unsigned long>(hr), call,
             failedSlot);
        mirror_close_focus_slots(m);
        m.focusGeneration = generation;
        focusOpenFailed.store(generation, std::memory_order_relaxed);
        return false;
    }
    m.focusWidth = w;
    m.focusHeight = h;
    m.focusViewFormat = view;
    logf("mirror: opened the game's focus slots (generation %u, %ux%u)", generation, w, h);
    return true;
}

bool mirror_make_window(Mirror& m) {
    if (m.window)
        return true;
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = window_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kWindowClass;
        registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    RECT r{0, 0, 1280, 720};
    AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_APPWINDOW | WS_EX_NOACTIVATE);
    m.window = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_NOACTIVATE, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW,
                               CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    if (!m.window) {
        logf("mirror: the window couldn't be made (error %lu)", GetLastError());
        return false;
    }
    mirrorForWindow = &m;
    ShowWindow(m.window, SW_SHOWNOACTIVATE);
    m.resize = true;
    log_line("mirror: window \"Sim-QVFR Mirror\" open (1280x720; it never takes focus from the game)");
    return true;
}

// The window's own pixels are capped at 1920x1080 (a bigger window is stretched by GDI), so the readback stays
// at most ~8 MB a frame whatever the window's size.
constexpr uint32_t kWindowMaxW = 1920, kWindowMaxH = 1080;

bool mirror_window_targets(Mirror& m) {
    if (!m.window)
        return false;
    if (!m.resize && m.backbuffer)
        return true;
    m.resize = false;
    m.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    mirror_free_window_targets(m);
    RECT c{};
    GetClientRect(m.window, &c);
    uint32_t w = static_cast<uint32_t>(std::max<LONG>(c.right - c.left, 8));
    uint32_t h = static_cast<uint32_t>(std::max<LONG>(c.bottom - c.top, 8));
    if (w > kWindowMaxW || h > kWindowMaxH) {
        const double scale = std::min(static_cast<double>(kWindowMaxW) / w, static_cast<double>(kWindowMaxH) / h);
        w = std::max<uint32_t>(8, static_cast<uint32_t>(w * scale));
        h = std::max<uint32_t>(8, static_cast<uint32_t>(h * scale));
    }
    D3D11_TEXTURE2D_DESC t{};
    t.Width = w;
    t.Height = h;
    t.MipLevels = t.ArraySize = 1;
    t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    t.SampleDesc.Count = 1;
    t.Usage = D3D11_USAGE_DEFAULT;
    t.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(m.device->CreateTexture2D(&t, nullptr, &m.windowTex)) ||
        FAILED(m.device->CreateRenderTargetView(m.windowTex.Get(), nullptr, &m.backbuffer))) {
        mirror_free_window_targets(m);
        return false;
    }
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (uint32_t i = 0; i < 2; ++i)
        if (FAILED(m.device->CreateTexture2D(&t, nullptr, &m.staging[i]))) {
            mirror_free_window_targets(m);
            return false;
        }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = static_cast<LONG>(w);
    bi.bmiHeader.biHeight = -static_cast<LONG>(h);  // top-down, as the texture
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    m.memDc = CreateCompatibleDC(nullptr);
    m.dib = m.memDc ? CreateDIBSection(m.memDc, &bi, DIB_RGB_COLORS, &m.dibBits, nullptr, 0) : nullptr;
    if (!m.dib || !m.dibBits) {
        logf("mirror: the window's GDI bitmap %ux%u couldn't be made (error %lu)", w, h, GetLastError());
        mirror_free_window_targets(m);
        return false;
    }
    m.oldBitmap = SelectObject(m.memDc, m.dib);
    std::memset(m.dibBits, 0, static_cast<size_t>(w) * h * 4);
    m.stagingNext = 0;
    m.windowW = w;
    m.windowH = h;
    logf("mirror: window pixels %ux%u (painted by GDI, so OBS Window Capture works on any capture method)", w, h);
    return true;
}

// Queues this frame's copy for readback and paints the previous one, if the GPU is done with it (never waits).
bool mirror_window_paint(Mirror& m) {
    const uint32_t now = m.stagingNext, previous = now ^ 1u;
    m.ctx->CopyResource(m.staging[now].Get(), m.windowTex.Get());
    m.ctx->Flush();  // on its way now, so it's done by the next frame's read
    m.stagingFull[now] = true;
    m.stagingNext = previous;
    if (!m.stagingFull[previous])
        return false;
    D3D11_MAPPED_SUBRESOURCE map{};
    const HRESULT hr = m.ctx->Map(m.staging[previous].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        // Still on the GPU: the next frame overwrites this slot, so drop it rather than stall the mirror.
        m.stagingFull[previous] = false;
        return false;
    }
    if (FAILED(hr))
        return false;
    const size_t row = static_cast<size_t>(m.windowW) * 4;
    auto* dst = static_cast<uint8_t*>(m.dibBits);
    const auto* src = static_cast<const uint8_t*>(map.pData);
    for (uint32_t y = 0; y < m.windowH; ++y)
        std::memcpy(dst + y * row, src + static_cast<size_t>(y) * map.RowPitch, row);
    m.ctx->Unmap(m.staging[previous].Get(), 0);
    m.stagingFull[previous] = false;
    GdiFlush();
    InvalidateRect(m.window, nullptr, FALSE);
    UpdateWindow(m.window);  // WM_PAINT now, on this thread
    return true;
}

bool mirror_make_feed(Mirror& m, uint32_t width) {
    const uint32_t height = mirror_feed_height(width, 16, 9);
    if (m.feed && m.feedW == width && m.feedH == height)
        return true;
    if (m.spoutFailed)
        return false;
    m.feedRtv.Reset();
    m.feed.Reset();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;  // a legacy handle: what Spout receivers open
    HRESULT hr = m.device->CreateTexture2D(&d, nullptr, &m.feed);
    ComPtr<IDXGIResource> shared;
    if (SUCCEEDED(hr))
        hr = m.feed.As(&shared);
    if (SUCCEEDED(hr))
        hr = shared->GetSharedHandle(&m.feedHandle);
    if (SUCCEEDED(hr))
        hr = m.device->CreateRenderTargetView(m.feed.Get(), nullptr, &m.feedRtv);
    if (FAILED(hr)) {
        logf("mirror: the Spout feed's texture (%ux%u) couldn't be made (0x%08lx): no Spout feed this session", width,
             height, static_cast<unsigned long>(hr));
        mirror_close_feed(m);
        m.spoutFailed = true;
        return false;
    }
    m.feedW = width;
    m.feedH = height;
    std::string error;
    if (m.spout.name().empty()) {
        if (!m.spout.start(kSpoutName, width, height, m.feedHandle, d.Format, error)) {
            logf("mirror: Spout sender couldn't start: %s", error.c_str());
            mirror_close_feed(m);
            m.spoutFailed = true;
            return false;
        }
        logf("mirror: Spout sender \"%s\" started, %ux%u BGRA8 (in OBS: Spout2 Capture, this sender)",
             m.spout.name().c_str(), width, height);
    } else {
        m.spout.update(width, height, m.feedHandle, d.Format);
        logf("mirror: Spout feed resized to %ux%u", width, height);
    }
    return true;
}

// `focus` (null: the base alone, as without a focus layer): kFocusShader's constants past its first 8 (mirror_focus_constants),
// the focus slot's view bound at t1 by the caller.
void mirror_draw(Mirror& m, ID3D11RenderTargetView* target, uint32_t tw, uint32_t th, bool letterbox, bool encode,
                 float u, float v, const float* focus = nullptr) {
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(tw), static_cast<float>(th), 0, 1};
    if (letterbox) {
        const float src = 16.0f / 9.0f, dst = static_cast<float>(tw) / th;  // the view is 16:9 in angle
        if (dst > src) {
            vp.Width = th * src;
            vp.TopLeftX = (tw - vp.Width) * 0.5f;
        } else {
            vp.Height = tw / src;
            vp.TopLeftY = (th - vp.Height) * 0.5f;
        }
        const float black[4] = {0, 0, 0, 1};
        m.ctx->ClearRenderTargetView(target, black);
    }
    if (focus) {
        float constants[kFocusConstants];
        std::memcpy(constants, focus, sizeof(constants));
        constants[0] = constants[1] = 0;
        constants[2] = u;
        constants[3] = v;
        constants[4] = encode ? 1.0f : 0.0f;
        m.ctx->UpdateSubresource(m.focusConstants.Get(), 0, nullptr, constants, 0, 0);
    } else {
        const float constants[8] = {0, 0, u, v, encode ? 1.0f : 0.0f, 0, 0, 0};  // the crop: the slot's top left u x v
        m.ctx->UpdateSubresource(m.constants.Get(), 0, nullptr, constants, 0, 0);
    }
    m.ctx->OMSetRenderTargets(1, &target, nullptr);
    m.ctx->RSSetViewports(1, &vp);
    m.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m.ctx->IASetInputLayout(nullptr);
    m.ctx->VSSetShader(m.vs.Get(), nullptr, 0);
    m.ctx->PSSetShader(focus ? m.psf.Get() : m.ps.Get(), nullptr, 0);
    m.ctx->PSSetConstantBuffers(0, 1, focus ? m.focusConstants.GetAddressOf() : m.constants.GetAddressOf());
    m.ctx->PSSetSamplers(0, 1, m.sampler.GetAddressOf());
    m.ctx->Draw(3, 0);
}

// kFocusShader's constants for a frame with a focus layer (`fm`), the base's crop and encode filled by mirror_draw.
// `baseLinear`: the base's samples are linear light (the output encodes them); the focus sample is brought into the
// base's space when its view format's differs (an sRGB chain over a UNORM one read as sRGB-encoded, or the reverse).
void mirror_focus_constants(const Mirror& m, const FrameMeta& fm, bool baseLinear, bool unormSrgb,
                            float (&c)[kFocusConstants]) {
    std::memset(c, 0, sizeof(c));
    const bool focusLinear = is_srgb(m.focusViewFormat) || is_float(m.focusViewFormat) || !unormSrgb;
    c[5] = fm.kind == FocusKind::Quad ? 2.0f : 1.0f;
    c[6] = static_cast<float>(fm.blend);
    c[7] = baseLinear == focusLinear ? 0.0f : baseLinear ? 2.0f : 1.0f;
    c[8] = fm.crop.l, c[9] = fm.crop.r, c[10] = fm.crop.u, c[11] = fm.crop.d;
    c[12] = fm.focusTan.l, c[13] = fm.focusTan.r, c[14] = fm.focusTan.u, c[15] = fm.focusTan.d;
    float su = 0, sv = 0;
    mirror_uv_extent(fm.focusW, fm.focusH, m.focusWidth, m.focusHeight, su, sv);
    c[16] = su, c[17] = sv;
    c[18] = m.focusWidth ? 0.5f / static_cast<float>(m.focusWidth) : 0.0f;
    c[19] = m.focusHeight ? 0.5f / static_cast<float>(m.focusHeight) : 0.0f;
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k)
            c[20 + r * 4 + k] = fm.rotation[r * 3 + k];
    const MirrorQuadInEye& q = fm.quad;
    c[32] = q.centre.x, c[33] = q.centre.y, c[34] = q.centre.z, c[35] = q.width;
    c[36] = q.right.x, c[37] = q.right.y, c[38] = q.right.z, c[39] = q.height;
    c[40] = q.up.x, c[41] = q.up.y, c[42] = q.up.z;
}

void mirror_stats(Mirror& m, int64_t now) {
    if (!m.statsAt) {
        m.statsAt = now;
        return;
    }
    if (now - m.statsAt < qpc_ms(kStatsMs))
        return;
    logf("mirror: mirror side, last %.0f s: %llu frames drawn, %llu newer than the last drawn but passed over (the "
         "window's monitor slower than the headset), %llu window paints (avg %.2f ms, max %.2f ms on the mirror thread: readback + GDI), "
         "%llu Spout frames, %llu with the focus layer stacked",
         ms_of(now - m.statsAt) / 1000.0, static_cast<unsigned long long>(m.drawn), static_cast<unsigned long long>(m.skipped),
         static_cast<unsigned long long>(m.presents), m.presents ? ms_of(m.presentTicks) / m.presents : 0.0,
         ms_of(m.presentMaxTicks), static_cast<unsigned long long>(m.spoutFrames),
         static_cast<unsigned long long>(m.focusDrawn));
    m.drawn = m.skipped = m.presents = m.spoutFrames = m.focusDrawn = 0;
    m.presentTicks = m.presentMaxTicks = 0;
    m.statsAt = now;
}

}  // namespace

void mirror_thread_main() {
    Mirror m;
    MirrorSettings s{}, logged{};
    bool first = true;
    int64_t settingsAt = 0;
    for (;;) {
        {
            std::lock_guard guard(mt.mutex);
            if (mt.stop)
                break;
        }
        MsgWaitForMultipleObjects(1, &frameEvent, FALSE, 100, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const int64_t now = qpc_now();
        if (now - settingsAt >= qpc_ms(kSettingsMs)) {
            settingsAt = now;
            s = read_mirror_settings(live.ini.c_str());
            eyeWanted.store(s.eye, std::memory_order_relaxed);
            fovWanted.store(s.fov, std::memory_order_relaxed);
            if (first || !(s == logged)) {
                logf("mirror: [mirror] enabled=%d window=%d spout=%d eye=%s fov=%d feed_width=%d unorm_srgb=%d%s",
                     s.on, s.window, s.spout, s.eye ? "right" : "left", s.fov, s.feedWidth, s.unormSrgb,
                     first ? " (at session start)" : " (changed live)");
                if (!s.window || !logged.window)
                    m.userClosed = false;  // turning the window off and on brings it back
                logged = s;
                first = false;
            }
        }
        if (!s.on) {
            wanted.store(false, std::memory_order_relaxed);
            if (m.device)
                mirror_close_device(m);
            continue;
        }
        if (!mirror_make_device(m)) {
            wanted.store(false, std::memory_order_relaxed);
            continue;
        }
        if (s.window && !m.userClosed)
            mirror_make_window(m);
        else if (m.window)
            mirror_close_window(m);
        if (!s.spout && m.feed)
            mirror_close_feed(m);
        const bool outputs = m.window || (s.spout && !m.spoutFailed);
        wanted.store(outputs, std::memory_order_relaxed);
        if (!outputs || !mirror_open_slots(m))
            continue;
        const uint64_t packed = latest.load(std::memory_order_acquire);
        const uint64_t v = packed >> 8;
        const uint32_t slot = static_cast<uint32_t>(packed & 0xff);
        if (v <= m.shown || slot >= kSlots)
            continue;
        if (m.shown)
            m.skipped += v - m.shown - 1;  // frames published while the mirror was busy (it shows only the newest)
        m.ctx->Wait(m.written.Get(), v);  // on the GPU: the game's copy of frame v done
        const bool encode = is_srgb(m.viewFormat) || is_float(m.viewFormat) || !s.unormSrgb;
        const uint32_t size = slotSize[slot].load(std::memory_order_relaxed);
        const float u = m.width ? std::min(1.0f, static_cast<float>(size >> 16) / m.width) : 1.0f;
        const float uv = m.height ? std::min(1.0f, static_cast<float>(size & 0xffff) / m.height) : 1.0f;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        // This frame's focus layer, if it had one (FrameMeta, written before the frame's fence signal): stacked over
        // the base by psf. None, or its slots not open: the base alone, exactly as without a focus layer.
        FrameMeta fm;
        {
            std::lock_guard guard(metaMutex);
            fm = meta[slot];
        }
        float focusConstants[kFocusConstants];
        const float* focus = nullptr;
        if (fm.hasFocus && fm.value == v && fm.focusSlot < kSlots && m.psf && mirror_open_focus_slots(m) &&
            fm.focusGeneration == m.focusGeneration) {
            mirror_focus_constants(m, fm, encode, s.unormSrgb != 0, focusConstants);
            focus = focusConstants;
            ++m.focusDrawn;
        }
        if (s.spout && mirror_make_feed(m, static_cast<uint32_t>(s.feedWidth))) {
            m.ctx->PSSetShaderResources(0, 1, m.srvs[slot].GetAddressOf());
            if (focus)
                m.ctx->PSSetShaderResources(1, 1, m.focusSrvs[fm.focusSlot].GetAddressOf());
            mirror_draw(m, m.feedRtv.Get(), m.feedW, m.feedH, false, encode, u, uv, focus);
            ++m.spoutFrames;
        }
        const bool toWindow = m.window && mirror_window_targets(m);
        if (toWindow) {
            m.ctx->PSSetShaderResources(0, 1, m.srvs[slot].GetAddressOf());
            if (focus)
                m.ctx->PSSetShaderResources(1, 1, m.focusSrvs[fm.focusSlot].GetAddressOf());
            mirror_draw(m, m.backbuffer.Get(), m.windowW, m.windowH, true, encode, u, uv, focus);
        }
        m.ctx->PSSetShaderResources(0, 1, &nullSrv);
        if (focus)
            m.ctx->PSSetShaderResources(1, 1, &nullSrv);
        m.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        m.ctx->Signal(m.readFence.Get(), v);  // the slot's free once this is reached
        m.ctx->Flush();
        m.shown = v;
        ++m.drawn;
        if (toWindow) {
            const int64_t before = qpc_now();
            const bool painted = mirror_window_paint(m);
            const int64_t took = qpc_now() - before;
            if (painted) {
                ++m.presents;
                m.presentTicks += took;
                m.presentMaxTicks = std::max(m.presentMaxTicks, took);
            }
        }
        mirror_stats(m, qpc_now());
    }
    wanted.store(false, std::memory_order_relaxed);
    mirror_close_device(m);
    mirrorForWindow = nullptr;
}

}  // namespace mirror_impl

}  // namespace simqvfr::layer
