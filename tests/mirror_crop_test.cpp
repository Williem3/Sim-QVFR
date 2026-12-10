// Offline check of the clean mirror's crop (quad/mirror_crop.h): the head's forward direction in each eye (straight
// and canted headsets), the crop's size at the eye image's density, its fit inside the FOV, and the Spout feed's height.
#include <cmath>
#include <cstdio>

#include "quad/mirror_crop.h"
#include "quad/mirror_focus.h"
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
    // ---- the focus layer (quad/mirror_focus.h) ----
    {  // the crop's tangent box: its pixel edges in the eye's tangent plane
        const MirrorFov fov{rad(-50), rad(50), rad(50), rad(-50)};
        const MirrorBox b = mirror_crop(fov, 2000, 2000, 0, 0, 90, 16, 9);
        const MirrorTan c = mirror_crop_tangents(fov, 2000, 2000, b);
        check(std::fabs(c.l + 1) < 0.01f && std::fabs(c.r - 1) < 0.01f, "crop tangents: 90 deg wide is -1..1");
        check(std::fabs((c.u - c.d) / (c.r - c.l) - 9.0f / 16.0f) < 0.01f, "crop tangents: 16:9");
        const MirrorBox whole{0, 0, 2000, 2000};
        const MirrorTan w = mirror_crop_tangents(fov, 2000, 2000, whole);
        check(std::fabs(w.l - std::tan(rad(-50))) < 1e-5f && std::fabs(w.d - std::tan(rad(-50))) < 1e-5f,
              "crop tangents: the whole rect is the eye's FOV");
    }
    {  // a rect one row and one column smaller than its image (even-row rounding): the rect's size, never the image's
        const MirrorFov fov{rad(-50), rad(50), rad(50), rad(-50)};
        const MirrorBox b = mirror_crop(fov, 1999, 1999, 0, 0, 90, 16, 9);  // rect 1999 x 1999 in a 2000 x 2000 image
        check(b.ok() && b.x + static_cast<int32_t>(b.width) <= 1999 && b.y + static_cast<int32_t>(b.height) <= 1999,
              "1 px smaller rect: the crop stays inside the rect");
        const MirrorTan c = mirror_crop_tangents(fov, 1999, 1999, MirrorBox{0, 0, 1999, 1999});
        check(std::fabs(c.r - std::tan(rad(50))) < 1e-5f && std::fabs(c.d - std::tan(rad(-50))) < 1e-5f,
              "1 px smaller rect: its last pixel edge is the FOV's edge");
        float su = 0, sv = 0;
        mirror_uv_extent(1023, 511, 1024, 512, su, sv);  // a focus rect 1 px smaller than its slot
        check(std::fabs(su - 1023.0f / 1024) < 1e-6f && std::fabs(sv - 511.0f / 512) < 1e-6f,
              "1 px smaller focus rect: its uv extent is rect / slot");
        mirror_uv_extent(1023, 511, 2048, 1024, su, sv);  // in grown slots
        check(std::fabs(su - 1023.0f / 2048) < 1e-6f && std::fabs(sv - 511.0f / 1024) < 1e-6f,
              "focus rect in grown slots: rect / slot");
    }
    {  // focus_layer=1 on ACE: the focus view has the eye's pose; its box is the eye's centre
        float r[9];
        mirror_base_to_focus(yaw(10), yaw(10), r);
        check(std::fabs(r[0] - 1) < 1e-5f && std::fabs(r[4] - 1) < 1e-5f && std::fabs(r[8] - 1) < 1e-5f &&
                  std::fabs(r[2]) < 1e-5f,
              "equal orientations: identity");
        const MirrorTan focus{-0.3f, 0.3f, 0.2f, -0.2f};
        const MirrorTan crop{-1, 1, 0.5625f, -0.5625f};
        float u = -1, v = -1;
        check(mirror_focus_projection_uv(mirror_crop_dir(crop, 0.5f, 0.5f), r, focus, u, v) && std::fabs(u - 0.5f) < 1e-4f &&
                  std::fabs(v - 0.5f) < 1e-4f,
              "projection focus: the crop's centre at the focus's centre");
        // tangent (0.15, 0.1): u = 0.75, v = 0.25 (rows go down while y goes up)
        const float x01 = (0.15f + 1) / 2, y01 = (0.5625f - 0.1f) / 1.125f;
        check(mirror_focus_projection_uv(mirror_crop_dir(crop, x01, y01), r, focus, u, v) && std::fabs(u - 0.75f) < 1e-4f &&
                  std::fabs(v - 0.25f) < 1e-4f,
              "projection focus: tangent (0.15, 0.1) at uv (0.75, 0.25), v down");
        check(!mirror_focus_projection_uv(mirror_crop_dir(crop, 0.05f, 0.5f), r, focus, u, v),
              "projection focus: outside its box, the periphery");
    }
    {  // a focus view turned 5 degrees left of the eye (the D3D11 path's focus camera turn)
        float r[9];
        mirror_base_to_focus(yaw(0), yaw(5), r);
        const MirrorTan focus{-0.3f, 0.3f, 0.2f, -0.2f};
        // The focus view's own axis, tan(5 deg) left in the eye, is its centre.
        const float t5 = std::tan(rad(5));
        const MirrorTan crop{-1, 1, 1, -1};
        float u = 0, v = 0;
        check(mirror_focus_projection_uv(mirror_crop_dir(crop, (1 - t5) / 2, 0.5f), r, focus, u, v) &&
                  std::fabs(u - 0.5f) < 1e-3f && std::fabs(v - 0.5f) < 1e-3f,
              "turned focus view: its axis at its centre");
    }
    {  // focus_layer=2: the same focus as a quad 100 m out (focus_quad's placing) maps like the projection layer
        const float dist = 100;
        const MirrorTan focus{-0.3f, 0.1f, 0.25f, -0.15f};  // off-centre box
        const MirrorPose eye{yaw(20), MirrorVec3{0.03f, 1.2f, -0.4f}};
        float e[9];
        mirror_quat_matrix(eye.orientation, e);
        const MirrorVec3 local{0.5f * (focus.l + focus.r) * dist, 0.5f * (focus.u + focus.d) * dist, -dist};
        const MirrorVec3 off = mirror_mul(e, local);
        const MirrorPose quadPose{eye.orientation,
                                  MirrorVec3{eye.position.x + off.x, eye.position.y + off.y, eye.position.z + off.z}};
        const MirrorQuadInEye q =
            mirror_quad_in_eye(eye, quadPose, (focus.r - focus.l) * dist, (focus.u - focus.d) * dist);
        float r[9];
        mirror_base_to_focus(eye.orientation, eye.orientation, r);
        const MirrorTan crop{-1, 1, 0.5625f, -0.5625f};
        bool same = true, anyInside = false;
        for (float y = 0.05f; y < 1; y += 0.1f)
            for (float x = 0.05f; x < 1; x += 0.1f) {
                const MirrorVec3 d = mirror_crop_dir(crop, x, y);
                float pu = 0, pv = 0, qu = 0, qv = 0;
                const bool pin = mirror_focus_projection_uv(d, r, focus, pu, pv);
                const bool qin = mirror_focus_quad_uv(d, q, qu, qv);
                anyInside |= pin;
                same &= pin == qin && (!pin || (std::fabs(pu - qu) < 1e-3f && std::fabs(pv - qv) < 1e-3f));
            }
        check(same && anyInside, "quad focus 100 m out: the same uv as the projection layer it stands for");
        MirrorQuadInEye behind = q;
        behind.centre = {-q.centre.x, -q.centre.y, -q.centre.z};
        float u = 0, v = 0;
        check(!mirror_focus_quad_uv(mirror_crop_dir(crop, 0.5f, 0.5f), behind, u, v), "quad behind the eye: not hit");
    }
    {  // blending by the layer's flags
        const float base[3] = {0.2f, 0.4f, 0.6f};
        const float f[4] = {0.5f, 0.5f, 0.5f, 0.25f};
        float o[3];
        check(mirror_blend_mode(false, false) == 0 && mirror_blend_mode(true, true) == 1 && mirror_blend_mode(true, false) == 2,
              "blend modes from the flags");
        mirror_blend(0, base, f, o);
        check(o[0] == 0.5f, "no source alpha: replaced");
        mirror_blend(1, base, f, o);
        check(std::fabs(o[0] - (0.2f + (0.5f - 0.2f) * 0.25f)) < 1e-6f, "unpremultiplied: lerp by alpha");
        mirror_blend(2, base, f, o);
        check(std::fabs(o[0] - (0.2f * 0.75f + 0.5f)) < 1e-6f, "premultiplied: base * (1 - a) + focus");
    }
    {  // focus_layer switched live: decided per frame from the layers submitted
        bool present = false;
        check(mirror_focus_presence(present, false, false) == MirrorFocusEvent::None, "no focus layer: nothing logged");
        check(mirror_focus_presence(present, true, true) == MirrorFocusEvent::Seen && present, "focus layer appears: seen");
        check(mirror_focus_presence(present, true, false) == MirrorFocusEvent::None, "same focus layer: once only");
        check(mirror_focus_presence(present, true, true) == MirrorFocusEvent::Seen, "another chain or rect: seen again");
        check(mirror_focus_presence(present, false, false) == MirrorFocusEvent::Gone && !present,
              "focus_layer=0 live: gone, periphery only");
        check(mirror_focus_presence(present, false, false) == MirrorFocusEvent::None, "still none: once only");
        check(mirror_focus_presence(present, true, false) == MirrorFocusEvent::Seen, "back on: seen again");
    }
    check(mirror_feed_height(1920, 16, 9) == 1080, "feed height: 1920 wide at 16:9 is 1080");
    check(mirror_feed_height(1922, 16, 9) % 2 == 0, "feed height even");
    check(mirror_feed_height(1920, 0, 0) == 0, "feed height: no aspect, 0");
    return test_result();
}
