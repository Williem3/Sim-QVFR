// Native D3D12 geometric motion vectors + hybrid optical flow (SDK-level service behind SqvfrHost::vectors_make with
// api = 1, and consumed directly by engine/d3d12_multiview for ACE MSAA/FSR).
//
// Pipeline:
//   1. Geometric Vectors (CS): reprojects depth through now/before cameras (double-precision relative matrix on CPU so
//      10 km scenes keep full precision) + optional headBox protection -> R16G16_FLOAT motion + R32_FLOAT depth.
//   2. Hybrid Optical Flow (eyes / view 0-1, half-res luma):
//      - Backend A: Native NVOFA D3D12 (nvOpticalFlowD3D12.h / nvofapi64.dll, runtime-loaded, zero static link).
//      - Backend B: Vendor-neutral D3D12 compute flow (hint-centered coarse-to-fine SAD block search, runs on AMD/Intel
//        and WARP with zero extra DLLs).
//   3. Hybrid Merge (CS): keeps geometric vectors in headBox, outside [nearM, farM], and on high-cost/flat blocks;
//      overrides with optical flow only where |flow - geom| > thresholdPx. Focus views (view 2-3) sample their eye's
//      flow grid through their clip remap (no second flow run).
#pragma once

#include <cstdint>

#include "../mod_api/mod_api.h"

struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;

namespace simqvfr::d3d12_vectors {

enum class FlowBackend { Auto, Nvofa, Compute, Off };

// [experiment] vectors_flow_backend=auto|nvofa|compute|off (default Auto).
void configure_flow_backend(FlowBackend backend);
FlowBackend configured_flow_backend();
FlowBackend parse_flow_backend(const wchar_t* text);
const char* flow_backend_name(FlowBackend backend);

// Optional command queue registration (for NVOFA D3D12 GPU fence sync; when null, compute fallback runs inline on the
// caller's command list).
void set_queue(ID3D12CommandQueue* queue);

// SqvfrHost::vectors_make for api == 1 (D3D12). `cmdListPtr` is ID3D12GraphicsCommandList*.
// Returns 1 on success, 0 on refusal/failure (reason logged once).
// `frame`, `serial`: the core's frame counter and the eyes' pose sample at the call (the moving volumes' frame before's
// rules, engine/d3d12_volumes.h); the volumes are drawn onto the vectors after the geometric pass, before the flow.
int32_t make(const char* modId, void* cmdListPtr, const SqvfrVectorsView& in, SqvfrVectorsOut* out,
             unsigned long long frame = 0, unsigned long long serial = 0);

// Total GPU bytes currently allocated by this service (for VRAM guard accounting).
uint64_t vram_bytes();
// Drops all cached GPU resources (e.g. when VRAM guard sheds or at session end).
void shed_memory();
void session_ended();

// Offline WARP gate: verifies D3D12 geometric vectors (precision at 10 km, headBox, focus remap) and hybrid optical flow
// (static background + cockpit headBox + moving textured car, zero D3D12 barrier/validation errors).
bool selftest_warp();

}  // namespace simqvfr::d3d12_vectors
