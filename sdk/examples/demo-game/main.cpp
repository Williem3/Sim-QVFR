// The SDK's demo game: a small OpenXR + D3D11 VR "game" of our own, so a mod author can try a whole mod (examples/demo-mod)
// on a game whose every line is open, before touching a real one. It renders like many real games do, and nothing in
// it knows about Sim-QVFR:
//   - one double-wide swapchain, the left eye in its left half and the right eye in its right half;
//   - the target cleared once a frame, then each eye's pass: one viewport (that eye's half), its view-projection in
//     vertex constant buffer slot b0, and one indexed draw per object (its world matrix and colour in b1);
//   - the projection built from the FOV xrLocateViews gives, so the eye's image covers exactly that FOV.
// Run it from the Sim-QVFR launcher once the demo mod is added (it adds this game), or on its own (no Sim-QVFR).
// The scene is placed in front of you where you look when it starts. R recentres it there again; Ctrl+Alt+Q (or the
// runtime ending the session, or Ctrl+C in its console) quits. Both keys work from any window: the launcher starts the
// game without a console of its own.
// What it saw (the views, their FOVs, the swapchain) goes to SqvfrDemoGame.log beside the exe every few seconds.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

#include "mini_loader.h"

using Microsoft::WRL::ComPtr;

namespace {

std::atomic<bool> quit{false};
BOOL WINAPI on_console(DWORD) {
    quit = true;
    return TRUE;
}

// The log: SqvfrDemoGame.log beside the exe (and the console, when there is one).
FILE* logFile = nullptr;
void say(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    std::printf("%s\n", line);
    if (logFile) {
        std::fprintf(logFile, "%s\n", line);
        std::fflush(logFile);
    }
}
void open_log() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (wchar_t* dot = wcsrchr(path, L'.'))
        wcscpy_s(dot, MAX_PATH - (dot - path), L".log");
    logFile = _wfopen(path, L"w");
}

#define CHECK(x)                                                    \
    do {                                                            \
        const XrResult r_ = (x);                                    \
        if (XR_FAILED(r_)) {                                        \
            say("demo game: %s failed (%d)", #x, static_cast<int>(r_)); \
            return 1;                                               \
        }                                                           \
    } while (0)

// A key pressed since the last look, from any window (GetAsyncKeyState).
bool pressed(int key) { return (GetAsyncKeyState(key) & 1) != 0; }

// ---- A little maths: row-major 4x4 matrices for column vectors (HLSL reads them row_major) ----
struct Mat {
    float m[4][4] = {};
};
Mat mul(const Mat& a, const Mat& b) {
    Mat r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k)
                r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
// OpenXR's asymmetric FOV, right-handed (-z forward), D3D depth 0 (near) to 1 (far).
Mat projection(const XrFovf& fov, float n, float f) {
    const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
    const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
    Mat p;
    p.m[0][0] = 2 / (r - l);
    p.m[0][2] = (r + l) / (r - l);
    p.m[1][1] = 2 / (u - d);
    p.m[1][2] = (u + d) / (u - d);
    p.m[2][2] = -f / (f - n);
    p.m[2][3] = -(f * n) / (f - n);
    p.m[3][2] = -1;
    return p;
}
// The inverse of the eye's pose: world to view.
Mat view_of(const XrPosef& pose) {
    const XrQuaternionf q = pose.orientation;
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    const float rot[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                             {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                             {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const float t[3] = {pose.position.x, pose.position.y, pose.position.z};
    Mat v;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j)
            v.m[i][j] = rot[j][i];  // the rotation's transpose
        v.m[i][3] = -(rot[0][i] * t[0] + rot[1][i] * t[1] + rot[2][i] * t[2]);
    }
    v.m[3][3] = 1;
    return v;
}
// The scene's anchor: where the head was (its position and its heading, yaw only) at the start or the last recentre.
// The scene is built around the anchor; this takes it into the LOCAL space the views are located in.
Mat anchor_of(const XrPosef& head) {
    const XrQuaternionf q = head.orientation;
    // The heading: the head's forward (-z) projected on the floor.
    const float fx = -(2 * (q.x * q.z + q.y * q.w)), fz = -(1 - 2 * (q.x * q.x + q.y * q.y));
    const float yaw = std::atan2(-fx, -fz);  // 0: looking down -z
    const float c = std::cos(yaw), s = std::sin(yaw);
    Mat a;
    a.m[0][0] = c;
    a.m[0][2] = s;
    a.m[1][1] = 1;
    a.m[2][0] = -s;
    a.m[2][2] = c;
    a.m[3][3] = 1;
    a.m[0][3] = head.position.x;
    a.m[1][3] = head.position.y;
    a.m[2][3] = head.position.z;
    return a;
}
Mat place(float x, float y, float z, float sx, float sy, float sz) {
    Mat m;
    m.m[0][0] = sx;
    m.m[1][1] = sy;
    m.m[2][2] = sz;
    m.m[3][3] = 1;
    m.m[0][3] = x;
    m.m[1][3] = y;
    m.m[2][3] = z;
    return m;
}

// ---- The scene: a floor and rows of coloured cubes, all one cube mesh ----
struct Vertex {
    float pos[3], normal[3];
};
struct Object {
    Mat world;
    float color[4];
};
struct PerObject {
    Mat world;
    float color[4];
};

const char* kShaders = R"(
cbuffer Camera : register(b0) { row_major float4x4 viewProj; };
cbuffer Object : register(b1) { row_major float4x4 world; float4 color; };
struct VsOut { float4 pos : SV_Position; float3 normal : NORMAL; };
VsOut vs(float3 pos : POSITION, float3 normal : NORMAL) {
    VsOut o;
    o.pos = mul(viewProj, mul(world, float4(pos, 1)));
    o.normal = normalize(mul((float3x3)world, normal));
    return o;
}
float4 ps(VsOut i) : SV_Target {
    const float light = 0.35 + 0.65 * saturate(dot(normalize(i.normal), normalize(float3(0.4, 1, 0.3))));
    return float4(color.rgb * light, 1);
}
)";

}  // namespace

