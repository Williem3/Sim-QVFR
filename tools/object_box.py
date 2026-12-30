"""The object volumes' boxes in a dumped frame ([experiment] ace_object_motion, offline).

A dump of the paced frame generator (framegen_paced_dump=N, with ace_object_motion=1 or 2) holds, per eye, the depth
the vectors were made from, and object_motion.txt the same frame's per-draw blocks (world, prevWorld, bounds) and
both eyes' resolve rows. This script puts each moving car's box (its matrix and bounds, as the route hands it) into
the dumped depth and prints, per car: where the road under it lies against its bounds floor, the share of the box's
pixels that are road or car, and the pixels of parts that stick out of the box. It draws the boxes into a picture.

  python tools/object_box.py <dump folder> [--eye 0|1] [--cut 0.08] [--picture out.png] [--low]
  python tools/object_box.py --selftest           (a synthetic dump with a known floor offset, checked)

Only numbers and a picture: no game files are changed. (recon: ace/object-motion)
"""
import argparse
import os
import sys
import tempfile

import numpy as np


def read_inputs(folder):
    with open(os.path.join(folder, "inputs.txt")) as f:
        return [line.split() for line in f if line.split()]


def eye_input(lines, eye, key):
    for p in lines:
        if p[0] == "eye%d" % eye and p[1] == "outer" and p[2] == key:
            return [float(x) for x in p[3:]]
    return None


def read_objects(folder):
    out = {"draws": [], "rows": {}}
    with open(os.path.join(folder, "object_motion.txt")) as f:
        for line in f:
            p = line.split()
            if not p:
                continue
            if p[0] == "space":
                out["space"] = p[1]
            elif p[0] == "layout":
                out["layout"] = p[1]
            elif p[0] == "inverseRow":
                out["inverseRow"] = int(p[1])
            elif p[0] == "eye" and p[2] == "rows":
                out["rows"][int(p[1])] = np.array([float(x) for x in p[3:]], np.float64).reshape(32, 4)
            elif p[0] == "draw":
                i = p.index("block")
                block = np.array([float(x) for x in p[i + 1:i + 49]], np.float64)
                out["draws"].append({"mesh": p[3], "orientation": int(p[7]), "block": block})
    return out


def matrix(block16, layout):
    m = block16.reshape(4, 4)
    return m.T.copy() if layout == "columns" else m.copy()  # (row vectors: p' = p @ m)


def groups_of(objs):
    """The moving draws' groups (one world), each with its world, prevWorld and bounds (the union)."""
    groups = {}
    want = 2 if objs.get("layout") == "columns" else 1
    for d in objs["draws"]:
        if d["orientation"] != want:
            continue
        b = d["block"]
        if np.array_equal(b[0:16], b[16:32]):
            continue  # (static)
        key = tuple(np.round(b[0:16], 6))
        g = groups.setdefault(key, {"world": matrix(b[0:16], objs["layout"]), "prev": matrix(b[16:32], objs["layout"]),
                                    "lo": np.full(3, 1e30), "hi": np.full(3, -1e30), "draws": 0})
        g["lo"] = np.minimum(g["lo"], b[40:43])
        g["hi"] = np.maximum(g["hi"], b[44:47])
        g["draws"] += 1
    return list(groups.values())


def unproject(depth, inv):
    """Each pixel's point in the rows' world (the resolve's inverse view-projection, row vectors)."""
    h, w = depth.shape
    u, v = np.meshgrid(np.arange(w), np.arange(h))
    ndc = np.stack([(u + 0.5) / w * 2 - 1, 1 - (v + 0.5) / h * 2, depth, np.ones_like(depth)], -1).astype(np.float64)
    p = ndc @ inv
    with np.errstate(divide="ignore", invalid="ignore"):
        return p[..., :3] / p[..., 3:4]


