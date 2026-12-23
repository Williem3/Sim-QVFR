#pragma once

#include <cstdint>
#include <string>

namespace simqvfr {

// Appends "HH:MM:SS.mmm [tid] message" to SIM_QVFR_LOG, or <package>/logs/sim-qvfr.log.
//
// Two levels. Info (log_line, logf) is every session's: what was set up, decided, refused or failed, and the periodic
// summaries; enough to triage a report. Debug (logd) is the detail behind it (one line per shader patched, per traced
// draw) and is written only when SIM_QVFR_LOG_LEVEL=debug, which the launcher sets for its Diagnostics pane's
// "Detailed logs" launches. One process writes at most kLogLimitBytes (kLogDebugLimitBytes with debug), then a line
// saying so and nothing more. A log that is over kLogRotateBytes when it is opened (the default path, reused by
// launches without the launcher) is moved to <name>.old.log first, so it never grows past twice that.
inline constexpr uint64_t kLogLimitBytes = 32ull << 20;
inline constexpr uint64_t kLogDebugLimitBytes = 256ull << 20;
inline constexpr uint64_t kLogRotateBytes = 8ull << 20;

void log_line(const char* message);
void logf(const char* format, ...);
// Debug level: nothing (not even the formatting) unless debug logs are on.
void logd(const char* format, ...);
// Whether debug lines are written (for a caller that builds a costly message).
bool log_debug();
// Folder the log file is in (debug captures go next to it).
std::wstring log_directory();
// <log folder>/captures, created if missing (the frame captures' folder).
std::wstring captures_directory();
// The core's own folder (the module this is linked into: the layer's DLL, a check's or test's exe): where the NVIDIA and
// AMD runtime DLLs it ships sit. From a game mod, the host's (mod_api/core_shim.cpp).
std::wstring core_directory();
// The log file itself.
std::wstring log_file();
// On (the layer, while a game's session runs): lines are queued and a thread of ours writes them, so the thread that logs
// doesn't wait on the disk. A crash can lose the lines queued in its last moment (the writer takes them at once). Off
// (the session's end, the process's exit): what is queued is written, then each line at once again.
void log_async(bool on);
// DllMain at DLL_PROCESS_DETACH when the process ends: the writer's end waits for nothing then (the other threads are
// gone, perhaps holding a mutex). What is queued is written with a last line, "process ending: ...", if the mutexes are
// free. Windows calls it when a program exits by itself, not when it is terminated (Task Manager, a crash), so the
// launcher tells a slow quit from a stuck game by it (launch_watch.h hang_end).
void log_process_ending();
// DllMain at DLL_PROCESS_DETACH while the process lives (FreeLibrary; never in a game process, where the layer is
// pinned: xr_layer.cpp): "module unloading: ..." if the log is free, and module_ending from here on.
void log_module_unloading();
// True from log_process_ending or log_module_unloading on: this module's globals are being destroyed, or are gone. A
// callback that can still run then (a D3D12 object's private data released by a global's destructor, or by a module
// unloaded after ours) leaves its records alone and locks nothing.
bool module_ending();
// Once module_ending only: `message` written to the log at once, with nothing locked, allocated or waited for (at a
// process's end the loader's thread is the only one left), past the size limit too. Safe after this file's globals
// are destroyed. Before that: nothing is written.
void log_at_exit(const char* message);

}  // namespace simqvfr
