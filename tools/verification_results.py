"""Read CTest results as local evidence. Missing, failed and skipped are distinct."""
import hashlib
import json
import math
import os
import re
import xml.etree.ElementTree as ET
from collections import Counter

from verification_plan import FIXTURE, FULL

VERSION = 1


def digest(path):
    with path.open("rb") as f:
        h = hashlib.sha256()
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
        return h.hexdigest()


def values_hash(data):
    return hashlib.sha256(json.dumps(data, sort_keys=True).encode()).hexdigest()


def save(path, data):
    tmp = path.with_suffix(".pending")
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def definitions(build):
    return {name: digest(build / name) for name in ("CTestTestfile.cmake", "verification-sources.tsv")}


def binaries(build):
    folder = build / "Release"
    result = {p.relative_to(folder).as_posix(): digest(p) for p in folder.rglob("*")
              if p.is_file() and (p.suffix.lower() in {".dll", ".exe"} or
                                  (p.parent.parent == folder / "mods" and
                                   p.name in {"mod.json", "layout.json", "settings.json"}))}
    if not {"sim_qvfr_tests.exe", "sim-qvfr.dll", "sim-qvfr-launcher.exe"} <= result.keys():
        raise ValueError("Incomplete Release build")
    return result


def cases(xml, expected):
    root = ET.parse(xml).getroot()
    out = {}
    if root.tag != "testsuite" or int(root.attrib["tests"]) != len(expected):
        raise ValueError(f"Unexpected CTest count in {xml.name}")
    for item in root.findall("testcase"):
        name = item.attrib["name"]
        secs = float(item.attrib["time"])
        if name in out or name not in expected or not math.isfinite(secs) or secs < 0:
            raise ValueError(f"Invalid case {name} in {xml.name}")
        status = item.attrib["status"]
        if item.find("failure") is not None or item.find("error") is not None or status == "fail":
            result = "fail"
        elif item.find("skipped") is not None or status != "run":
            result = "skipped"
        else:
            result = "pass"
        out[name] = dict(seconds=secs, result=result)
    if out.keys() != expected:
        raise ValueError(f"Incomplete CTest selection in {xml.name}")
    for field, kind in (("failures", "fail"), ("skipped", "skipped")):
        if int(root.attrib[field]) != sum(x["result"] == kind for x in out.values()):
            raise ValueError(f"Inconsistent {field} in {xml.name}")
    if int(root.attrib.get("disabled", 0)) or int(root.attrib.get("errors", 0)):
        raise ValueError("Disabled or erroneous tests")
    return out


def coverage(batches, expected):
    merged = {}
    for batch in batches:
        for name, item in batch["cases"].items():
            prev = merged.get(name)
            if prev is not None and name != FIXTURE:
                raise ValueError(f"Overlapping selection {name}")
            if not prev or prev["result"] == "pass":
                merged[name] = item
    if merged.keys() != set(expected):
        raise ValueError("Selected tests differ from actual coverage")
    return {kind: sorted(k for k, v in merged.items() if v["result"] == kind)
            for kind in ("pass", "fail", "skipped")}


def previous(folder, run_id):
    if not re.fullmatch("[0-9a-f]{32}", run_id):
        raise ValueError("Invalid verification ID")
    path = folder / run_id / "report.json"
    record = read(path)
    if record["id"] != run_id or record["version"] != VERSION:
        raise ValueError("Mismatched verification record")
    return record


def retry_cases(record, identity):
    if record.get("identity") != identity or record.get("state") != "failed" or record.get("diagnostic"):
        raise ValueError("Retry needs the original failed run on unchanged inputs")
    failed = set(record["coverage"]["fail"])
    if not failed or FIXTURE in failed or record["coverage"]["skipped"]:
        raise ValueError("Resolve fixture or missing coverage first")
    return failed


