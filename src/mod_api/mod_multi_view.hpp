// SPDX-License-Identifier: MIT. Part of the Sim-QVFR mod SDK (its LICENSE); the rest of Sim-QVFR is PolyForm
// Noncommercial 1.0.0. Copyright (c) 2026 Williem3.
// Multi-view on D3D11 for a mod (AGENTS.md section 2, "Multi-view from the SDK"): what the core's multi-view shader
// service (SqvfrHost::multi_view_shaders_*) leaves on the game's own D3D11 objects, and the one constant buffer its
// twins read. Header-only and outside the ABI's tables: these are D3D11 private-data names and a constant buffer
// layout, the same in every Sim-QVFR that has the service. Nothing here is any game's.
//
// With the service installed (multi_view_shaders_install with attachTwins 1, before the game makes its device), every
// vertex shader the game creates carries its twins as private data, and every input layout its kind:
//
//   ID3D11VertexShader* twin = nullptr; UINT size = sizeof(twin);
//   if (SUCCEEDED(gameShader->GetPrivateData(sqvfr::kMultiViewTwin, &size, &twin)) && twin) { ...; twin->Release(); }
//
// (GetPrivateData of an interface hands it over with a reference: Release it, or keep it in a ComPtr.) A twin draws the
// game's view as view 0, unchanged, and a second view whose clip position is the game's remapped in x and y:
//
//   second = (a * x + b * w, c * y + d * w, z, w)
//
// with (a, b, c, d) the first vector of the vertex stage's constant buffer in slot kMultiViewRemapSlot, which the mod
// binds (multi_view_remap below makes it from the eye's and the focus view's edges). So the second view shares its
// eye's camera and differs only in the projection's scale and offset: the focus view. View 0 goes to viewport 0 and
// view 1 to viewport 1 of the bound target: set two viewports (the eye's outer view, its focus view: host->view_rect).
#pragma once

#include <guiddef.h>

#include <cstdint>

namespace sqvfr {

// On a game ID3D11VertexShader or ID3D11PixelShader, with the service installed with nameShaders 1: its DXBC checksum,
// 16 bytes (four little-endian words from offset 4 of its bytecode: what RenderDoc shows as the shader hash). The core
// names the shaders; which one is which is the mod's own list (bindings first, checksums as the fast path; the LMU mod's
// games/lmu/yebis_shaders.h is the worked example). Since 2.0.2; an older core names them only for its own LMU mod.
//
//   uint32_t c[4]; UINT size = sizeof(c);
//   if (SUCCEEDED(gameShader->GetPrivateData(sqvfr::kShaderChecksum, &size, c)) && size == sizeof(c)) { ... }
inline constexpr GUID kShaderChecksum = {0x7a2e9c43, 0x51d0, 0x4b8f, {0xa6, 0x3c, 0x0e, 0x94, 0x2b, 0x7f, 0x18, 0xc5}};
// On a game ID3D11VertexShader: its twin for NVIDIA's multi-view (an ID3D11VertexShader; draw with it between
// host->nvapi_set_two_views(context, 1, 1, 0) and (context, 0, 1, 0)). None: the shader couldn't be converted (the
// log's "no ... twin" line says why), and its draws show in the eye alone.
inline constexpr GUID kMultiViewTwin = {0x6d1c4a52, 0x3b8e, 0x4f61, {0x9a, 0x27, 0x5e, 0x10, 0xc3, 0x7b, 0x44, 0xd9}};
// On a game ID3D11VertexShader: its twin for instancing, any D3D11.3 GPU (an ID3D11VertexShader). Draw every draw with
// twice its instances (a draw without instances as an instanced one with 2): the twin takes the view from
// SV_InstanceID & 1 and gives the game's own code SV_InstanceID >> 1.
inline constexpr GUID kMultiViewInstancedTwin = {0x2f7c9e14, 0x58a1, 0x4b3d, {0x8e, 0x06, 0xc1, 0x9d, 0x4a, 0x72, 0x35, 0xb0}};
// On a game ID3D11InputLayout with per-instance data: its twin with every per-instance step rate doubled (an
// ID3D11InputLayout), to bind with the instanced twin so each pair of instances reads one instance's data.
inline constexpr GUID kMultiViewInstancedLayout = {0x91e3b6d0, 0x7c42, 0x4e85, {0xa3, 0x5f, 0x0d, 0x28, 0xe6, 0x19, 0xbc, 0x47}};
// On every game ID3D11InputLayout the service saw made: its kind (a UINT, below). Not there: the layout was made before
// the service hooked the device, and its kind isn't known (draw that draw for the eye alone).
inline constexpr GUID kMultiViewLayoutKind = {0x4c27a9e1, 0xd36b, 0x4f05, {0x8a, 0x71, 0x2e, 0xb4, 0x90, 0x5d, 0x13, 0xc8}};
inline constexpr std::uint32_t kMultiViewLayoutPerVertex = 1;    // no per-instance data: the layout as it is
inline constexpr std::uint32_t kMultiViewLayoutPerInstance = 2;  // per-instance data: bind kMultiViewInstancedLayout's twin

// The vertex stage's constant buffer slot the twins read the remap from. A game that binds its own buffer there in an
// eye pass: keep what it bound (VSGetConstantBuffers) and put it back after each of your draws.
inline constexpr std::uint32_t kMultiViewRemapSlot = 13;

// That buffer's contents (16 bytes; make the buffer 16 bytes, D3D11_BIND_CONSTANT_BUFFER).
struct MultiViewRemap {
    float a = 1, b = 0, c = 1, d = 0;
};

// The remap that takes an eye's clip position to its focus view's, from their edges as tangents in the order left,
// right, up, down (SqvfrViews4Frame's outerTan and focusTan: record the same edges you draw with).
inline MultiViewRemap multi_view_remap(const float (&eye)[4], const float (&focus)[4]) {
    MultiViewRemap r;
    const float w = focus[1] - focus[0], h = focus[2] - focus[3];
    if (!(w > 0) || !(h > 0))
        return r;
    r.a = (eye[1] - eye[0]) / w;
    r.b = ((eye[0] + eye[1]) - (focus[0] + focus[1])) / w;
    r.c = (eye[2] - eye[3]) / h;
    r.d = ((eye[3] + eye[2]) - (focus[3] + focus[2])) / h;
    return r;
}

}  // namespace sqvfr
