#pragma once

// RF2's scene passes in a frame: a "scene pass" is a stretch with the eye's scene target (Renderer's lock) bound with a
// depth view, numbered from 1 in the frame. The eye passes are found by counting only the scene passes that draw
// something: the 1st-3rd drawing passes are the left eye, the 4th and 5th the right one. (Some tracks insert an empty
// pass, which moves the right eye from scene passes 6 and 8 to 7 and 9; counting by scene pass number missed it.)
// The left eye is composed at the first scene resolve after the 2nd drawing pass closes, the right one after the 4th.
// [experiment] rf2_census=1 (census.h) logs the frame's binds and resolves to check the rule elsewhere.

namespace simqvfr::games::rf2 {

struct PassState {
    bool fullSceneOpen = false;
    unsigned fullScenePassInFrame = 0;
    unsigned drawPassInFrame = 0;
    bool drawnInPass = false;
 bool auxiliaryPass = false;
    int pendingCompositeEye = -1;
    unsigned long long lastCompositeFrame[2]{~0ull, ~0ull};

    void note_full_scene_bind(bool full) {
        if (full && !fullSceneOpen) {
            fullSceneOpen = true;
            ++fullScenePassInFrame;
            drawnInPass = false;
 auxiliaryPass = false;
        } else if (!full) {
            if (fullSceneOpen && drawnInPass) {
                if (drawPassInFrame == 2)
                    pendingCompositeEye = 0;
                else if (drawPassInFrame == 4)
                    pendingCompositeEye = 1;
            }
            fullSceneOpen = false;
            drawnInPass = false;
        }
    }
    // Before every draw: the first draw of a scene pass makes it a drawing pass.
    void note_draw(bool countAsEyePass = true) {
 if (fullSceneOpen && !drawnInPass) {
 drawnInPass = true;
 auxiliaryPass = !countAsEyePass;
 if (countAsEyePass)
  ++drawPassInFrame;
 }
 }
 bool real_eye_pass() const {
        return fullSceneOpen && drawnInPass && !auxiliaryPass && drawPassInFrame >= 1 && drawPassInFrame <= 5;
    }
    int eye_for_current_pass() const {
        const unsigned p = drawPassInFrame;
        return p >= 1 && p <= 3 ? 0 : p == 4 || p == 5 ? 1 : -1;
    }
    // The eye to compose at this scene resolve, once a frame each; -1 for none.
    int consume_composite_eye(unsigned long long frame) {
        const int eye = pendingCompositeEye;
        if (eye < 0 || eye > 1 || lastCompositeFrame[eye] == frame)
            return -1;
        pendingCompositeEye = -1;
        lastCompositeFrame[eye] = frame;
        return eye;
    }
    void frame_end() {
        fullSceneOpen = false;
        fullScenePassInFrame = 0;
        drawPassInFrame = 0;
        drawnInPass = false;
 auxiliaryPass = false;
    }
};

}  // namespace simqvfr::games::rf2
