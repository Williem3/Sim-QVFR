#pragma once
#include <d3d12.h>
#include <cstdint>
namespace fog_tail {
constexpr UINT N = 999424, End = 999904, Read = 606208, Write = 475136;
inline UINT limit(UINT n, UINT i, bool uav, UINT space, UINT base, UINT offset, UINT count) {
    if (base || (offset != 0 && offset != UINT_MAX)) return 0;
    if (count != 131072 && count != UINT_MAX) return 0;
    if (n == 3 && i == 2 && uav && space == 20) return End - Write;
    if (n == 22 && i == 8 && !uav && space == 2) return End - Read;
    return 0;
}
inline bool extend(D3D12_ROOT_PARAMETER1* params, UINT n, D3D12_DESCRIPTOR_RANGE1& scratch) {
    if (n != 3 && n != 22) return false;
    const UINT i = n == 3 ? 2 : 8;
    auto& t = params[i];
    if (t.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || t.DescriptorTable.NumDescriptorRanges != 1)
        return false;
    auto r = t.DescriptorTable.pDescriptorRanges[0];
    if (r.RangeType != (n == 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV)) return false;
    if (n == 3) {
        auto& input = params[1];
        if (params[0].ParameterType != D3D12_ROOT_PARAMETER_TYPE_CBV || params[0].Descriptor.ShaderRegister ||
            params[0].Descriptor.RegisterSpace || input.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
            input.DescriptorTable.NumDescriptorRanges != 1)
            return false;
        auto sr = input.DescriptorTable.pDescriptorRanges[0];
        if (sr.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || sr.RegisterSpace != 2 || sr.BaseShaderRegister ||
            (sr.NumDescriptors != 131072 && sr.NumDescriptors != UINT_MAX))
            return false;
    }
    const auto bound = limit(n, i, n == 3, r.RegisterSpace, r.BaseShaderRegister, r.OffsetInDescriptorsFromTableStart,
                             r.NumDescriptors);
    if (!bound || r.NumDescriptors == UINT_MAX) return false;
    scratch = r;
    scratch.NumDescriptors = bound;
    // Other slots inside the enlarged span belong to the game, which may update them.
    scratch.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    t.DescriptorTable.pDescriptorRanges = &scratch;
    return true;
}
}  // namespace fog_tail
namespace fog_tail {
inline constexpr GUID tag = {0x967129c9, 0x44c8, 0x46e5, {0xa3, 0x41, 0x5c, 0xc4, 0xb5, 0x39, 0x8d, 0x1c}};
inline void certify(ID3D12RootSignature* rs, const void* bytes, size_t len, UINT n) {
    if (!rs || (n != 3 && n != 22)) return;
    ID3D12VersionedRootSignatureDeserializer* reader = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(bytes, len, IID_PPV_ARGS(&reader)))) return;
    const auto* doc = reader->GetUnconvertedRootSignatureDesc();
    const UINT at = n == 3 ? 2 : 8;
    UINT limit = 0;
    if (doc && doc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 && doc->Desc_1_1.NumParameters > n) {
        const auto& p = doc->Desc_1_1.pParameters[at];
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
            p.DescriptorTable.NumDescriptorRanges == 1) {
            const auto& r = p.DescriptorTable.pDescriptorRanges[0];
            const UINT bound = End - (n == 3 ? Write : Read);
            if (r.RangeType == (n == 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV) &&
                r.RegisterSpace == (n == 3 ? 20u : 2u) && !r.BaseShaderRegister &&
                (r.OffsetInDescriptorsFromTableStart == 0 || r.OffsetInDescriptorsFromTableStart == UINT_MAX) &&
                (r.NumDescriptors == bound || r.NumDescriptors == UINT_MAX))
                limit = bound;
        }
    }
    reader->Release();
    if (limit) rs->SetPrivateData(tag, sizeof(limit), &limit);
}
inline bool certified(ID3D12RootSignature* r, bool write) {
    UINT bound = 0, size = sizeof(bound);
    return r && SUCCEEDED(r->GetPrivateData(tag, &size, &bound)) && size == sizeof(bound) &&
           bound == End - (write ? Write : Read);
}
}  // namespace fog_tail
