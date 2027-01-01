"""Local, opt-in verification. Use verify.ps1 to acquire the machine lock first."""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import uuid
import xml.etree.ElementTree as ET
from datetime import datetime, timezone
from pathlib import Path

import verification_plan as plan
import verification_results as results

ROOT = Path(__file__).resolve().parents[1]


def git(*args):
    return subprocess.check_output(["git", "--no-optional-locks", *args], cwd=ROOT).decode("utf-8")


def changes(base):
    # Include both sides of a rename. A deleted or unknown entry must widen the plan.
    ref = git("rev-parse", "--verify", "--end-of-options", base + "^{commit}").strip()
    if git("ls-files", "-u"):
        raise ValueError("Resolve index conflicts before verification")
    paths = git("diff", "--no-renames", "--name-only", "-z", ref, "--")
    paths += git("ls-files", "--others", "--exclude-standard", "-z")
    return ref, sorted(set(filter(None, paths.split("\0"))))


def source():
    # Hash contents, not HEAD alone. Staging or committing the tested bytes is harmless.
    files = git("ls-files", "-z", "--cached", "--others", "--exclude-standard")
    files = sorted(set(filter(None, files.split("\0"))))
    return results.values_hash({f: results.digest(ROOT / f) if (ROOT / f).is_file() else None for f in files})


def context():
    # The two scene selectors must never leak into a normal verification.
    keys = ("SQVFR_HOOKUP_ONLY", "SQVFR_HOOKUP_PART", "SQVFR_HOOKUP_CHECK_PARTS",
            "SQVFR_PRESENTER_ONLY", "SQVFR_PRESENTER_PART", "SIM_QVFR_TEST",
            "SIM_QVFR_TEST_DEVICE", "SIM_QVFR_TEST_PART", "SIM_QVFR_TEST_PRIORITY", "SQVFR_VERIFY_BATCH")
    if any(os.environ.get(key) for key in keys):
        raise ValueError("Clear inherited scene selectors, test priority and device overrides")
    return results.values_hash({k: v for k, v in os.environ.items()
                                if k.startswith(("SQVFR_", "SIM_QVFR_"))})


def list_tests(build, *filters):
    # Even --show-only replaces Testing/Temporary/LastTest.log. Keep CTest's own
    # scratch files separate while it reads the real tree and its subdirectories.
    with tempfile.TemporaryDirectory(dir=build, prefix="ctest-inventory-") as scratch:
        (Path(scratch) / "CTestTestfile.cmake").write_text("subdirs(..)\n", encoding="utf-8")
        raw = subprocess.check_output(["ctest", "--test-dir", scratch, "-C", "Release",
                                       "--show-only=json-v1", *filters], cwd=ROOT)
        doc = json.loads(raw)
        # Default working directories may contain the disposable directory and
        # a literal "..". Restore CTest's original spelling for stable identities.
        alias = (Path(scratch) / "..").as_posix()
        for test in doc["tests"]:
            for prop in test.get("properties", []):
                if prop["name"] == "WORKING_DIRECTORY" and prop["value"].startswith(alias):
                    prop["value"] = build.as_posix() + prop["value"][len(alias):]
        return doc


def catalog(build):
    doc = list_tests(build)
    inv = plan.inventory(doc)
    src = (build / "verification-sources.tsv").read_text(encoding="utf-8").splitlines()
    return inv, plan.source_map(src, set(inv)), results.values_hash(doc["tests"])


def check_tree(build):
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    home = re.search(r"^CMAKE_HOME_DIRECTORY:INTERNAL=(.+)$", cache, re.M)
    if not home or Path(home[1]).resolve() != ROOT:
        raise ValueError("Build directory belongs to another checkout")
    return results.digest(build / "CMakeCache.txt")


def check_output(build):
    # Never let report files or CMake outputs become changed inputs. Also exclude .git.
    if build.is_relative_to(ROOT):
        name = build.relative_to(ROOT).as_posix()
        if name == "." or name.split("/")[0].lower() == ".git" or git("ls-files", "-z", "--", name):
            raise ValueError("Build directory overlaps repository inputs")
        if subprocess.run(["git", "check-ignore", "-q", "--", name + "/"], cwd=ROOT).returncode:
            raise ValueError("Use a Git-ignored build directory such as build/")
    elif ROOT.is_relative_to(build):
        raise ValueError("Build directory contains the source tree")


