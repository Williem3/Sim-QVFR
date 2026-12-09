// "Sim-QVFR is off": a game's QVFR gave up for this launch and the game renders as without Sim-QVFR (its build isn't
// one Sim-QVFR runs on, or it draws its frames in a way Sim-QVFR doesn't recognise). Every game says so through here,
// from wherever it decides (instance creation, the frame thread, a D3D11 or D3D12 hook on the game's render thread), and
// the layer shows the headset's notice once and the log says why. Community mods reach it through the mod ABI's host
// table (SqvfrHost::qvfr_off). One per process: a game process is one game.
#pragma once

#include <cstdint>
#include <string>

namespace simqvfr::games {

// Why QVFR is off. The notice's text is the reason's (translated), the detail only the log's.
enum class QvfrOffReason : int32_t {
    // The game's build isn't one Sim-QVFR runs on: its start refused it (an exe hash, a version), or one of its
    // fingerprints failed. The game has probably been updated.
    GameBuild = 0,
    // The build was accepted, but the game draws its frames in a way Sim-QVFR doesn't follow (the passes it needs not
    // found, a tracker that gave up): a setting of the game's, or an update.
    Rendering = 1,
    // The build was accepted, but one of the game's own settings that Sim-QVFR needs is off (ACE 0.10's Single pass
    // stereo VR video setting): the player turns it on and starts the game again.
    GameSetting = 2,
};

// What the layer's notice shows (qvfr_off_take_notice).
struct QvfrOffNotice {
    QvfrOffReason reason = QvfrOffReason::GameBuild;
    std::string detail;  // the first report's, for the log
    bool forced = false;  // [experiment] qvfr_off_test made it (qvfr_off_test_due)
};

// QVFR off for this launch: `detail` (English, short: "exe hash unknown", "no eye pass in 600 frames") names what
// failed. The first report logs "qvfr off: <game>: <reason> (<detail>)" and queues the headset's notice; later ones
// only log, the first few. Any thread, never blocks (a spin on a flag while the first report is copied). True for the
// first. The caller still does its own pass-through: this only says so.
bool qvfr_off(QvfrOffReason reason, const char* detail);
// True once qvfr_off was called (cheap: one atomic load).
bool qvfr_off_reported();
// The layer, from its frame thread: the notice to show, once (true), after the first report.
bool qvfr_off_take_notice(QvfrOffNotice* out);
// A reason's name in the log ("game build", "rendering").
const char* qvfr_off_reason_name(QvfrOffReason reason);
// A reason from the mod ABI's int32_t (SQVFR_QVFR_OFF_*): one it doesn't know is GameBuild's.
QvfrOffReason qvfr_off_reason_from(int32_t value);

// [experiment] qvfr_off_test (development builds only; dev_build.h): a forced pass-through for checking the notice in
// the headset without a game update. Read once from the launch's ini (qvfr_off_test_load, the layer's load_experiment):
//   0 (the default): off;
//   1: at the game's start: the game's QVFR is refused as on a build it doesn't know (each game's start asks
//      qvfr_off_test_start, and passes through as it would then);
//   N >= 2: N seconds into the session's frames, while running: the game's per-frame gate asks qvfr_off_test_due and
//      passes through from then on as when its check fails while running.
// A forced report says so in the log ("forced by [experiment] qvfr_off_test").
void qvfr_off_test_load(const wchar_t* ini);
// The value read (0 in a release).
int qvfr_off_test_value();
// True when qvfr_off_test=1: the game's start refuses QVFR. The caller reports (qvfr_off) and passes through.
bool qvfr_off_test_start();
// True once qvfr_off_test=N has run N seconds since the first call (the clock starts at the first frame that asks):
// the game's per-frame gate then passes through and reports. Cheap after it fired (one atomic load).
bool qvfr_off_test_due();

// A test build's headset label from a game (an A/B's state: ACC's [experiment] acc_rt_ab): `title` and `line` (UTF-8;
// `line` may be null) shown for a few seconds at once, over the notice showing. Any thread. In a mod's DLL it goes as
// the game's notice (games/game_notice.h, the ABI's own), shown when the notice showing is over.
void test_label_set(const char* title, const char* line);
// The layer, from its frame thread: the latest label and its number (0: none yet); a new number for each label set.
unsigned test_label_take(std::wstring& title, std::wstring& line);

// Offline tests: nothing reported, no test switch.
void qvfr_off_reset_for_tests();
// Offline tests: the test switch as if read from an ini, its clock started `elapsedMs` ago (when N >= 2).
void qvfr_off_test_set_for_tests(int value, int64_t elapsedMs = 0);

}  // namespace simqvfr::games
