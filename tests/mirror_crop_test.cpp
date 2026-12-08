// Offline check of the clean mirror's crop (quad/mirror_crop.h): the head's forward direction in each eye (straight
// and canted headsets), the crop's size at the eye image's density, its fit inside the FOV, and the Spout feed's height.
#include <cmath>
#include <cstdio>

#include "quad/mirror_crop.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

MirrorQuat yaw(float degrees) {  // a turn about +Y (left is positive)
    const float h = degrees * 3.14159265f / 360.0f;
    return {0, std::sin(h), 0, std::cos(h)};
}

float rad(float degrees) { return degrees * 3.14159265f / 180.0f; }

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // parallel eyes: the head's forward is each eye's own axis
        float tx = 9, ty = 9;
        const bool ok = mirror_forward_in_eye(yaw(0), yaw(0), yaw(0), tx, ty);
        check(ok && std::fabs(tx) < 1e-5f && std::fabs(ty) < 1e-5f, "parallel eyes: forward at the eye's centre");
    }
    {  // canted 10 degrees outwards (Pimax-like): the head's forward is 10 degrees inwards in each eye
        float tx = 0, ty = 0;
        const bool ok = mirror_forward_in_eye(yaw(10), yaw(10), yaw(-10), tx, ty);
        // The left eye turned left (+yaw): the head's forward lies to that eye's right (+x), level.
        check(ok && tx > 0.17f && tx < 0.18f && std::fabs(ty) < 1e-4f,
              "left eye canted left: forward to its right by tan(10 deg)");
        float rx = 0, ry = 0;
        mirror_forward_in_eye(yaw(-10), yaw(10), yaw(-10), rx, ry);
        check(rx < -0.17f && rx > -0.18f, "right eye canted right: forward to its left by tan(10 deg)");
    }
    {  // a symmetric 100 x 100 deg eye at 2000 x 2000: a 90 deg 16:9 crop
        const MirrorFov fov{rad(-50), rad(50), rad(50), rad(-50)};
        const MirrorBox b = mirror_crop(fov, 2000, 2000, 0, 0, 90, 16, 9);
        const float pxPerTan = 2000 / (2 * std::tan(rad(50)));
        const float wantW = 2 * pxPerTan, wantH = wantW * 9 / 16;
        check(b.ok() && std::fabs(b.width - wantW) <= 2 && std::fabs(b.height - wantH) <= 2,
              "90 deg crop: width 2*tan(45) at the image's density, 16:9");
        check((b.width % 2) == 0 && (b.height % 2) == 0, "even sizes (video encoders want them)");
        check(std::abs(static_cast<int>(b.x + b.width / 2) - 1000) <= 1 &&
                  std::abs(static_cast<int>(b.y + b.height / 2) - 1000) <= 1,
              "centred on the eye's axis");
    }
    {  // too wide for the FOV: shrinks, keeping 16:9 and staying inside
        const MirrorFov fov{rad(-40), rad(40), rad(30), rad(-30)};
        const MirrorBox b = mirror_crop(fov, 1600, 1200, 0, 0, 120, 16, 9);
        check(b.ok() && b.x >= 0 && b.y >= 0 && b.x + b.width <= 1600 && b.y + b.height <= 1200,
              "a 120 deg ask inside an 80 deg eye: fitted inside the image");
        // 16:9 in angle (tangent) space, which is what the 16:9 output shows; pixels here aren't square in it.
        const float tanW = b.width / (1600 / (2 * std::tan(rad(40)))), tanH = b.height / (1200 / (2 * std::tan(rad(30))));
        check(std::fabs(tanW / tanH - 16.0f / 9.0f) < 0.02f, "fitted crop keeps 16:9 in angle");
    }
    {  // off-centre (canted): the crop moves with the forward and stays inside
        const MirrorFov fov{rad(-55), rad(45), rad(50), rad(-50)};
        const float tx = std::tan(rad(10));
        const MirrorBox b = mirror_crop(fov, 2200, 2000, tx, 0, 90, 16, 9);
        const MirrorBox c = mirror_crop(fov, 2200, 2000, 0, 0, 90, 16, 9);
        check(b.ok() && b.x + b.width <= 2200, "canted: inside the image");
        check(b.ok() && c.ok() && b.x + static_cast<int>(b.width / 2) > c.x + static_cast<int>(c.width / 2),
              "canted: the crop moves right with the forward");
    }
    {  // asymmetric up/down (most headsets): image rows go down as tangent y goes up
        const MirrorFov fov{rad(-50), rad(50), rad(40), rad(-55)};
        const MirrorBox b = mirror_crop(fov, 2000, 2000, 0, 0, 60, 16, 9);
        const float spanY = std::tan(rad(40)) - std::tan(rad(-55));
        const float centreRow = std::tan(rad(40)) / spanY * 2000;
        check(b.ok() && std::fabs(b.y + b.height * 0.5f - centreRow) <= 2, "asymmetric FOV: centre row at tan(up)/span");
    }
    {  // degenerate input: no crop
        const MirrorFov none{};
        check(!mirror_crop(none, 2000, 2000, 0, 0, 90, 16, 9).ok(), "zero FOV: no crop");
        const MirrorFov fov{rad(-50), rad(50), rad(50), rad(-50)};
        check(!mirror_crop(fov, 8, 8, 0, 0, 90, 16, 9).ok(), "a tiny rect: no crop");
    }
    check(mirror_feed_height(1920, 16, 9) == 1080, "feed height: 1920 wide at 16:9 is 1080");
    check(mirror_feed_height(1922, 16, 9) % 2 == 0, "feed height even");
    check(mirror_feed_height(1920, 0, 0) == 0, "feed height: no aspect, 0");
    return test_result();
}
