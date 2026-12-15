// [experiment] shader_dump=1 (a diagnostic, Detailed logs launches only; default 0): each distinct vertex and pixel shader
// a game makes a graphics pipeline with, saved once to logs\shaders\<hash>.dxil, so the DXIL rewrites (dxil_rewrite.h)
// can be tried offline on a game's own shaders (tests/dxil_rewrite_test.cpp --corpus). The file name is the container's
// own hash (bytes 4-19), or an FNV-1a of its bytes when that is zero or the BYPASS value. Game-agnostic: any D3D12
// pipeline hook (CreateGraphicsPipelineState, CreatePipelineState's stream, a pipeline library's loads) calls
// shader_dump_note with the description's shaders. The dumps are local diagnostics: never published.
#pragma once

#include <cstddef>

namespace simqvfr {

// Reads [experiment] shader_dump from `ini`; on only when debug logs are on. Logs its decision once.
void shader_dump_start(const wchar_t* ini);
bool shader_dump_on();
// stage: "vs" or "ps". Saves the container the first time its hash is seen (one log line per file).
void shader_dump_note(const char* stage, const void* bytecode, size_t size);

}  // namespace simqvfr
