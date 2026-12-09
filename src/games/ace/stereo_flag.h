#pragma once

#include <string>

namespace simqvfr {

// ACE's API path needs ACE's own single-pass stereo (both eyes drawn by one list: the focus replays take those lists).
// It is an engine flag, off by default and not read from the command line. Found by name in the running exe (its flag
// registration), confirmed a bool (registered as another known bool flag is): fingerprint.h's stereo_flag.
// ace_stereo_flag_found looks (once; nothing written), `why` saying what was found or what was not;
// ACE 0.10 and later have no such flag: single_pass_stereo is the player's VR video setting (vr_settings.h, read from
// Saved Games\ACE\vr.videosettings), found by its settings descriptor in the exe; stereo_flag then matches when that
// setting is on, and nothing is written.
// ace_single_pass_stereo_on sets it to true, before ACE makes its renderer, and nothing is written when anything does not
// match (the log says why). True when it is on.
bool ace_stereo_flag_found(std::string* why = nullptr);
bool ace_single_pass_stereo_on();
// ACE 0.10 and later: single_pass_stereo found as the player's VR video setting (not the engine flag of builds before).
bool ace_single_pass_stereo_is_setting();

// Whether this process is a build of ACE Sim-QVFR was tested on (the exe's SHA-256 among game.h's builds): a label in
// the log ("verified build" or "unverified build"), and the fingerprints' trust in their own expectations
// (fingerprint.cpp). Hashed once, at the first call (logged). `sha256`: the exe's hash ("" if unreadable).
bool ace_verified_build(std::string* sha256 = nullptr);
// Whether this process is AssettoCorsaEVO.exe (by its file name: the mod build has no game registry).
bool ace_process_is_ace();
// Offline tests (a WARP device, not ACE): the answer ace_verified_build gives, in place of the exe's hash.
void ace_verified_build_for_tests(bool verified);

}  // namespace simqvfr
