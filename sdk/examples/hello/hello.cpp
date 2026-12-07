// The smallest Sim-QVFR game mod: it identifies the game, reads its own settings and logs, and leaves the game's
// rendering alone (has_qvfr answers 0, so the game runs as it would without Sim-QVFR). Start a mod for your own game
// from here (the ladder's rungs 1 and 2, ../../AGENTS.md section 4): put your game's entry in mod.json's "games".
// As shipped it names ATS and ETS2, games Sim-QVFR already has: there its settings show on their tabs, but the core
// runs its own mod in them and never loads this DLL, so its log line appears only in a game of your own.
#include <cstdio>
#include <string>

#include "mod.hpp"

namespace {

class Hello final : public sqvfr::Mod {
public:
    explicit Hello(const SqvfrHost* host) : host_(host) {}

    // No QVFR of our own: the game renders as it would without Sim-QVFR.
    int32_t has_qvfr() override { return 0; }

    void instance_created(const wchar_t*, const wchar_t*) override {
        // "Sim-QVFR is off": a mod whose QVFR gives up for the launch (a game build it doesn't know, frames it can't
        // follow) passes through and says so once; the core shows the headset's notice. [experiment] qvfr_off_test=1 in
        // a core built from Sim-QVFR's source forces it here (nightlies and releases ignore it), to see the notice
        // without a game update.
        if (sqvfr::qvfr_off_test(host_, SQVFR_QVFR_OFF_TEST_START))
            sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_GAME_BUILD, "hello: forced by [experiment] qvfr_off_test");
        if (!sqvfr::setting_on(host_, "greet", true))
            return;
        const std::string mood = sqvfr::setting_choice(host_, "mood", "calm");
        char line[160];
        std::snprintf(line, sizeof(line), "hello mod: running in %s, feeling %s", host_->gameId, mood.c_str());
        host_->log(SQVFR_LOG_INFO, line);
    }

private:
    const SqvfrHost* host_;
};

}  // namespace

extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
    if (!host || host->abi != SQVFR_ABI_VERSION || !host->gameId)
        return nullptr;
    static Hello mod(host);
    // gameId must be the game the core asked for (host->gameId): this example serves any.
    static const SqvfrMod table = sqvfr::mod_table(mod, host->gameId);
    return &table;
}
