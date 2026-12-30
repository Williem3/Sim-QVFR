// [experiment] ace_object_motion: what the tests read and hand in (tests/object_motion_test.cpp). Not called by the
// product.
#pragma once

#include <cstdint>
#include <vector>

#include "engine/d3d12_volumes.h"
#include "engine/multiview/logic_object_motion.h"

namespace simqvfr::mv12 {

struct VolumesTestCounts {
    uint32_t readBacks = 0, picked = 0, slots = 0, taken = 0, drawn = 0, meshes = 0;
    uint32_t own = 0, retired = 0, released = 0, unprovenLists = 0, saidUnproven = 0;
    uint32_t groups = 0, sharedMeshes = 0;  // (the last read-back's)
    float learnUsMost = 0;                  // (a read-back's analysis, the most this second)
    bool proven = false, held = false, relative = false;
    uint32_t otherWay = 0;  // (the last read-back's blocks stored the other way, left out)
    ObjPlan plan;           // (the last call's budget)
    const char* offWhy = nullptr;
    float moveLimit = 0;  // (the move limit handed now: metres a frame)
};
VolumesTestCounts object_volumes_counts_for_tests();
// The volumes' entry as the tests hand it (null: none, the volumes off), and the last list of volumes handed to it.
void object_volumes_apply_for_tests(bool (*fn)(const char*, const SqvfrVectorsView&, const d3d12_volumes::Target&,
                                               d3d12_volumes::Result*));
std::vector<SqvfrVectorsVolume> object_volumes_last_for_tests();
void object_volumes_any_pass_for_tests(bool on);  // (the tests' draws bind no eye room: taken as eye passes)
// The resolve's rows of one slot as the route lays them (a 16-byte header, then 32 rows of 4 floats) through the
// volumes' own check: whether the current block is taken as the view-projection of now.
bool object_volumes_check_rows_for_tests(const float* slot, uint32_t inverseRow);
void object_volumes_frame_seconds_for_tests(float seconds);  // (the move limit's frame time; 0: the measured one)

}  // namespace simqvfr::mv12
