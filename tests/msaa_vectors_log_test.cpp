// Offline check of [experiment] ace_msaa_vectors_log's rules (engine/multiview/logic_msaa_vectors_log.h): a read-back
// slot is read only when its own stamp is there (a slot not yet written, or written for another copy, is not); the eye
// a resolve's viewport names in the atlas; the reasons table counts each text once and stops at its bound.
#include <cstdio>
#include <cstring>
#include <string>

#include "engine/multiview/logic_msaa_vectors_log.h"
#include "test_util.h"

namespace {

using namespace simqvfr::mv12;

void gate(const char* name, bool ok, const std::string& values) {
    char what[400];
    std::snprintf(what, sizeof(what), "msaa vectors log gate %s: %s -> %s", name, values.c_str(),
                  ok ? "PASS" : "CHECK");
    check(ok, what);
}

void slots() {
    uint8_t slot[kMvlSlotBytes] = {};
    const bool empty = mvl_slot_ready(slot, 7);
    const uint32_t other = 6, mine = 7;
    std::memcpy(slot, &other, 4);
    const bool stale = mvl_slot_ready(slot, 7);
    std::memcpy(slot, &mine, 4);
    const bool ready = mvl_slot_ready(slot, 7);
    const bool zero = mvl_slot_ready(slot, 0);
    gate("slot_stamp", !empty && !stale && ready && !zero,
         "unwritten=" + std::to_string(empty) + " another_copy's=" + std::to_string(stale) +
             " its_own=" + std::to_string(ready) + " stamp_0=" + std::to_string(zero));
}

void eyes() {
    const uint32_t atlas = 2888;  // two eyes of 1444
    const int left = mvl_eye_of(0, 1444, atlas), right = mvl_eye_of(1444, 1444, atlas),
              both = mvl_eye_of(0, 2888, atlas), none = mvl_eye_of(0, 0, atlas), live = mvl_eye_of(722, 722, atlas);
    gate("viewport_eye", left == 0 && right == 1 && both == -1 && none == -1 && live == 0,
         "left=" + std::to_string(left) + " right=" + std::to_string(right) + " both=" + std::to_string(both) +
             " empty=" + std::to_string(none) + " a live region inside the left=" + std::to_string(live));
}

void reasons() {
    static const char* a = "its state isn't exactly carried into this list";
    static const char* b = "the multisampled depth's own slice 1 is stale";
    MvlReasons t;
    const bool first = t.add(a), again = t.add(a), other = t.add(b);
    static char texts[kMvlReasons + 2][8];
    for (int i = 0; i < kMvlReasons + 2; ++i) {
        std::snprintf(texts[i], sizeof(texts[i]), "r%d", i);
        t.add(texts[i]);
    }
    gate("reasons", first && !again && other && t.n[0] == 2 && t.n[1] == 1 && t.overflow == 4,
         "first_new=" + std::to_string(first) + " same_text_again_new=" + std::to_string(again) + " counts=" +
             std::to_string(t.n[0]) + "," + std::to_string(t.n[1]) + " past_the_bound=" + std::to_string(t.overflow));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    slots();
    eyes();
    reasons();
    return test_result();
}
