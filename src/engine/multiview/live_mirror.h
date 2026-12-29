// What other files use from live_mirror.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

// [experiment] ace_multiview_live_mirror_fix (live, 1 by default).
extern std::atomic<bool> liveMirrorFix;
// For a mod that opted in (Options::liveMirror), while live: the game's whole copy of a submitted swapchain image into
// a texture of that size (its desktop mirror) replaced in `l` by our pass, the image's region stretched over the
// whole. True: done (the game's copy not issued); false: the game's copy goes as given (each reason said once).
bool live_mirror_copy(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);

// The region each swapchain image is written with: a draw into it (`chainTarget`, the first render target bound) or a
// copy into it records the writing list's region and the frame (submitted_image_region; the mirror fix's source).
ID3D12Resource* live_chain_target(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts);
void live_image_written(List* l, ListState& s, ID3D12Resource* image);
void live_image_copied(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst,
                       const D3D12_TEXTURE_COPY_LOCATION* src);
struct LiveImageRegion {
    LiveEyes le;  // (the launch size: le.w, le.h 0)
    uint64_t frame = 0;
    bool latched = true;  // (false: written by a list whose region isn't known: le not taken for the launch size)
};
bool live_image_region(const void* image, LiveImageRegion& out);  // (this frame or the last only)
// The live size each swapchain image's final pass was drawn at (the layer's uncomposed frames: image_live_tag), apart
// from the mirror fix: the final pass's list's own region, set before its post work, only when the frame's eye passes
// were scaled (else the launch size). Trusted only from that pass to the image's next acquire (image_tag_acquired);
// a further full-screen pass in the same acquire keeps a live tag; a launch-size draw over an older one, a clear, a
// copy or a resolve into the image leaves it untrusted (the old behaviour).
void live_final_tag(ListState& s);
void live_image_whole(List* l, ListState& s, ID3D12Resource* image);
void live_image_copied_tag(List* l, ListState& s, const D3D12_TEXTURE_COPY_LOCATION* dst);
// A clear, a whole copy or a resolve into a swapchain image (`reason` a bit per kind, for its one line): its tag no
// longer trusted until its next final pass. A chain's images gone or made again: their tags forgotten.
void live_image_written_tag(ID3D12Resource* image, int reason, const char* what);
void live_tags_forget(const void* image);

// A list made inside a call into the runtime (runtime_call): never taken for the game's.
void live_mirror_list_made(const void* list);
bool presenter_call_now();  // inside the paced presenter's call into the runtime, on this thread
// The game's submissions: the lists that recorded our pass go to one queue only (two: the pass off for the session).
void live_mirror_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
// A session's device: our pass's objects of another device retired, the texture pair made again for the new session.
void live_mirror_reset_for(ID3D12Device* d);
// Each frame (frame(), with the engine's grave): the retired objects whose frames passed let go.
void live_mirror_frame();

}  // namespace impl
}  // namespace simqvfr::mv12