def sdk_features(build):
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    active = {}
    for key, header in (("NGX", "include/nvsdk_ngx.h"),
                        ("FFX", "Kits/FidelityFX/upscalers/include/ffx_upscale.h")):
        path = re.search(rf"^{key}_SDK_DIR:PATH=(.+)$", cache, re.M)
        active[key] = bool(path and (Path(path[1]) / header).is_file())
    return active


def timed(cmd, log, env=None):
    start = time.perf_counter()
    with log.open("xb") as f:
        proc = subprocess.run(cmd, cwd=ROOT, stdout=f, stderr=subprocess.STDOUT, env=env)
    elapsed = round(time.perf_counter() - start, 3)
    print(f"verify: {log.stem} {elapsed:.2f}s, exit {proc.returncode}", flush=True)
    if proc.returncode:
        print("\n".join(log.read_text(encoding="utf-8", errors="replace").splitlines()[-16:]), flush=True)
    return proc.returncode, elapsed


def powershell(script, *args):
    return ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", ROOT / script, *args]


def run_batch(build, folder, inv, lane, jobs, tests, scene, fast_probe):
    xml = folder / (lane + ".xml")
    command = ["ctest", "--test-dir", build, "-C", "Release", "--no-tests=error",
               "--output-on-failure", "-j", str(jobs), "-R", plan.expression(tests)]
    wanted = plan.expected(inv, tests)
    before = list_tests(build, "-R", plan.expression(tests))
    actual = [t["name"] for t in before["tests"]]
    if sorted(actual) != sorted(wanted):
        raise ValueError(f"{lane}: unexpected preflight selection")
    env = os.environ.copy()
    if fast_probe and "scs_pass_probe_test" in tests:
        env["SQVFR_VERIFY_BATCH"] = "1"
    if scene:
        key = "SQVFR_HOOKUP_ONLY" if "_hookup_" in tests[0] else "SQVFR_PRESENTER_ONLY"
        env[key] = scene
    print(f"verify: {lane} {len(tests)} cases, {jobs} slots", flush=True)
    code, elapsed = timed(command + ["--test-output-size-passed", "1048576", "--test-output-size-failed",
                                     "2097152", "--output-junit", xml], folder / (lane + ".log"), env)
    data = results.cases(xml, wanted)
    if (code != 0) != any(x["result"] == "fail" for x in data.values()):
        raise ValueError(f"{lane}: CTest exit and evidence disagree")
    return dict(lane=lane, jobs=jobs, exit=code, seconds=elapsed, cases=data, sha256=results.digest(xml))


def target_for(stage, paths):
    if stage != "iterate" or not paths or not all(p.startswith("tests/") and p.endswith(".cpp") for p in paths):
        return None
    if "tests/mod_api_shim_test.cpp" in paths:
        return "mod_api_shim_test" if len(paths) == 1 else None
    return "sim_qvfr_tests"


def choose(args, paths, inv, mapping):
    if args.case:
        if args.case not in inv or args.case == plan.FIXTURE:
            raise ValueError("Unknown case")
        if args.scene and not (re.fullmatch("[a-z0-9_]{1,100}", args.scene)
                               and re.fullmatch(r"framegen_paced_d3d12_(hookup_[a-z_]+|presenter(_refresh)?)_test", args.case)):
            raise ValueError("Scene selection requires a D3D12 hookup or presenter entry")
        return {args.case}, ["isolated diagnostic"]
    return plan.select(inv, mapping, paths, args.stage)


