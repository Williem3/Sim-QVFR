// The fingerprint gate of ACE's API path at run time (fingerprint.h says what each fingerprint is). One gate a process.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D12RootSignature;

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
// pair (checked once). False: the gate is closed (this one, or another, failed) or the kind is quarantined: the caller
// leaves the call as ACE made it.
bool ace_fingerprint_pass(int kind, ID3D12RootSignature* root);
// As ace_fingerprint_pass, for a kind labelled from the pipeline's name earlier (cached by its address). On a mismatch,
// `name_kind(ctx)` reads the pipeline's name again: when it no longer names `kind` (the game made another pipeline at
// a freed one's address), that is no failure: `kind` becomes the name's kind, which is checked instead.
bool ace_fingerprint_pass_labelled(int& kind, ID3D12RootSignature* root, int (*name_kind)(void* ctx), void* ctx);
// Both above: a mismatch quarantines the pass kind for the session (fingerprint.h pass_optional): an optional kind is
// refused (its step left as ACE made it) with the gate still open; a must-have kind fails pass_layout.
// A pipeline labelled `kind` for the first time (a reload makes new ones): a quarantined kind is checked again.
void ace_fingerprint_pass_new_pipeline(int kind);
// pass_constants (replay_const_dump.cpp): ACE's pass constants read back from the first stereo scene list, `ok` when
// they are in the row layout in use (`why`: what was checked, and what didn't match).
void ace_fingerprint_pass_constants(bool ok, const std::string& why);
// A diagnostic: `root`'s layout as read at its creation (each parameter's kind; a table's ranges: type, count, register,
// space), logged with `label`. Nothing when it was made before the hook.
void ace_fingerprint_log_root(ID3D12RootSignature* root, const char* label);
// The same layout as text (" [0] CBV [1] CBV ..."); "" when it was made before the hook.
std::string ace_fingerprint_root_text(ID3D12RootSignature* root);
// Once a frame from the replay's frame end, frames since its start: scene_root_signature not seen within a while fails.
void ace_fingerprints_frame_end(uint64_t framesSinceStart);
// True once after the gate closed while running (the layer's notice, from its frame thread).
bool ace_fingerprints_take_notice();

// Offline tests: a fresh gate, as after a start on a build `verified` or not, with exe and stereo_flag OK.
void ace_fingerprints_reset_for_tests(bool verified, int forced = -1);
// Offline tests: the gate open (the replay tests' WARP lists recorded as ACE's would be).
void ace_fingerprints_open_for_tests();
// Offline tests: whether the last failure recorded would have been remembered for an unverified exe.
bool ace_fingerprints_last_failure_remembered_for_tests();
// Offline tests: the stored failure as loaded at a start (fingerprint.h format_memory's line; "" for none), and the
// pass kind [experiment] ace_fingerprint_quarantine names (0 none). Call after ace_fingerprints_reset_for_tests.
void ace_fingerprints_set_memory_for_tests(const wchar_t* line, int forcedPass = 0);
// Offline tests: the stored failure the gate would write now ("" for none).
std::wstring ace_fingerprints_memory_for_tests();

}  // namespace simqvfr
