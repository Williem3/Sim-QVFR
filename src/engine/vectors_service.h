// The vector helper, a host service for every mod (mod_api.h SqvfrHost::vectors_make): a view's motion vectors made
// from the mod's depth and its camera of two frames, into the core's own textures, one set per view and purpose. Its
// own unit on purpose: the DLSS views module (dlss_views.h) keeps its games' vectors as they are; only the reprojection
// maths (dlss_math.h, vectors_math.h) is shared.
#pragma once

#include <cstdint>

#include "../mod_api/mod_api.h"

namespace simqvfr::vectors {

// The eyes' poses in the tracking space as the game located them (its stereo xrLocateViews): orientation x, y, z, w
// and position, eye 0 then 1. A pose whose quaternion isn't unit length is taken as not located. `headLocked`: located
// in a VIEW reference space (no head motion in it): ignored while the game also located in a scene space in the last
// second, else kept and the head's options stay off. Any thread.
void note_eye_poses(const float orientation[2][4], const float position[2][3], bool headLocked = false);

// The core's xrEndFrame: the frame boundary a view's consecutive calls are counted by (a gap: no frame before's head).
void frame_ended();

// SqvfrHost::vectors_make for the mod `modId` (its log lines' name). Nothing thrown.
int32_t make(const char* modId, void* context, const SqvfrVectorsView* in, SqvfrVectorsOut* out);

// [experiment] vectors_service_log=1: a line every 90 calls per view and purpose (off by default).
void set_verbose(bool on);

// The GPU cameras' shader bytecode compiled (started now if it wasn't), waiting up to `ms`: true when it is ready.
// For the tests: in a game the first call that hands buffers starts it and is refused until it is done.
bool gpu_shaders_wait(unsigned ms);
// For the tests: a compile not yet started waits while held (to see a call refused before it is done).
void gpu_shaders_hold(bool hold);

// The session's end: every texture, shader and pose let go (results handed out are invalid from here on).
void session_ended();

// What the last call put on the context (the tests' cost counters): draws and their instances, GPU copies, buffer and
// constant uploads, depth clears.
struct CallCost {
    unsigned draws = 0, instances = 0, copies = 0, updates = 0, clears = 0;
};
CallCost last_call_cost();
// The moving volumes' shader bytecode compiled (started now if it wasn't), waiting up to `ms`: true when it is ready.
// In a game the first call that hands volumes starts it; until it is done volumes are skipped (the world's vectors).
bool volume_shaders_wait(unsigned ms);
// For the tests: the volumes' self-test shader compiled now, with or without `precise` (defined away), drawn on the
// context's device and read back waiting into `out` (the context's state cleared). False: it couldn't be run.
bool self_test_compiled(void* context, bool withPrecise, float (&out)[16]);

}  // namespace simqvfr::vectors
