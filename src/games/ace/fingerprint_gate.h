// The fingerprint gate of ACE's API path at run time (fingerprint.h says what each fingerprint is). One gate a process.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D12RootSignature;
struct ID3D12DescriptorHeap;

namespace simqvfr {

// At instance creation, before the eyes' sizes are given to ACE and before its single-pass stereo is written: exe and
// stereo_flag, the forced failure of [experiment] ace_fingerprint_fail, and a failure remembered for this exe from an
// earlier launch. False: the API path is off for this launch (`why`: the line naming the failed fingerprint).
bool ace_fingerprints_start(const wchar_t* ini, std::string* why = nullptr);
// The early hook on ID3D12Device::CreateRootSignature (an early device's vtable, shared with the device ACE makes
// next): every root signature ACE makes is read (scene_root_signature, pass_layout). Call after a true
// ace_fingerprints_start, before ACE makes its device.
void ace_fingerprints_early_hooks();
// A root signature made (the hook; tests call it with their own blobs): read and, if it looks like ACE's scene one,
// compared with it.
void ace_fingerprint_root_created(ID3D12RootSignature* root, const void* blob, size_t size);
// True while the API path may record ACE's lists and bind on its root signatures: every fingerprint so far OK. Cheap
// (one atomic load): the hooks ask at every list's Reset.
bool ace_fingerprints_open();
// True once any fingerprint failed (for good this session).
bool ace_fingerprints_closed();
// Whether `root` is one of ACE's root signatures that matched the scene layout (scene_root_signature): only under one of
// those is a list's table 18 taken as the bindless range. Lock-free (SetGraphicsRootDescriptorTable(18) asks).
bool ace_fingerprint_scene_root(ID3D12RootSignature* root);
// Before a pass of `kind` (replay_probe.cpp pso_kind) is captured or patched with `root` bound: pass_layout for that
// pair (checked once). False: the gate is closed (this one, or another, failed): the caller leaves the call as ACE
// made it.
bool ace_fingerprint_pass(int kind, ID3D12RootSignature* root);
// Once a frame from the replay's frame end, frames since its start: scene_root_signature not seen within a while fails.
void ace_fingerprints_frame_end(uint64_t framesSinceStart);
// True once after the gate closed while running (the layer's notice, from its frame thread).
bool ace_fingerprints_take_notice();

// Our own room in ACE's shader-visible heap (the early CreateDescriptorHeap hook): ACE's big CBV/SRV/UAV heap is made
// kAceRoomSlots larger than it asks for, and every 131,072-descriptor range in its root signatures runs to the heap's
// end, so our descriptors live past everything ACE hands out (before 2.0.1 they took the top of its bindless range and
// ACE reached them after a few loads: focus tiles off until a restart). The first index of the room in `heap`, 0 when
// that heap has none ([experiment] ace_bindless_room=0, a heap ACE didn't ask for, or the grown heap refused).
constexpr unsigned kAceRoomSlots = 256;  // our tile block (160) and fog UAVs (40), with spare
unsigned ace_bindless_room_first(ID3D12DescriptorHeap* heap);
// Whether ACE's 131,072-descriptor ranges were opened to the heap's end (every root signature made since the hook).
bool ace_bindless_room_ranges_open();

// Offline tests: a fresh gate, as after a start on a build `verified` or not, with exe and stereo_flag OK.
void ace_fingerprints_reset_for_tests(bool verified, int forced = -1);
// Offline tests: the gate open (the replay tests' WARP lists recorded as ACE's would be).
void ace_fingerprints_open_for_tests();

}  // namespace simqvfr