def analyse(folder, eye=0, cut=0.08, picture=None, quiet=False, low=False, blocks=None):
    lines = read_inputs(folder)
    size = eye_input(lines, eye, "size")
    w, h = int(size[0]), int(size[1])
    depth = np.fromfile(os.path.join(folder, "eye%d_outer_depth.bin" % eye), dtype=np.float32).reshape(h, w)
    objs = read_objects(blocks or folder)  # (dumps made before the fix: their blocks are in the dump before them)
    rows = objs["rows"][eye]
    ir = objs["inverseRow"]
    inv = rows[ir:ir + 4]
    cur = rows[ir + 4:ir + 8]
    cam = inv[2, :3] / inv[2, 3]  # ((0, 0, 1, 0) through the inverse: the eye's camera)
    pts = unproject(depth, inv)
    valid = depth > 0
    origin = cam if objs.get("space") == "relative" else np.zeros(3)
    results = []
    for g in groups_of(objs):
        world = g["world"].copy()
        world[3, :3] += origin  # (the worlds about the camera now: T(camera) as the route hands it)
        winv = np.linalg.inv(world)
        local = np.concatenate([pts, np.ones(pts.shape[:2] + (1,))], -1) @ winv
        local = local[..., :3]
        lo, hi = g["lo"], g["hi"]
        m = 0.02
        inside = valid & np.all((local >= lo - m) & (local <= hi + m), -1)
        ring = valid & ~inside & np.all((local[..., [0, 2]] >= lo[[0, 2]] - 0.6) & (local[..., [0, 2]] <= hi[[0, 2]] + 0.6),
                                        -1) & (np.abs(local[..., 1] - lo[1]) < 0.4)
        if inside.sum() < 30:
            continue
        road_y = float(np.median(local[..., 1][ring])) if ring.sum() > 20 else float("nan")
        floor = road_y if road_y == road_y else lo[1]
        road_in = inside & (local[..., 1] < floor + 0.03)
        car_in = inside & ~road_in
        kept = car_in & (local[..., 1] >= lo[1] + cut)
        road_cut = road_in & (local[..., 1] >= lo[1] + cut)  # (road the cut volume still holds)
        out_side = valid & ~inside & np.all((local >= lo - 0.3) & (local <= hi + 0.3), -1) & (local[..., 1] > floor + 0.1)
        r = {"draws": g["draws"], "size": hi - lo, "at": g["world"][3, :3], "dist": float(np.linalg.norm(g["world"][3, :3] + origin - cam)),
             "offset": road_y - lo[1] if road_y == road_y else float("nan"), "box": int(inside.sum()),
             "road": int(road_in.sum()), "roadCut": int(road_cut.sum()), "car": int(car_in.sum()), "kept": int(kept.sum()), "out": int(out_side.sum())}
        results.append(r)
        if low and not quiet and road_y == road_y:
            # the box's pixels by height over the road under the car, in the wheel tracks (the outer 30 cm each side)
            # and between them (floor, diffuser, splitter, a low wing): what a cut of that height would carry along
            over = local[..., 1] - road_y
            outer = (local[..., 0] < lo[0] + 0.3) | (local[..., 0] > hi[0] - 0.3)
            bins = [-0.03, 0.01, 0.02, 0.03, 0.04, 0.05, 0.06, 0.07, 0.08, 0.10, 0.12, 0.15]
            for name, part in (("wheel tracks", inside & outer), ("between them", inside & ~outer)):
                counts = np.histogram(over[part], bins=bins)[0]
                print("    heights over the road, %s: %s" % (name, ", ".join(
                    "%+.0f..%+.0f cm %d" % (100 * bins[i], 100 * bins[i + 1], counts[i]) for i in range(len(counts)))))
        if not quiet:
            print("car %d draws, bounds %.2f x %.2f x %.2f m, %.1f m away: the road under it %+.1f cm against its bounds "
                  "floor; box pixels %d: road %.1f%% (with the %.0f cm cut %.1f%%), car %.1f%% (above the cut: %.1f%% of the "
                  "car); pixels of parts sticking out within 30 cm: %d" % (r["draws"], r["size"][0], r["size"][1], r["size"][2],
                                                           r["dist"], 100 * r["offset"], r["box"], 100.0 * r["road"] / r["box"],
                                                           100 * cut, 100.0 * r["roadCut"] / r["box"],
                                                           100.0 * r["car"] / r["box"],
                                                           100.0 * r["kept"] / max(r["car"], 1), r["out"]))
        if picture is not None:
            g["proj"] = (world, cur)
    if picture is not None:
        from PIL import Image, ImageDraw
        img = np.clip(255 * (1 - np.log10(np.maximum(np.where(valid, 1 / np.maximum(depth, 1e-9), 1e5) * 0.1, 0.05)) / 3), 0, 255)
        im = Image.fromarray(img.astype(np.uint8)).convert("RGB")
        dr = ImageDraw.Draw(im)
        for g in groups_of(objs):
            world = g["world"].copy()
            world[3, :3] += origin
            lo, hi = g["lo"], g["hi"]
            corners = np.array([[x, y, z, 1] for x in (lo[0], hi[0]) for y in (lo[1], hi[1]) for z in (lo[2], hi[2])])
            c = corners @ world @ cur
            if np.any(c[:, 3] <= 0):
                continue
            px = np.stack([(c[:, 0] / c[:, 3] + 1) / 2 * w, (1 - c[:, 1] / c[:, 3]) / 2 * h], -1)
            for a in range(8):
                for b2 in range(8):
                    if a < b2 and bin(a ^ b2).count("1") == 1:
                        dr.line([tuple(px[a]), tuple(px[b2])], fill=(255, 40, 40), width=2)
        im.save(picture)
    return results


def selftest():
    a = synthetic(-0.08, 0.08, "the bounds floor 8 cm under the tyres")
    b = synthetic(0.0, 0.0, "control: the bounds floor at the tyres")
    return a and b


