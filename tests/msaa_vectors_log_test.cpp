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

// [experiment] ace_msaa_depth_fill_own_list: the writer is the dispatch that reads the multisampled depth and writes a
// one-sample R32F room with mips; there the room's UAV state takes our copy (only there); a producer reads slice 1 as
// filled only for the room its writer filled this frame or just before; a stale slice 1 refuses only outside that list.
// Control: the UAV state taken outside the writer's list would be a copy over a write still running.
void own_list() {
    const bool writer = mvl_depth_writer(true, 1, 12, true), notReading = mvl_depth_writer(false, 1, 12, true),
               ms = mvl_depth_writer(true, 8, 1, true), noMips = mvl_depth_writer(true, 1, 1, true),
               otherFormat = mvl_depth_writer(true, 1, 12, false);
    gate("own_list_writer", writer && !notReading && !ms && !noMips && !otherFormat,
         "reads_ms_writes_r32f_mips=" + std::to_string(writer) + " not_reading_ms=" + std::to_string(notReading) +
             " multisampled=" + std::to_string(ms) + " no_mips=" + std::to_string(noMips) +
             " other_format=" + std::to_string(otherFormat));
    const uint32_t read = 0x40 | 0x80;  // non-pixel and pixel shader resource
    const bool inWriter = mvl_room_takes_fill(kMvlStateUav, true), readOk = mvl_room_takes_fill(read, false),
               dest = mvl_room_takes_fill(kMvlStateCopyDest, false), rt = mvl_room_takes_fill(0x4, true);
    const bool outside = mvl_room_takes_fill(kMvlStateUav, false);
    gate("own_list_state", inWriter && readOk && dest && !rt,
         "uav_in_writer=" + std::to_string(inWriter) + " read=" + std::to_string(readOk) +
             " copy_dest=" + std::to_string(dest) + " render_target_in_writer=" + std::to_string(rt));
    char what[200];
    std::snprintf(what, sizeof(what), "msaa vectors log gate own_list_state control: uav_outside_writer=%d -> %s",
                  outside ? 1 : 0, outside ? "CHECK" : "FAIL as it must");
    check(!outside, what);
    int a = 0, b = 0;
    // (ACE's producer recorded before the writer of its own frame sees the fill of the frame before: lastFrame)
    const bool same = mvl_filled_by_writer(true, &a, &a, 7, 7), lastFrame = mvl_filled_by_writer(true, &a, &a, 6, 7),
               stale = mvl_filled_by_writer(true, &a, &a, 4, 7), other = mvl_filled_by_writer(true, &a, &b, 7, 7),
               off = mvl_filled_by_writer(false, &a, &a, 7, 7);
    gate("own_list_filled", same && lastFrame && !stale && !other && !off,
         "this_frame_this_room=" + std::to_string(same) + " last_frame=" + std::to_string(lastFrame) + " stale=" +
             std::to_string(stale) + " another_room=" + std::to_string(other) + " key_off=" + std::to_string(off));
    const bool staleWriter = mvl_stale_refuses(true, true), staleProducer = mvl_stale_refuses(true, false),
               freshDepth = mvl_stale_refuses(false, false);
    gate("own_list_stale", !staleWriter && staleProducer && !freshDepth,
         "writer=" + std::to_string(staleWriter) + " producer=" + std::to_string(staleProducer) +
             " fresh=" + std::to_string(freshDepth));
}

int SIM_QVFR_TEST_MAIN() {
    own_list();
    slots();
    eyes();
    reasons();
    return test_result();
}