def missing_inputs(chosen):
    # A full run with no replay data can only end in a skip. Report that before
    # spending time in other suites. CTest still checks the contents itself.
    if "framegen_paced_d3d12_dump_replay_test" in chosen:
        folder = Path(os.getenv("SQVFR_PACED_DUMP_DIR", ""))
        if not folder.is_absolute() or not folder.is_dir():
            return ["Set SQVFR_PACED_DUMP_DIR to an absolute directory of trusted offline replay data"]
        # The replay examines the root itself and its immediate children. Check only
        # names and file presence here. C++ verifies timestamps and actual images.
        seen = set()
        for frame in (folder, *folder.glob("framegen-paced-dump-*")):
            match = re.match(r"framegen-paced-dump-([0-9]+)", frame.name)
            if match and (frame / "inputs.txt").is_file():
                number = int(match[1])
                if number - 1 in seen or number + 1 in seen:
                    break
                seen.add(number)
        else:
            return ["SQVFR_PACED_DUMP_DIR needs consecutive framegen-paced-dump-<frame> folders with inputs.txt"]
        coords = os.getenv("SQVFR_PACED_DUMP_BOX", "").split()
        if (len(coords) == 4 and all(re.fullmatch(r"[+-]?[0-9]{1,10}", c) for c in coords)
                and all(-2147483648 <= int(c) <= 2147483647 for c in coords)):
            x0, y0, x1, y1 = map(int, coords)
            if x1 > x0 and y1 > y0:
                return []
        return ["Set SQVFR_PACED_DUMP_BOX to four integers 'x0 y0 x1 y1' enclosing the replay measurement area"]
    return []