def synthetic(floor, want, what):
    """A synthetic dump: a camera at (100, 1.5, 200) looking along +z, worlds about it (ACE's way), a car 8 m ahead
    whose bounds floor lies 8 cm under its tyres; the script must find +8 cm and keep the car."""
    folder = tempfile.mkdtemp(prefix="object_box_selftest_")
    w, h, near = 320, 200, 0.1
    cam = np.array([100.0, 1.5, 200.0])
    tanx, tany = 1.0, 0.625
    proj = np.zeros((4, 4))
    proj[0, 0], proj[1, 1], proj[2, 3], proj[3, 2] = 1 / tanx, 1 / tany, 1, near
    view = np.eye(4)
    view[3, :3] = -cam
    vp = view @ proj
    inv = np.linalg.inv(vp)
    car_at = np.array([0.4, -1.5, 8.0])  # (about the camera: its contact on the road at y 0 in the world)
    lo = np.array([-1.0, floor, -2.3])
    hi = np.array([1.0, 1.3, 2.3])
    world = np.eye(4)
    world[3, :3] = car_at
    prev = world.copy()
    prev[3, 2] -= 0.6
    # the depth: the road (y 0 in the world), the car's body (0.15-1.3) and four wheels (0-0.66)
    u, v = np.meshgrid(np.arange(w), np.arange(h))
    d = np.stack([((u + 0.5) / w * 2 - 1) * tanx, (1 - (v + 0.5) / h * 2) * tany, np.ones((h, w))], -1)
    best = np.full((h, w), 1e9)
    with np.errstate(divide="ignore", invalid="ignore"):
        t_road = np.where(d[..., 1] < 0, -cam[1] / d[..., 1], 1e9)
    best = np.minimum(best, t_road)
    boxes = [(np.array([-0.95, 0.15, -2.3]), np.array([0.95, 1.3, 2.3]))]
    for sx in (-0.8, 0.8):
        for sz in (-1.4, 1.4):
            boxes.append((np.array([sx - 0.15, 0.0, sz - 0.33]), np.array([sx + 0.15, 0.66, sz + 0.33])))
    for blo, bhi in boxes:
        o = -car_at  # (the camera in the car's space: the car at car_at about the camera)
        with np.errstate(divide="ignore", invalid="ignore"):
            t0 = (blo - o) / d
            t1 = (bhi - o) / d
        tmin = np.max(np.minimum(t0, t1), -1)
        tmax = np.min(np.maximum(t0, t1), -1)
        hit = (tmin <= tmax) & (tmax > 0)
        best = np.where(hit & (tmin < best), tmin, best)
    depth = np.where(best < 1e8, near / best, 0).astype(np.float32)
    depth.tofile(os.path.join(folder, "eye0_outer_depth.bin"))
    with open(os.path.join(folder, "inputs.txt"), "w") as f:
        f.write("eye0 outer size %d %d\neye0 outer depthTerms 0 %g\nmultiview frame 1\n" % (w, h, near))
    rows = np.zeros((32, 4))
    rows[3:7] = inv
    rows[7:11] = vp
    rows[11:15] = vp
    with open(os.path.join(folder, "object_motion.txt"), "w") as f:
        f.write("multiview frame 1\nspace relative\nlayout rows\ninverseRow 3\nviewport row 16 component 0\n")
        for e in (0, 1):
            f.write("eye %d rows %s\n" % (e, " ".join("%.9g" % x for x in rows.flatten())))
        block = np.zeros(48)
        block[0:16], block[16:32] = world.flatten(), prev.flatten()
        block[40:43], block[44:47] = lo, hi
        for i in range(30):
            f.write("draw %d mesh %016x landed 1 orientation 1 id 7 pass eye block %s\n"
                    % (i, 0x1000 + i, " ".join("%.9g" % x for x in block)))
        static = np.zeros(48)
        static[0:16] = static[16:32] = np.eye(4).flatten()
        static[40:43], static[44:47] = (-1, -1, -1), (1, 1, 1)
        f.write("draw 30 mesh %016x landed 1 orientation 1 id 8 pass eye block %s\n"
                % (0x2000, " ".join("%.9g" % x for x in static)))
    res = analyse(folder, 0, 0.05, os.path.join(folder, "boxes.png"), quiet=False)
    ok = len(res) == 1 and abs(res[0]["offset"] - want) < 0.02 and res[0]["kept"] >= 0.95 * res[0]["car"]
    print("object box selftest, %s: cars %d, the road under the car %+.1f cm against its bounds floor (%+.0f cm wanted), "
          "the car kept above the cut %.1f%% -> %s (%s)" % (what, len(res), 100 * res[0]["offset"] if res else float("nan"),
                                                             100 * want,
                                                             100.0 * res[0]["kept"] / max(res[0]["car"], 1) if res else 0,
                                                             "PASS" if ok else "CHECK", folder))
    return ok


if __name__ == "__main__":
    a = argparse.ArgumentParser()
    a.add_argument("folder", nargs="?")
    a.add_argument("--eye", type=int, default=0)
    a.add_argument("--cut", type=float, default=0.08)
    a.add_argument("--low", action="store_true", help="the box pixels by height over the road, per car")
    a.add_argument("--blocks-from", help="read object_motion.txt from this dump folder instead (dumps made before "
                   "the pairing fix: the previous dump's blocks belong to this dump's picture)")
    a.add_argument("--picture")
    a.add_argument("--selftest", action="store_true")
    args = a.parse_args()
    if args.selftest:
        sys.exit(0 if selftest() else 1)
    analyse(args.folder, args.eye, args.cut, args.picture, low=args.low, blocks=args.blocks_from)
