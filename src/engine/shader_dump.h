// [experiment] shader_dump=1 (a diagnostic, Detailed logs launches only; default 0): each distinct vertex and pixel shader
// a game makes a graphics pipeline with, saved once to logs\shaders\<hash>.dxil, so the DXIL rewrites (dxil_rewrite.h)
// can be tried offline on a game's own shaders (tests/dxil_rewrite_test.cpp --corpus). The file name is the container's
// own hash (bytes 4-19), or an FNV-1a of its bytes when that is zero or the BYPASS value. Game-agnostic: any D3D12
// pipeline hook (CreateGraphicsPipelineState, CreatePipelineState's stream, a pipeline library's loads) calls
// shader_dump_note with the description's shaders. The dumps are local diagnostics: never published.
//
// With it on, the same run also logs the census the four-view route needs (shader_dump_pso / _target / _copy): each
// pipeline's shader pair and per-instance inputs, each render/depth target made (committed or placed: heap, offset),
// and each copy that touches one.
#pragma once

#include <windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace simqvfr {

// Reads [experiment] shader_dump from `ini`; on only when debug logs are on. Logs its decision once.
// `who`: which binary's copy (the core and a mod each compile this file: each switches its own on).
void shader_dump_start(const wchar_t* ini, const char* who = nullptr);
bool shader_dump_on();
// The tests: this module's copy on or off, whatever the log level.
void shader_dump_for_tests(bool dump);
// stage: "vs" or "ps". Saves the container the first time its hash is seen (one log line per file). Returns its file
// name (empty when off or unreadable).
std::string shader_dump_note(const char* stage, const void* bytecode, size_t size);
// A graphics pipeline made: "shader dump: pso P vs H ps H inputs N per-instance [SEMANTIC/step ...]".
void shader_dump_pso(const void* pso, const std::string& vs, const std::string& ps,
                     const D3D12_INPUT_LAYOUT_DESC* layout);
// A 2D texture made with ALLOW_RENDER_TARGET or ALLOW_DEPTH_STENCIL (others ignored); heap null for committed.
void shader_dump_target(const char* how, const void* resource, const D3D12_RESOURCE_DESC* desc, ID3D12Heap* heap,
                        uint64_t offset);
// A copy whose source or destination is such a texture (each pair once).
void shader_dump_copy(const char* what, ID3D12Resource* dst, ID3D12Resource* src);

}  // namespace simqvfr