def progress(folder):
    """Advisory snapshot. Only checked JUnit results can qualify a run."""
    marker = read(folder / "latest.json")
    run_id, state = marker["id"], marker["state"]
    if not re.fullmatch("[0-9a-f]{32}", run_id):
        raise ValueError("Invalid verification ID")
    run = folder / run_id
    data = dict(id=run_id, state=state)
    if state != "running":
        report = previous(folder, run_id)
        coverage = report.get("coverage", {})
        return dict(data, wall_seconds=report.get("wall_seconds"), selected=len(report.get("selected", [])),
                    passed=len(coverage.get("pass", [])), failed=coverage.get("fail"), skipped=coverage.get("skipped"))
    if not (run / "report.json").exists():
        return dict(data, lane="scan" if (run / "scan.log").exists() else "build")
    report = previous(folder, run_id)
    selected = set(report["selected"])
    finished = {k for b in report["batches"] for k in b["cases"]}
    lane, active = "preflight", set()
    for name in ("timing", "isolated", "parallel"):
        path = run / (name + ".log")
        if not path.exists():
            continue
        lane = name
        with path.open(encoding="utf-8", errors="replace") as log:
            for line in log:
                if start := re.match(r"^\s*Start\s+\d+:\s+([\w-]+)\s*$", line):
                    active.add(start[1])
                elif end := re.match(r"^\s*\d+/\d+ Test\s+#\d+:\s+([\w-]+)\s", line):
                    finished.add(end[1])
                    active.discard(end[1])
        break
    return dict(data, lane=lane, selected=len(selected), finished=len(selected & finished),
                active=sorted(selected & active))


def history(folder):
    """Never combine results for acceptance. Retries are observations linked to a failed parent."""
    rows, failures, intermittent = [], Counter(), Counter()
    for path in folder.glob("*/report.json"):
        report = previous(folder, path.parent.name)
        batches = report["batches"]
        case_data = [(test["seconds"], name) for b in batches for name, test in b["cases"].items()
                     if name != FIXTURE]
        if not report["diagnostic"]:
            failures.update(report.get("coverage", {}).get("fail", []))
        if report.get("retry") and report["state"] == "diagnostic-pass":
            parent = previous(folder, report["retry"])
            expected = retry_cases(parent, report["identity"])
            if expected != set(report["coverage"]["pass"]) - {FIXTURE}:
                raise ValueError("Diagnostic is not an exact retry")
            intermittent.update(expected)
        rows.append(dict(start=report["started"], id=report["id"], state=report["state"],
                         stage=report["stage"], wall=report.get("wall_seconds"),
                         build=report.get("build_seconds"), scan=report.get("scan_seconds"),
                         lanes={b["lane"]: b["seconds"] for b in batches},
                         longest=sorted(case_data, reverse=True)[:5]))
    return dict(runs=sorted(rows, key=lambda row: row["start"]), first_failures=dict(failures),
                passed_on_retry=dict(intermittent))


def package_note(build, current_source, staged=None):
    folder = build / "verification"
    marker = read(folder / "latest.json")
    report = previous(folder, marker["id"])
    run = folder / report["id"]
    if (marker.get("state") != "passed" or report["state"] != "passed" or
            marker["sha256"] != digest(run / "report.json") or
            report["stage"] not in FULL or report["diagnostic"] or not report["scan"]):
        raise ValueError("Need fresh complete integration verification for this build")
    ident = report["identity"]
    if definitions(build) != ident.get("definitions"):
        raise ValueError("Test definitions changed since verification")
    if (binaries(build) != ident["binaries"] or digest(build / "CMakeCache.txt") != ident["cache"]
            or current_source != ident["source"]):
        raise ValueError("Sources, configuration or binaries changed since verification")
    if staged:
        # Check the copies before package.ps1 stamps its SDK version into mod.json.
        copies = {"sim-qvfr.dll": "layer/sim-qvfr.dll", "sim-qvfr-launcher.exe": "sim-qvfr-launcher.exe"}
        required = {k for k in ident["binaries"] if k.startswith("mods/")}
        actual = {p.relative_to(staged).as_posix() for p in (staged / "mods").rglob("*") if p.is_file()}
        if required != actual:
            raise ValueError("Staged mod inventory differs from the verified build")
        copies.update({k: k for k in required})
        for name, relative in copies.items():
            if ident["binaries"].get(name) != digest(staged / relative):
                raise ValueError(f"Staged file differs from verified build: {relative}")
    last = build / "Testing" / "Temporary" / "LastTest.log"
    if report["last"] != [last.stat().st_mtime_ns, digest(last)]:
        raise ValueError("Another test run followed verification")
    for batch in report["batches"]:
        xml = run / (batch["lane"] + ".xml")
        if digest(xml) != batch["sha256"] or cases(xml, set(batch["cases"])) != batch["cases"] or batch["exit"]:
            raise ValueError("Test evidence changed")
    results = coverage(report["batches"], ident["inventory"])
    if results != report["coverage"] or results["fail"] or results["skipped"] or not results["pass"]:
        raise ValueError("Incomplete verification")
    count = len(results["pass"])
    return f"{report['stage']} verification: {count}/{count} distinct CTest entries passed, 0 skipped, no retries in this run"
