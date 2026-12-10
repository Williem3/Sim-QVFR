// Offline check of the focus layer's tail maths (layer/focus_tail_math.h): a focus view carried over to the frame as
// it arrives below the other OpenXR layers. Untouched periphery: the focus view bit for bit. A moved periphery (OXRMC,
// canting): the focus view moved with it. A changed field of view (OpenXR Toolkit's override and zoom): the box keeps
// its place in the periphery's picture, exactly for a view with the periphery's orientation (AC Evo, LMU), at its
// centre and edge midpoints for a turned one (ACC). And the periphery's layer found again in the arriving frame.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "layer/focus_tail_math.h"

using namespace simqvfr::tailmath;

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", what, ok ? "ok" : "WRONG");
    failures += !ok;
}

bool close_to(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

XrFovf fov(double l, double r, double u, double d) {
    return {static_cast<float>(std::atan(l)), static_cast<float>(std::atan(r)), static_cast<float>(std::atan(u)),
            static_cast<float>(std::atan(d))};
}

XrQuaternionf axis_angle(double x, double y, double z, double deg) {
    const double h = deg * 0.008726646259971648, s = std::sin(h), n = std::sqrt(x * x + y * y + z * z);
    return {static_cast<float>(x / n * s), static_cast<float>(y / n * s), static_cast<float>(z / n * s),
            static_cast<float>(std::cos(h))};
}

XrCompositionLayerProjectionView view(const XrPosef& pose, const XrFovf& f, XrSwapchain chain, int x, int w, int h) {
    XrCompositionLayerProjectionView v{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
    v.pose = pose;
    v.fov = f;
    v.subImage.swapchain = chain;
    v.subImage.imageRect = {{x, 0}, {w, h}};
    return v;
}

// The tangent, in `periphery`'s frame, of the direction (tx, ty) of `focus`'s frame.
void in_periphery(const XrPosef& periphery, const XrPosef& focus, double tx, double ty, double& x, double& y) {
    const XrPosef rel = mul(inverse(periphery), focus);
    const Vec3 d = rotate(rel.orientation, {tx, ty, -1});
    x = d.x / -d.z;
    y = d.y / -d.z;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const XrSwapchain eyes = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x1000));
    const XrSwapchain focusChain = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x2000));
    const XrPosef eye{axis_angle(0.2, 1, 0.1, 17), {0.03f, 1.2f, -0.4f}};
    const XrCompositionLayerProjectionView periphery = view(eye, fov(-1.1, 0.9, 0.95, -0.9), eyes, 0, 2076, 832);
    // AC Evo's and LMU's shape: the eye's own pose, the box's off-centre field of view.
    const XrCompositionLayerProjectionView own = view(eye, fov(0.1, 0.5, 0.3, -0.1), focusChain, 0, 1946, 1562);
    // ACC's shape: turned to the box (yaw, then pitch), a centred field of view.
    const XrQuaternionf turn = mul(axis_angle(0, 1, 0, -12), axis_angle(1, 0, 0, 7));
    const XrCompositionLayerProjectionView turned =
        view({mul(eye.orientation, turn), eye.position}, fov(-0.2, 0.2, 0.18, -0.18), focusChain, 0, 1946, 1562);

    {
        Change c;
        const XrCompositionLayerProjectionView out = carry(periphery, periphery, own, &c);
        expect(!c.any() && !c.turned && std::memcmp(&out, &own, sizeof(out)) == 0,
               "untouched periphery: the focus view goes on bit for bit (own shape)");
        const XrCompositionLayerProjectionView out2 = carry(periphery, periphery, turned, &c);
        expect(!c.any() && c.turned && std::memcmp(&out2, &turned, sizeof(out2)) == 0,
               "untouched periphery: the focus view goes on bit for bit (turned shape)");
    }
    {
        // A motion compensator moved the periphery's pose: 4 degrees and a few centimetres.
        const XrPosef delta{axis_angle(1, 0.3, 0, 4), {0.02f, -0.05f, 0.01f}};
        XrCompositionLayerProjectionView arrived = periphery;
        arrived.pose = mul(delta, periphery.pose);
        Change c;
        const XrCompositionLayerProjectionView o = carry(periphery, arrived, own, &c);
        expect(c.pose && !c.fov && !c.rect && close_to(c.poseDeg, 4, 0.01), "moved periphery: reported as a pose change of 4 degrees");
        expect(angle_deg(o.pose.orientation, arrived.pose.orientation) < 0.001 &&
                   distance(o.pose.position, arrived.pose.position) < 1e-5 && std::memcmp(&o.fov, &own.fov, sizeof(XrFovf)) == 0,
               "moved periphery: an own-shape focus view takes the periphery's new pose, its field of view as it was");
        const XrCompositionLayerProjectionView t = carry(periphery, arrived, turned, &c);
        const XrPosef want = mul(delta, turned.pose);
        expect(angle_deg(t.pose.orientation, want.orientation) < 0.001 && distance(t.pose.position, want.position) < 1e-5 &&
                   std::memcmp(&t.fov, &turned.fov, sizeof(XrFovf)) == 0,
               "moved periphery: a turned focus view keeps its turn against the periphery");
    }
    {
        // OpenXR Toolkit's FOV override: the eye's image shown over 90% of its field of view; and a lopsided one.
        const double maps[2][4] = {{-0.99, 0.81, 0.855, -0.81}, {-0.6, 0.7, 0.5, -0.85}};
        for (const auto& m : maps) {
            XrCompositionLayerProjectionView arrived = periphery;
            arrived.fov = fov(m[0], m[1], m[2], m[3]);
            Change c;
            const XrCompositionLayerProjectionView o = carry(periphery, arrived, own, &c);
            // The box's edges keep their share of the periphery's picture.
            const double sl = -1.1, sr = 0.9, su = 0.95, sd = -0.9;
            const double shareL = (0.1 - sl) / (sr - sl), shareR = (0.5 - sl) / (sr - sl), shareU = (0.3 - sd) / (su - sd),
                         shareD = (-0.1 - sd) / (su - sd);
            const bool exact = close_to(std::tan(o.fov.angleLeft), m[0] + shareL * (m[1] - m[0]), 1e-5) &&
                               close_to(std::tan(o.fov.angleRight), m[0] + shareR * (m[1] - m[0]), 1e-5) &&
                               close_to(std::tan(o.fov.angleUp), m[3] + shareU * (m[2] - m[3]), 1e-5) &&
                               close_to(std::tan(o.fov.angleDown), m[3] + shareD * (m[2] - m[3]), 1e-5);
            expect(c.fov && !c.pose && exact && std::memcmp(&o.pose, &own.pose, sizeof(XrPosef)) == 0,
                   "changed field of view: an own-shape box keeps its share of the periphery's picture, exactly");
            // Turned: its centre and its four edge midpoints land where the map puts them.
            const XrCompositionLayerProjectionView t = carry(periphery, arrived, turned, &c);
            const TangentMap map{sl, sr, su, sd, m[0], m[1], m[2], m[3]};
            const double tl = std::tan(turned.fov.angleLeft), tr = std::tan(turned.fov.angleRight),
                         tu = std::tan(turned.fov.angleUp), td = std::tan(turned.fov.angleDown);
            const double nl = std::tan(t.fov.angleLeft), nr = std::tan(t.fov.angleRight), nu = std::tan(t.fov.angleUp),
                         nd = std::tan(t.fov.angleDown);
            const double from[5][2] = {{0, 0}, {tl, 0}, {tr, 0}, {0, tu}, {0, td}};
            const double to[5][2] = {{0, 0}, {nl, 0}, {nr, 0}, {0, nu}, {0, nd}};
            bool lands = c.turned && c.fov;
            for (int i = 0; i < 5; ++i) {
                double sx, sy, ax, ay;
                in_periphery(periphery.pose, turned.pose, from[i][0], from[i][1], sx, sy);
                in_periphery(arrived.pose, t.pose, to[i][0], to[i][1], ax, ay);
                // (the midpoints' own coordinate is exact; across it, the turned frame's centre line is)
                const bool horizontal = i == 1 || i == 2, vertical = i == 3 || i == 4;
                if (!vertical)
                    lands &= close_to(ax, map.x(sx), i == 0 ? 1e-5 : 2e-3);
                if (!horizontal)
                    lands &= close_to(ay, map.y(sy), i == 0 ? 1e-5 : 2e-3);
            }
            expect(lands, "changed field of view: a turned box's centre and edge midpoints land where the map puts them");
            expect(distance(t.pose.position, arrived.pose.position) < 1e-6, "changed field of view: a turned view stays at the eye");
        }
    }
    {
        // An upscaler's rect change alone: reported, nothing carried.
        XrCompositionLayerProjectionView arrived = periphery;
        arrived.subImage.imageRect.extent = {4152, 1664};
        Change c;
        const XrCompositionLayerProjectionView o = carry(periphery, arrived, own, &c);
        expect(c.rect && !c.pose && !c.fov && std::memcmp(&o, &own, sizeof(o)) == 0,
               "changed image rect: reported, the focus view as it was");
    }
    {
        XrCompositionLayerProjectionView pv[2] = {periphery, periphery};
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.viewCount = 2;
        proj.views = pv;
        XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        XrCompositionLayerProjectionView ov[2] = {own, own};
        XrCompositionLayerProjection other{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        other.viewCount = 2;
        other.views = ov;
        const XrCompositionLayerBaseHeader* layers[3] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad),
                                                         reinterpret_cast<const XrCompositionLayerBaseHeader*>(&other),
                                                         reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj)};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.layerCount = 3;
        info.layers = layers;
        expect(find_periphery(info, eyes, eyes) == 2, "the periphery's layer is found by its swapchains, past other layers");
        expect(find_periphery(info, reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x3000)), eyes) == -1,
               "a frame without the periphery's layer: none found");
    }

    std::printf("RESULT: %s\n", failures == 0 ? "pass" : "FAIL");
    return failures == 0 ? 0 : 1;
}
