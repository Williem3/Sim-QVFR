// [experiment] ace_object_motion_log: what the tests read (tests/object_motion_test.cpp). Not called by the product.
#pragma once

#include <cstdint>

namespace simqvfr::mv12 {

struct ObjectMotionTestResult {
    int pairs = 0;  // pairs analysed so far (this one included)
    uint32_t slots[2] = {}, landed[2] = {}, unseen = 0, groups = 0;
    const char* layoutWhy = nullptr;  // null: recognised
    uint32_t matched = 0, movingMatched = 0, movingPrevIsBefore = 0, prevIsOwn = 0, zero = 0;
    uint32_t statics = 0, staticsShifted = 0;
    uint32_t inPass = 0, inBundle = 0, retired = 0, notArmed = 0;
    uint32_t cars = 0;  // objects (moving groups joined) in the pair's second frame
    bool cameraKnown = false;  // (the pair's second frame; read-backs retired so far)
};
ObjectMotionTestResult object_motion_last_for_tests();
void object_motion_every_for_tests(bool now);
bool object_motion_armed_for_tests();
void object_motion_make_fails_for_tests(int n);  // (the next n read-backs of ours not made)  // (the frame being recorded now is a sampled one)

}  // namespace simqvfr::mv12