def run(args):
    build = args.build.resolve()
    if args.status:
        print(json.dumps(results.progress(build / "verification"), indent=2))
        return 0
    if args.history:
        print(json.dumps(results.history(build / "verification"), indent=2))
        return 0
    if args.note:
        check_tree(build)
        print(results.package_note(build, source(), args.staged))
        return 0
    check_output(build)
    if args.jobs < 0 or args.test_jobs < 1 or (args.scene and not args.case):
        raise ValueError("Invalid slots or scene request")
    if (args.case or args.retry) and args.stage in plan.FULL:
        raise ValueError("A diagnostic cannot be an integration gate")
    environment = context()
    ref, paths = changes(args.base)
    folder = build / "verification"
    if (build / "CMakeCache.txt").exists():
        check_tree(build)
    if args.plan:
        if args.retry:
            raise ValueError("Use the previous report to inspect failures")
        check_tree(build)
        inv, mapping, _ = catalog(build)
        chosen, reasons = choose(args, paths, inv, mapping)
        print(json.dumps(dict(base=ref, reasons=reasons, missing=missing_inputs(chosen),
                              batches=list(plan.batches(inv, chosen, 1 if args.case else args.test_jobs))),
                         indent=2))
        return 0
    start = time.perf_counter()
    run_id = uuid.uuid4().hex
    work = folder / run_id
    work.mkdir(parents=True)
    marker = folder / "latest.json"
    diag = bool(args.retry or args.case)
    record = dict(id=run_id, version=results.VERSION, started=datetime.now(timezone.utc).isoformat(),
                  base=ref, revision=git("rev-parse", "HEAD").strip(), paths=paths,
                  stage=args.stage, diagnostic=diag, retry=args.retry, scene=args.scene, jobs=args.jobs,
                  test_jobs=args.test_jobs, state="incomplete", scan=False, batches=[])
    print(f"verify: evidence {work}", flush=True)
    results.save(marker, {"id": run_id, "state": "running"})
    try:
        initial = source()
        if not args.retry:
            target = target_for(args.stage, paths) if not diag else None
            if target:
                if (build / "verification-sources.tsv").is_file():
                    known, owners, _ = catalog(build)
                    if any(not owners.get(path) for path in paths):
                        target = None
                else:
                    target = None
            # Ninja checks the current dependency graph even on a warm build.
            cmd = powershell("build.ps1", "-BuildDirectory", build, "-Jobs", str(args.jobs), "-NoScan")
            if target:
                cmd.extend(["-Target", target])
            record["target"] = target or "all"
            code, record["build_seconds"] = timed(cmd, work / "build.log")
            if code:
                raise ValueError("Build failed")
        cache = check_tree(build)
        inv, mapping, signature = catalog(build)
        features = sdk_features(build)
        print(f"verify: Release SDKs {features}", flush=True)
        identity = dict(source=initial, cache=cache, environment=environment, test_plan=signature, sdk=features,
                        inventory=sorted(inv), binaries=results.binaries(build), definitions=results.definitions(build))
        record["identity"] = identity
        if args.retry:
            prev = results.previous(folder, args.retry)
            chosen = results.retry_cases(prev, identity)
            record["fast_probe"] = prev["fast_probe"]
            reasons = ["only original failures, no rebuild"]
        else:
            chosen, reasons = choose(args, paths, inv, mapping)
            record["fast_probe"] = (args.stage == "iterate" and "scs_pass_probe_test" in chosen
                                    and len(chosen) < len(inv) - 1 and not os.getenv("SQVFR_VERIFY_NO_BATCH"))
            if ((target == "sim_qvfr_tests" and "mod_api_shim_test" in chosen) or
                    (target == "mod_api_shim_test" and chosen != {"mod_api_shim_test"})):
                raise ValueError("Test selection widened after configuration. Run the area stage.")
        record.update(reasons=reasons, selected=sorted(plan.expected(inv, chosen)))
        if missing := missing_inputs(chosen):
            record["missing"] = missing
            raise ValueError(", ".join(missing))
        print(f"verify: {len(chosen)}/{len(inv)-1} cases, {', '.join(reasons[:4])}", flush=True)
        code, record["scan_seconds"] = timed(powershell("tools/defender_scan.ps1", "-Folder", build / "Release"),
                                              work / "scan.log")
        if code or b"defender_scan: clean" not in (work / "scan.log").read_bytes():
            raise ValueError("Defender did not report a clean scan")
        record["scan"] = True
        for lane, count, cases in plan.batches(inv, chosen, 1 if diag else args.test_jobs):
            results.save(work / "report.json", record)
            record["batches"].append(run_batch(build, work, inv, lane, count, cases, args.scene,
                                               record["fast_probe"]))
        final = results.coverage(record["batches"], record["selected"])
        record["coverage"] = final
        if args.retry and set(final["pass"] + final["fail"] + final["skipped"]) - {plan.FIXTURE} != chosen:
            raise ValueError("Retry scope changed")
        if (source() != initial or results.binaries(build) != identity["binaries"]
                or results.definitions(build) != identity["definitions"]
                or check_tree(build) != cache or catalog(build)[2] != signature):
            raise ValueError("Inputs changed during verification")
        last = build / "Testing" / "Temporary" / "LastTest.log"
        record["last"] = [last.stat().st_mtime_ns, results.digest(last)]
        clean = not final["fail"] and not final["skipped"]
        record["state"] = ("diagnostic-pass" if diag else "passed") if clean else "failed"
        print(f"verify: {len(final['pass'])}/{len(record['selected'])} distinct entries passed, "
              f"failed {final['fail']}, skipped {final['skipped']}")
        if args.retry and clean:
            print("verify: intermittent failure, original run remains failed")
        return 0 if clean else 1
    finally:
        record["wall_seconds"] = round(time.perf_counter() - start, 3)
        results.save(work / "report.json", record)
        results.save(marker, dict(id=run_id, state=record["state"], sha256=results.digest(work / "report.json")))
        for seconds, name in sorted(((c["seconds"], k) for b in record["batches"]
                                     for k, c in b["cases"].items() if k != plan.FIXTURE), reverse=True)[:5]:
            print(f"verify: {name} {seconds:.2f}s")
        print(f"verify: {record['state']} in {record['wall_seconds']:.2f}s", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--build", type=Path, required=True)
    p.add_argument("--stage", choices=plan.STAGES, default="iterate")
    p.add_argument("--base", default="origin/development")
    p.add_argument("--jobs", type=int, default=0)
    p.add_argument("--test-jobs", type=int, default=12)
    p.add_argument("--plan", action="store_true")
    p.add_argument("--note", action="store_true")
    p.add_argument("--staged", type=Path)
    p.add_argument("--history", action="store_true")
    p.add_argument("--status", action="store_true")
    p.add_argument("--scene")
    scope = p.add_mutually_exclusive_group()
    scope.add_argument("--retry")
    scope.add_argument("--case")
    try:
        sys.exit(run(p.parse_args()))
    except (KeyError, OSError, ValueError, ET.ParseError, subprocess.CalledProcessError) as exc:
        sys.exit("verify: " + str(exc))
