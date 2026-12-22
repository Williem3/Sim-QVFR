// Hang watch: ACE sometimes stops between xrCreateSession and its first frame (inside the runtime's
// xrSuggestInteractionProfileBindings, with no crash), and a game can freeze mid-session (ACC loading a track
// with four views). While a session runs, if no xrEndFrame arrives for `seconds` (from xrCreateSession, or from
// the last frame), a background thread signals the dump helper (probe/hang_dump.h: sim-qvfr-launcher.exe next
// to the layer, or one folder up, standing by from the first arm), which logs every loaded module (name, base,
// size, so addresses in other logs, such as Cheeky's crash log, can be named) and writes a minidump with every
// thread's stack to logs\hang-<time>.dmp.
// Frames can come back: a game that stops drawing while it is minimized (AMS2 in its menu), a long load. The watch says
// so ("frames again after ...") and watches on, with a new helper, for up to kHangDumpsMax dumps a process. Once the
// session is ending (hang_watch_stand_down) no frame is due: nothing is dumped until a session begins again. The
// launcher reads those lines after the exit (launch_watch.h hang_end), so a pause or a slow quit isn't a crash.
// Nothing is dumped from inside the game: that suspends every other thread and deadlocked X-Plane when one of
// them held the loader lock. Without the helper the modules are logged here and no dump is written.
// Once the helper stands by, the watch thread needs no loader lock (paths are resolved at the first arm, and it
// only signals an event), so a thread stuck holding it (a DLL load) neither stops the dump nor is stopped by it.
#pragma once

namespace simqvfr {

inline constexpr int kHangDumpsMax = 3;

// At xrCreateSession. 0 seconds: off.
void hang_watch_arm(unsigned seconds);
// At every xrEndFrame.
void hang_watch_frame();
// What the frame thread is about to ask of the runtime (a string literal; null: nothing of ours): the watch names it
// when it fires, so a frame stuck inside the runtime says in which call (ATS on Pimax, stuck under the
// overlay's code in xrEndFrame, inside the runtime and the GPU driver).
void hang_watch_stage(const char* stage);
// The session is ending (its state STOPPING, LOSS_PENDING or EXITING; the game's xrEndSession): no frames are due, however
// long the game takes to quit. `why` names it in the log, once.
void hang_watch_stand_down(const char* why);
// At xrBeginSession: the watch again, if it stood down (a headset taken off can stop a session and begin it again).
void hang_watch_begin();
// At xrDestroySession: no frames are due until the next session.
void hang_watch_disarm();
// What a game's path adds when the watch fires (any thread; null: nothing), run on the watch thread after the dump
// is written: ATS on Pimax froze inside the runtime's xrEndFrame with the GPU hung, where the per-frame
// device check never runs. It mustn't take a lock the frame thread may hold.
void hang_watch_on_fire(void (*fn)());
// Tests: the helper to start (instead of the launcher next to this module); before the first arm.
void hang_watch_set_helper(const wchar_t* path);
// Logs the loaded modules now. It reads the loader list as another process would (psapi through
// ReadProcessMemory), so it doesn't wait for a thread that holds the loader lock.
void log_modules();

}  // namespace simqvfr
