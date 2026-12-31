// Offline installation decisions with faults at every step, without a device or a real hook.
#include "test_util.h"
#include "verification_batch.h"

namespace {
using namespace verification_batch;
struct Model {
    int createFail = 0, queueFail = 0;
    bool removeFail = false, applyFail = false;
    int created = 0, queued = 0, applied = 0, removed = 0;
    int slots[3] = {};
    void* originals[3] = {};
    Entry entries[3] = {{slots, this, originals}, {slots + 1, this, originals + 1}, {slots + 2, this, originals + 2}};
    bool create(const Entry& e) {
        if (++created == createFail) return false;
        *e.original = e.target;
        return true;
    }
    bool queue(void*) { return ++queued != queueFail; }
    bool apply() {
        ++applied;
        return !applyFail;
    }
    bool remove(void*) {
        ++removed;
        return !removeFail;
    }
    Result run() { return install(entries, 3, *this); }
    bool clean() const { return !originals[0] && !originals[1] && !originals[2]; }
};
}  // namespace

int SIM_QVFR_TEST_MAIN() {
    Model ok;
    check(ok.run() == Result::Applied && ok.created == 3 && ok.queued == 3 && ok.applied == 1 && !ok.removed,
          "batch: three distinct targets applied once");
    Model alias;
    alias.entries[2].target = alias.entries[0].target;
    check(alias.run() == Result::Individual && !alias.created, "batch: shared target keeps individual alias handling");
    Model conflict;
    conflict.originals[2] = &conflict;
    check(conflict.run() == Result::Individual && !conflict.created, "batch: existing owner left alone");
    Model empty;
    empty.entries[1].observer = nullptr;
    check(empty.run() == Result::Individual && !empty.created, "batch: absent observer refused");
    for (int i = 1; i <= 3; ++i) {
        Model refused;
        refused.createFail = i;
        check(refused.run() == Result::Individual && refused.removed == i - 1 && !refused.queued && refused.clean(),
              "batch: refusal removes only our earlier entries");
        Model queue;
        queue.queueFail = i;
        check(queue.run() == Result::Individual && queue.removed == 3 && !queue.applied && queue.clean(),
              "batch: queue refusal rolled back before fallback");
    }
    Model partial;
    partial.applyFail = true;
    check(partial.run() == Result::Stop && partial.applied == 1 && !partial.removed && !partial.clean(),
          "batch: partial apply cannot fall back");
    Model stuck;
    stuck.queueFail = 3;
    stuck.removeFail = true;
    check(stuck.run() == Result::Stop && !stuck.applied, "batch: partial rollback cannot fall back");
    return test_result();
}
