"""Select offline work from a configured CTest inventory. No commands or state here."""
import re
from pathlib import PurePosixPath

STAGES = ("iterate", "area", "integration", "merge", "release")
FIXTURE = "test_scratch"
FULL = ("integration", "merge", "release")
# These are measured contention risks in addition to CTest's own RUN_SERIAL.
ISOLATE = {"ac_look_off_warp_test", "acc_api_focus_test", "launcher_state_test",
           "d3d12_multiview_test", "d3d12_multiview_test_service",
           "framegen_paced_d3d12_dump_replay_test"}
GAMES = {"ac": "ac", "acc": "acc", "ace": "ace", "lmu": "lmu",
         "rf2": "rf2", "scssoftware": "scs", "xplane": "xplane"}


def inventory(doc):
    out = {}
    for item in doc["tests"]:
        name = item["name"]
        if not re.fullmatch(r"[a-zA-Z0-9_-]+", name) or name in out:
            raise ValueError(f"Unsafe or duplicate CTest name {name!r}")
        props = {p["name"]: p["value"] for p in item.get("properties", [])}
        if props.get("DISABLED"):
            raise ValueError(f"Disabled test {name}")
        out[name] = dict(serial=bool(props.get("RUN_SERIAL")),
                         gpu="gpu" in props.get("LABELS", []),
                         slots=int(props.get("PROCESSORS", 1)),
                         scratch=FIXTURE in props.get("FIXTURES_REQUIRED", []))
    if FIXTURE not in out or len(out) < 2:
        raise ValueError("Missing tests or scratch fixture")
    return out


def source_map(lines, entries):
    """Expand the test driver's aliases back to their actual CTest names."""
    mapping = {}
    for line in lines:
        name, path = line.split("\t")
        names = {name} & entries
        if name == "d3d12_multiview_test":
            names.update(k for k in entries if k.startswith(name + "_") or k == "d3d12_multiview_parts_test")
        for stem in ("framegen_paced_d3d12_hookup", "framegen_paced_d3d12_presenter"):
            if name == stem + "_test":
                names.update(k for k in entries if k.startswith(stem + "_"))
        if names:
            mapping.setdefault(path, set()).update(names)
    mapping["tests/mod_api_shim_test.cpp"] = {"mod_api_shim_test"} & entries
    return mapping


def select(catalog, mapping, paths, stage):
    """Focused runs give early feedback only. Unknown impacts require the full suite."""
    if stage not in STAGES:
        raise ValueError("Unknown stage")
    names = set(catalog) - {FIXTURE}
    if stage in FULL or not paths:
        return names, ["fresh full inventory" if stage in FULL else "no changed paths, full inventory"]
    reasons, chosen = [], set()
    for path in sorted(set(paths)):
        parts = PurePosixPath(path).parts
        direct = mapping.get(path)
        pick = set()
        if direct:
            pick.update(direct)
            if stage == "area":
                for name in direct:
                    family = name.split("_")[0]
                    pick.update(k for k in names if k.startswith(family + "_"))
        elif path.startswith(("src/layer/framegen_paced/", "src/layer/framegen_paced_d3d12/")):
            if stage == "iterate":
                pick = names & {"verification_clock_test", "framegen_paced_test",
                                "framegen_paced_d3d12_test", "framegen_paced_d3d12_hookup_test"}
                # Timing math can be exercised without waiting for a virtual headset.
                if parts[-1] not in {"automatic.h", "automatic_need.h", "pace.h", "refresh_watch.h", "rules.h"}:
                    pick.update(k for k in names if k.startswith("framegen_paced_"))
            else:
                pick = {k for k in names if "framegen" in k or k == "verification_clock_test"}
        elif len(parts) >= 4 and parts[:2] == ("src", "games") and parts[2] in GAMES:
            prefix = GAMES[parts[2]] + "_"
            own = {k for k in names if k.startswith(prefix)}
            if own:
                pick = own | (names & {"mod_schema_test", "mod_api_test", "game_settings_snapshot_test"})
                if stage == "area" or "framegen" in path:
                    pick.update(k for k in names if "framegen" in k or k.startswith("sdk_abi1_"))
        elif path.startswith("src/launcher/"):
            if "launcher_test" in names:
                pick = {k for k in names if k.startswith("launcher_") or k in {
                    "lang_test", "game_settings_snapshot_test", "mod_schema_test", "ini_known_keys_test"}}
                if stage == "area":
                    pick.update(k for k in names if "settings" in k or "report" in k)
        elif path.startswith("src/engine/multiview/") or path.startswith("tests/multiview/"):
            pick = {k for k in names if "multiview" in k or k.startswith("dxil_rewrite")}
            if stage == "area":
                pick.update(k for k in names if k.startswith(("ace_", "framegen_paced_d3d12_")))
        if not pick or not pick <= names:
            return names, [f"{path} has no complete mapping, full inventory"]
        reasons.append(f"{path} -> {len(pick)} tests")
        chosen.update(pick)
    return chosen, reasons


def batches(catalog, chosen, jobs):
    if not chosen or not chosen <= catalog.keys() or FIXTURE in chosen or jobs < 1:
        raise ValueError("Invalid selection or parallelism")
    lanes = {"parallel": [], "isolated": [], "timing": []}
    for name in sorted(chosen):
        if catalog[name]["serial"]:
            lane = "timing"
        elif name in ISOLATE or name.startswith("d3d12_multiview_test_sky-"):
            lane = "isolated"
        else:
            lane = "parallel"
        lanes[lane].append(name)
    for lane, cases in lanes.items():
        if cases:
            yield lane, jobs if lane == "parallel" else 1, cases


def expected(catalog, cases):
    return set(cases) | ({FIXTURE} if any(catalog[n]["scratch"] for n in cases) else set())


def expression(cases):
    # Every name has been validated by inventory(). Use exact names including hyphens.
    return "^(" + "|".join(sorted(cases)) + ")$"