int main() {
    SetConsoleCtrlHandler(on_console, TRUE);
    setvbuf(stdout, nullptr, _IONBF, 0);  // every line out at once, even when the launcher captures it
    open_log();
    say("Sim-QVFR SDK demo game: R recentres, Ctrl+Alt+Q quits.");

    // OpenXR: the loader, the instance (with D3D11), the system.
    mini_loader::Loader loader;
    std::string why;
    if (!loader.load(why)) {
        say("demo game: %s", why.c_str());
        return 1;
    }
    for (const mini_loader::Layer& layer : loader.layers())
        say("demo game: API layer %s", layer.name.c_str());
    if (loader.layers().empty())
        say("demo game: no API layer (not started from the Sim-QVFR launcher): the game runs without Sim-QVFR");
    const char* extensions[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strcpy(ici.applicationInfo.applicationName, "Sim-QVFR SDK demo game");
    ici.applicationInfo.applicationVersion = 1;
    std::strcpy(ici.applicationInfo.engineName, "none");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 1;
    ici.enabledExtensionNames = extensions;
    XrInstance instance = XR_NULL_HANDLE;
    CHECK(loader.create_instance(ici, instance));
#define XR(name) const auto name = loader.get<PFN_##name>(instance, #name)
    XR(xrGetSystem);
    XR(xrGetD3D11GraphicsRequirementsKHR);
    XR(xrCreateSession);
    XR(xrCreateReferenceSpace);
    XR(xrEnumerateViewConfigurationViews);
    XR(xrEnumerateSwapchainFormats);
    XR(xrCreateSwapchain);
    XR(xrEnumerateSwapchainImages);
    XR(xrPollEvent);
    XR(xrBeginSession);
    XR(xrEndSession);
    XR(xrWaitFrame);
    XR(xrBeginFrame);
    XR(xrEndFrame);
    XR(xrLocateViews);
    XR(xrLocateSpace);
    XR(xrAcquireSwapchainImage);
    XR(xrWaitSwapchainImage);
    XR(xrReleaseSwapchainImage);
    XR(xrDestroySwapchain);
    XR(xrDestroySpace);
    XR(xrDestroySession);
    XR(xrDestroyInstance);
#undef XR
    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    CHECK(xrGetSystem(instance, &sgi, &system));

    // D3D11 on the adapter the runtime asks for.
    XrGraphicsRequirementsD3D11KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    CHECK(xrGetD3D11GraphicsRequirementsKHR(instance, system, &requirements));
    ComPtr<IDXGIFactory1> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (std::memcmp(&desc.AdapterLuid, &requirements.adapterLuid, sizeof(LUID)) == 0)
            break;
        adapter.Reset();
    }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = requirements.minFeatureLevel > D3D_FEATURE_LEVEL_11_0 ? requirements.minFeatureLevel
                                                                                         : D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                 &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context))) {
        say("demo game: no D3D11 device");
        return 1;
    }

    // The session, the space, the views' size (Sim-QVFR may change it: the game takes what it is given).
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = system;
    XrSession session = XR_NULL_HANDLE;
    CHECK(xrCreateSession(instance, &sci, &session));
    XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1;
    XrSpace space = XR_NULL_HANDLE;
    CHECK(xrCreateReferenceSpace(session, &rsci, &space));
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;  // the head, for the anchor
    XrSpace head = XR_NULL_HANDLE;
    CHECK(xrCreateReferenceSpace(session, &rsci, &head));
    uint32_t viewCount = 0;
    XrViewConfigurationView configViews[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    CHECK(xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &viewCount,
                                            configViews));
    const int eyeW = static_cast<int>(configViews[0].recommendedImageRectWidth);
    const int eyeH = static_cast<int>(configViews[0].recommendedImageRectHeight);
    say("demo game: each eye %d x %d (recommended; the headset's own may differ: Sim-QVFR changes it), one double-wide "
        "swapchain %d x %d", eyeW, eyeH, 2 * eyeW, eyeH);

    // One double-wide swapchain, sRGB when the runtime has it.
    uint32_t formatCount = 0;
    xrEnumerateSwapchainFormats(session, 0, &formatCount, nullptr);
    std::vector<int64_t> formats(formatCount);
    xrEnumerateSwapchainFormats(session, formatCount, &formatCount, formats.data());
    int64_t format = formats.empty() ? DXGI_FORMAT_R8G8B8A8_UNORM : formats[0];
    for (int64_t f : formats)
        if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            format = f;
            break;
        }
    XrSwapchainCreateInfo scci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    scci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    scci.format = format;
    scci.sampleCount = 1;
    scci.width = static_cast<uint32_t>(2 * eyeW);
    scci.height = static_cast<uint32_t>(eyeH);
    scci.faceCount = scci.arraySize = scci.mipCount = 1;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    CHECK(xrCreateSwapchain(session, &scci, &swapchain));
    uint32_t imageCount = 0;
    xrEnumerateSwapchainImages(swapchain, 0, &imageCount, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    xrEnumerateSwapchainImages(swapchain, imageCount, &imageCount,
                               reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    std::vector<ComPtr<ID3D11RenderTargetView>> rtvs(imageCount);
    for (uint32_t i = 0; i < imageCount; ++i) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{static_cast<DXGI_FORMAT>(format), D3D11_RTV_DIMENSION_TEXTURE2D};
        device->CreateRenderTargetView(images[i].texture, &rd, &rtvs[i]);
    }
    D3D11_TEXTURE2D_DESC dd{static_cast<UINT>(2 * eyeW), static_cast<UINT>(eyeH), 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0},
                            D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL};
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    device->CreateTexture2D(&dd, nullptr, &depth);
    device->CreateDepthStencilView(depth.Get(), nullptr, &dsv);

    // The pipeline: the shaders, one cube mesh, two constant buffers.
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (FAILED(D3DCompile(kShaders, std::strlen(kShaders), "demo", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, &errors)) ||
        FAILED(D3DCompile(kShaders, std::strlen(kShaders), "demo", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, &errors))) {
        say("demo game: shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return 1;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);
    const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ComPtr<ID3D11InputLayout> layout;
    device->CreateInputLayout(elements, 2, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout);
    std::vector<Vertex> vertices;
    std::vector<uint16_t> indices;
    for (int face = 0; face < 6; ++face) {  // each face: its normal axis and sign, four corners
        const int axis = face / 2;
        const float sign = face % 2 ? -1.f : 1.f;
        const uint16_t base = static_cast<uint16_t>(vertices.size());
        for (int c = 0; c < 4; ++c) {
            Vertex v{};
            const float a = (c & 1) ? 0.5f : -0.5f, b = (c & 2) ? 0.5f : -0.5f;
            v.pos[axis] = 0.5f * sign;
            v.pos[(axis + 1) % 3] = a;
            v.pos[(axis + 2) % 3] = b;
            v.normal[axis] = sign;
            vertices.push_back(v);
        }
        const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
        for (int i = 0; i < 6; ++i)  // both windings drawn (culling off), so the order doesn't matter
            indices.push_back(static_cast<uint16_t>(base + quad[i]));
    }
    D3D11_BUFFER_DESC vbd{static_cast<UINT>(vertices.size() * sizeof(Vertex)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA vdata{vertices.data()};
    D3D11_BUFFER_DESC ibd{static_cast<UINT>(indices.size() * sizeof(uint16_t)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER};
    D3D11_SUBRESOURCE_DATA idata{indices.data()};
    ComPtr<ID3D11Buffer> vb, ib, camera, object;
    device->CreateBuffer(&vbd, &vdata, &vb);
    device->CreateBuffer(&ibd, &idata, &ib);
    D3D11_BUFFER_DESC cbd{sizeof(Mat), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
    device->CreateBuffer(&cbd, nullptr, &camera);
    cbd.ByteWidth = sizeof(PerObject);
    device->CreateBuffer(&cbd, nullptr, &object);
    D3D11_RASTERIZER_DESC rsd{D3D11_FILL_SOLID, D3D11_CULL_NONE};
    rsd.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> rasterizer;
    device->CreateRasterizerState(&rsd, &rasterizer);
    D3D11_DEPTH_STENCIL_DESC dsd{TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS};
    ComPtr<ID3D11DepthStencilState> depthState;
    device->CreateDepthStencilState(&dsd, &depthState);

    // Around the anchor (the head at the start): a floor 1.6 m below, rows of cubes from 2 m to 9 m ahead, a little
    // left and right, so a few are always in the middle of the view (where the focus box sits).
    std::vector<Object> scene;
    scene.push_back({place(0, -1.65f, -6, 20, 0.1f, 20), {0.35f, 0.38f, 0.42f, 1}});  // the floor
    for (int row = 0; row < 8; ++row)
        for (int col = -3; col <= 3; ++col) {
            const float hue = static_cast<float>((row * 3 + col + 30) % 6) / 6.f;
            const float color[4] = {0.5f + 0.5f * std::cos(6.283f * hue), 0.5f + 0.5f * std::cos(6.283f * (hue - 0.33f)),
                                    0.5f + 0.5f * std::cos(6.283f * (hue - 0.67f)), 1};
            Object o{place(col * 1.1f, -1.2f + 0.35f * (row % 3), -2.0f - row * 1.0f, 0.5f, 0.8f, 0.5f)};
            std::memcpy(o.color, color, sizeof(color));
            scene.push_back(o);
        }

    // The frame loop.
    bool running = false, anchored = false;
    Mat anchor = place(0, 0, 0, 1, 1, 1);  // the scene's frame in LOCAL space (anchor_of); none yet: LOCAL's own
    unsigned long long frames = 0;
    ULONGLONG lastReport = 0;
    while (!quit) {
        if (pressed('R')) {
            anchored = false;  // recentred at the next frame's head pose
            say("demo game: recentring");
        }
        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) && pressed('Q'))
            quit = true;
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto& changed = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
                if (changed.state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo sbi{XR_TYPE_SESSION_BEGIN_INFO};
                    sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    CHECK(xrBeginSession(session, &sbi));
                    running = true;
                } else if (changed.state == XR_SESSION_STATE_STOPPING) {
                    xrEndSession(session);
                    running = false;
                } else if (changed.state == XR_SESSION_STATE_EXITING || changed.state == XR_SESSION_STATE_LOSS_PENDING) {
                    quit = true;
                }
            } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                quit = true;
            } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                anchored = false;  // the runtime recentred (its own button): the scene follows
                say("demo game: the runtime moved the reference space: recentring");
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (!running) {
            Sleep(50);
            continue;
        }
        XrFrameState frame{XR_TYPE_FRAME_STATE};
        CHECK(xrWaitFrame(session, nullptr, &frame));
        CHECK(xrBeginFrame(session, nullptr));
        XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = frame.predictedDisplayTime;
        vli.space = space;
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t located = 0;
        const bool visible = frame.shouldRender && XR_SUCCEEDED(xrLocateViews(session, &vli, &viewState, 2, &located, views)) &&
                             (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
        if (visible && !anchored) {  // the scene placed where the head is and looks, now
            XrSpaceLocation where{XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(xrLocateSpace(head, space, frame.predictedDisplayTime, &where)) &&
                (where.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                anchor = anchor_of(where.pose);
                anchored = true;
                say("demo game: scene placed at the head (%.2f, %.2f, %.2f), facing where it looks",
                    where.pose.position.x, where.pose.position.y, where.pose.position.z);
            }
        }
        ++frames;
        const ULONGLONG now = GetTickCount64();
        if (visible && now - lastReport >= 5000) {  // what the game renders with, for the log
            lastReport = now;
            const float d = 57.2958f;
            say("demo game: frame %llu: %u views located; swapchain %d x %d, eye rects %d x %d at x=0 and x=%d", frames,
                located, 2 * eyeW, eyeH, eyeW, eyeH, eyeW);
            for (int e = 0; e < 2; ++e)
                say("demo game:   eye %d FOV left %.1f right %.1f up %.1f down %.1f deg, at (%.3f, %.3f, %.3f)", e,
                    views[e].fov.angleLeft * d, views[e].fov.angleRight * d, views[e].fov.angleUp * d,
                    views[e].fov.angleDown * d, views[e].pose.position.x, views[e].pose.position.y,
                    views[e].pose.position.z);
        }
        XrCompositionLayerProjectionView projected[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                         {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        if (visible) {
            uint32_t index = 0;
            CHECK(xrAcquireSwapchainImage(swapchain, nullptr, &index));
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = XR_INFINITE_DURATION;
            CHECK(xrWaitSwapchainImage(swapchain, &wait));
            // The whole target cleared once, then each eye's pass.
            const float sky[4] = {0.55f, 0.7f, 0.9f, 1};
            context->ClearRenderTargetView(rtvs[index].Get(), sky);
            context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
            ID3D11RenderTargetView* rtv = rtvs[index].Get();
            context->OMSetRenderTargets(1, &rtv, dsv.Get());
            context->OMSetDepthStencilState(depthState.Get(), 0);
            context->RSSetState(rasterizer.Get());
            context->IASetInputLayout(layout.Get());
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            const UINT stride = sizeof(Vertex), offset = 0;
            ID3D11Buffer* vbs = vb.Get();
            context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
            context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11Buffer* cbs[2] = {camera.Get(), object.Get()};
            context->VSSetConstantBuffers(0, 2, cbs);
            context->PSSetConstantBuffers(0, 2, cbs);
            for (int eye = 0; eye < 2; ++eye) {
                const D3D11_VIEWPORT viewport{static_cast<float>(eye * eyeW), 0, static_cast<float>(eyeW),
                                              static_cast<float>(eyeH), 0, 1};
                context->RSSetViewports(1, &viewport);
                const Mat viewProj = mul(mul(projection(views[eye].fov, 0.05f, 100), view_of(views[eye].pose)), anchor);
                D3D11_MAPPED_SUBRESOURCE mapped{};
                context->Map(camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
                std::memcpy(mapped.pData, &viewProj, sizeof(viewProj));
                context->Unmap(camera.Get(), 0);
                for (const Object& o : scene) {
                    context->Map(object.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
                    PerObject po{o.world};
                    std::memcpy(po.color, o.color, sizeof(po.color));
                    std::memcpy(mapped.pData, &po, sizeof(po));
                    context->Unmap(object.Get(), 0);
                    context->DrawIndexed(static_cast<UINT>(indices.size()), 0, 0);
                }
                projected[eye].pose = views[eye].pose;
                projected[eye].fov = views[eye].fov;
                projected[eye].subImage.swapchain = swapchain;
                projected[eye].subImage.imageRect = {{eye * eyeW, 0}, {eyeW, eyeH}};
            }
            CHECK(xrReleaseSwapchainImage(swapchain, nullptr));
        }
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = space;
        layer.viewCount = 2;
        layer.views = projected;
        const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer)};
        XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
        fei.displayTime = frame.predictedDisplayTime;
        fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fei.layerCount = visible ? 1 : 0;
        fei.layers = layers;
        CHECK(xrEndFrame(session, &fei));
    }
    xrDestroySwapchain(swapchain);
    xrDestroySpace(head);
    xrDestroySpace(space);
    xrDestroySession(session);
    xrDestroyInstance(instance);
    say("demo game: bye");
    return 0;
}
