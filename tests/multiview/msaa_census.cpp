// The live census under the mod's hold with a multisampled room read (the four views under ACE's MSAA): the census
// still judges and names a dispatch with no rule, with the sample counts of what it reads.
#include "multiview/msaa_census.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// A dispatch with no rule that reads a 4x multisampled atlas-size room (Texture2DMS) and writes a 40x24 texture outside
// the rooms, run while the mod holds the periphery at 50% (ACE's MSAA hold): census off, nothing named (the control);
// on, named as one that would hold, its "census: samples:" line saying it reads a multisampled texture; the hold the
// mod's, its output as the game's.
constexpr char kMsaaRead[] = R"(
Texture2DMS<float4> ms : register(t0);
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    dst[id] = float4(0.75, 0.125, 0.5, 1.0) + (ms.Load(int2(id), 0).r > 2.0 ? 1.0 : 0.0);  // (unorm: never > 1)
})";
void msaa_census_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    constexpr UINT kW = 40, kH = 24;
    const int logAt = log_print("d3d12 multiview: live eyes", 1 << 30);
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{DXGI_FORMAT_R8G8B8A8_UNORM, 4};
    if (FAILED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) ||
        !q.NumQualityLevels) {
        std::puts("note 4x MSAA of RGBA8 not offered here: the census under an MSAA hold skipped");
        return;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = {2, ranges};
    const std::vector<uint8_t> rootBlob = serialize({1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kMsaaRead, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    const uint64_t hash = mv::live_hash(cs.data(), cs.size());
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC md{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R8G8B8A8_UNORM,
                           {4, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> ms, out;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      nullptr, IID_PPV_ARGS(&ms));
    D3D12_RESOURCE_DESC od = md;
    od.Width = kW, od.Height = kH, od.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    od.SampleDesc = {1, 0};
    od.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&out));
    const bool made = ms && out && mv::is_room(ms.Get()) && !mv::is_room(out.Get());
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateShaderResourceView(ms.Get(), &sv, cpu);
    cpu.ptr += step;
    r.device->CreateUnorderedAccessView(out.Get(), nullptr, &uv, cpu);
    auto pass = [&]() {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(kW / 8, kH / 8, 1);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto wrong_out = [&]() {
        const std::vector<float> px = read_slice(r, out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int wrong = 0;
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                const float* c = &px[(y * kAtlasW + x) * 4];  // (read_slice's rows: the atlas's pitch)
                wrong += c[0] == 0.75f && c[1] == 0.125f && c[2] == 0.5f ? 0 : 1;
            }
        return wrong;
    };
    mv::LiveRule other;  // (rules given, none for this shader)
    other.stage = mv::kLiveStageCs;
    other.shader = 0x9abc;
    other.rows = 1;
    mv::set_live_constants({other});
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    mv::set_stages(mv::kStagePost, true);
    mv::set_eye_region(0.5, 0.5, true);  // (the mod holds the periphery: ACE's MSAA hold)
    char hneedle[64], sneedle[64];
    std::snprintf(hneedle, sizeof(hneedle), "census: would hold: cs %016llx", static_cast<unsigned long long>(hash));
    std::snprintf(sneedle, sizeof(sneedle), "census: samples: cs %016llx", static_cast<unsigned long long>(hash));
    mv::set_live_census(false);
    for (int i = 0; i < 2; ++i) {
        mv::frame_from(g, 3.0, 0);
        pass();
    }
    const bool offNamed = !log_last_here(hneedle).empty() || !log_last_here(sneedle).empty();
    mv::set_live_census(true);
    for (int i = 0; i < 2; ++i) {
        mv::frame_from(g, 3.0, 0);
        pass();
    }
    mv::frame_from(g, 3.0, 0);
    mv::set_live_census(false);
    const std::string held = log_last_here(hneedle), samples = log_last_here(sneedle);
    const mv::LiveEyesState st = mv::live_eyes_state();
    const int wrong = wrong_out();
    const bool namedHold = !held.empty();
    const bool namedMs = samples.find("reads a multisampled texture=1") != std::string::npos &&
                         samples.find("4 sample(s) (a room)") != std::string::npos &&
                         samples.find("40x24x1 fmt 2, 1 sample(s)") != std::string::npos;
    const bool ok = made && namedHold && namedMs && wrong == 0 && st.hold != 0 && !offNamed &&
                    errors("live census under an MSAA hold") == 0;
    std::printf(
        "d3d12 multiview gate msaa live-census: the mod's hold at 50%% (hold %d), census on: would hold named=%d, "
        "samples named with a multisampled read=%d, output wrong=%d -> %s\n",
        st.hold, namedHold ? 1 : 0, namedMs ? 1 : 0, wrong, ok ? "PASS" : "CHECK");
    check(ok, "live census: under the mod's hold a dispatch reading a multisampled room named, nothing drawn changed");
    std::printf("d3d12 multiview gate msaa live-census control: the census off, named=%d -> %s\n", offNamed ? 1 : 0,
                !offNamed ? "FAIL as it must" : "CHECK");
    check(!offNamed, "live census: the control: off, nothing named under the hold");
    if (!ok) log_print("d3d12 multiview: live eyes", logAt);
    mv::set_stages(0, true);
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

// Pipeline A made with the stages on (its shader's hash kept by address), released; pipelines B made with the stages
// and census off until one gets A's address: the logs' hash for it is B's or none, never A's. Control: the entry left
// as before (A's hash named for B). The msaa census gate above met that once: an earlier shader's threads named.
void pipeline_entry_gate(Run& r) {
    constexpr char kA[] = R"(RWTexture2D<float4> o : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) { o[id] = float4(1, 0, 0, 1); })";
    constexpr char kB[] = R"(RWTexture2D<float4> o : register(u0);
[numthreads(4, 4, 1)] void main(uint2 id : SV_DispatchThreadID) { o[id] = float4(0, 1, 0, 1); })";
    std::string err;
    const auto a = dxil::compile_hlsl(kA, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const auto b = dxil::compile_hlsl(kB, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = {1, &range};
    const std::vector<uint8_t> blob = serialize({1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root));
    auto make = [&](const std::vector<uint8_t>& cs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.CS = {cs.data(), cs.size()};
        ComPtr<ID3D12PipelineState> pso;
        r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        return pso;
    };
    // 1: B at A's address named by its own hash or none; 0: by A's; -1: no address reused in 64 pipelines
    auto attempt = [&](bool control) {
        mv::pipeline_forget_off_for_tests(control);
        mv::set_stages(mv::kStagePost, true);
        ComPtr<ID3D12PipelineState> first = make(a);
        void* const at = first.Get();
        const uint64_t ha = mv::pipeline_hashes_for_tests(at).first;
        first.Reset();
        mv::set_stages(0, true);
        int result = -1;
        for (int k = 0; k < 64 && result < 0; ++k) {
            ComPtr<ID3D12PipelineState> second = make(b);
            if (second.Get() == at) result = ha != 0 && mv::pipeline_hashes_for_tests(at).first == ha ? 0 : 1;
        }
        mv::pipeline_forget_off_for_tests(false);
        return result;
    };
    const int now = attempt(false), old = attempt(true);
    if (now < 0 || old < 0) {
        std::printf("note no pipeline made at a released one's address in 64 tries: the stale-entry gate not run\n");
        return;
    }
    std::printf(
        "d3d12 multiview gate pipeline entry: a pipeline at a released one's address named by its own hash "
        "or none=%d -> %s\n",
        now, now == 1 ? "PASS" : "CHECK (the released one's hash named for it)");
    check(now == 1, "pipelines: one made at a released one's address never takes its shader's hash");
    std::printf(
        "d3d12 multiview gate pipeline entry control: the entry left as before, the released one's hash "
        "named=%d -> %s\n",
        old == 0 ? 1 : 0, old == 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
    check(old == 0, "pipelines: the control names the released one's hash");
}

void library_compute_gate(Run& r) {
    constexpr char kCs[] = R"(RWTexture2D<float4> o : register(u0);
[numthreads(4, 2, 1)] void main(uint2 id : SV_DispatchThreadID) { o[id] = float4(0, 0, 1, 1); })";
    std::string err;
    const auto cs = dxil::compile_hlsl(kCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = {1, &range};
    const std::vector<uint8_t> blob = serialize({1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root));
    struct Stream {
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t0 = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
        ID3D12RootSignature* root = nullptr;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t1 = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
        D3D12_SHADER_BYTECODE cs{};
    } st;
    st.root = root.Get(), st.cs = {cs.data(), cs.size()};
    const D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof(st), &st};
    ComPtr<ID3D12Device2> d2;
    ComPtr<ID3D12Device1> d1;
    ComPtr<ID3D12PipelineLibrary> lib;
    ComPtr<ID3D12PipelineLibrary1> lib1;
    ComPtr<ID3D12PipelineState> made;
    if (FAILED(r.device.As(&d2)) || FAILED(r.device.As(&d1)) ||
        FAILED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib))) || FAILED(lib.As(&lib1)) ||
        FAILED(d2->CreatePipelineState(&sd, IID_PPV_ARGS(&made))) || FAILED(lib->StorePipeline(L"cs", made.Get()))) {
        std::printf("note no pipeline library here: the library compute load gate not run\n");
        return;
    }
    uint64_t h = 14695981039346656037ull;  // (the hash the logs name a compute pipeline by)
    for (const uint8_t b : cs) h = (h ^ b) * 1099511628211ull;
    mv::set_stages(mv::kStagePost, true);  // (as in a game: the compute records kept)
    auto load = [&](bool control) {
        mv::library_compute_off_for_tests(control);
        ComPtr<ID3D12PipelineState> p;
        const bool ok = SUCCEEDED(lib1->LoadPipeline(L"cs", &sd, IID_PPV_ARGS(&p)));
        mv::library_compute_off_for_tests(false);
        const uint32_t threads = ok ? mv::compute_threads_for_tests(p.Get()) : 0;
        const uint64_t named = ok ? mv::pipeline_hashes_for_tests(p.Get()).first : 0;
        return std::pair<uint32_t, uint64_t>{threads, named};
    };
    const auto now = load(false), old = load(true);
    mv::set_stages(0, true);
    const bool ok = now.first == 40201 && now.second == h;
    std::printf("d3d12 multiview gate library compute load: threads %u (40201: 4x2x1), named by its shader %d -> %s\n",
                now.first, now.second == h ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "pipelines: a compute pipeline loaded from a pipeline library is noted as a made one");
    const bool caught = old.first != 40201 || old.second != h;
    std::printf(
        "d3d12 multiview gate library compute load control: not noted (as before), threads %u, named %d -> "
        "%s\n",
        old.first, old.second == h ? 1 : 0, caught ? "FAIL as it must" : "CHECK (the control didn't fail)");
    check(caught, "pipelines: the control doesn't know the loaded pipeline");
}

}  // namespace mv12test
