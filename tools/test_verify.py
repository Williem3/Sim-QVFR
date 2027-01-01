"""Run with python -B tools/test_verify.py. Uses temporary fixtures only."""
import argparse
import contextlib
import copy
import io
import os
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path
from unittest.mock import patch

import verification_plan as plan
import verification_results as results
import verify


def entry(name, **kwargs):
    return {"name": name, "properties": [{"name": key, "value": v} for key, v in kwargs.items()]}


def fixture():
    tests = [entry(plan.FIXTURE)]
    for name in ("verification_clock_test", "ac_test", "ac_variant_test", "acc_test", "mod_schema_test", "scs_pass_probe_test",
                 "framegen_paced_test", "framegen_paced_d3d12_test", "d3d12_multiview_test_sky-a",
                 "framegen_paced_d3d12_hookup_test", "d3d12_multiview_parts_test", "mod_api_test",
                 "framegen_paced_d3d12_hookup_rest_d_test", "launcher_test", "launcher_state_test"):
        tests.append(entry(name, FIXTURES_REQUIRED=[plan.FIXTURE], RUN_SERIAL="_rest_d" in name))
    return {"tests": tests}


def xml(path, status):
    suite = ET.Element("testsuite", tests=str(len(status)), failures=str(list(status.values()).count("fail")),
                       skipped=str(list(status.values()).count("notrun")), disabled="0")
    for name, state in status.items():
        child = ET.SubElement(suite, "testcase", name=name, status=state, time="0.012")
        if state == "fail":
            ET.SubElement(child, "failure")
        if state == "notrun":
            ET.SubElement(child, "skipped")
    ET.ElementTree(suite).write(path)


class Selection(unittest.TestCase):
    def setUp(self):
        self.inv = plan.inventory(fixture())
        self.all = set(self.inv) - {plan.FIXTURE}
        self.mapping = plan.source_map(["ac_test\ttests/ac.cpp", "ac_variant_test\ttests/ac.cpp",
                                        "d3d12_multiview_test\ttests/mv.cpp",
                                        "framegen_paced_d3d12_hookup_test\ttests/hook.cpp"], self.all)

    def pick(self, *paths, stage="iterate"):
        return plan.select(self.inv, self.mapping, paths, stage)[0]

    def test_variants(self):
        self.assertEqual(self.pick("tests/ac.cpp"), {"ac_test", "ac_variant_test"})

    def test_multiview(self):
        self.assertEqual(self.pick("tests/mv.cpp"), {"d3d12_multiview_test_sky-a", "d3d12_multiview_parts_test"})

    def test_hookup(self):
        self.assertEqual(self.pick("tests/hook.cpp"), {"framegen_paced_d3d12_hookup_test",
                                                       "framegen_paced_d3d12_hookup_rest_d_test"})

    def test_mixed(self):
        chosen = self.pick("src/games/ac/mod.cpp", "src/games/acc/mod.cpp")
        self.assertEqual(chosen, {"ac_test", "ac_variant_test", "mod_api_test", "acc_test", "mod_schema_test"})

    def test_no_accidental_prefix(self):
        self.assertNotIn("acc_test", self.pick("src/games/ac/mod.cpp"))

    def test_timing_widens(self):
        source = "src/layer/framegen_paced/automatic.h"
        self.assertIn("verification_clock_test", self.pick(source))
        slow = "framegen_paced_d3d12_hookup_rest_d_test"
        self.assertNotIn(slow, self.pick(source))
        self.assertIn(slow, self.pick(source, stage="area"))
        self.assertIn(slow, self.pick("src/layer/framegen_paced/engine.cpp"))

    def test_unmapped_full(self):
        for path in ("sdk/header.h", "src/mod_api/mod_api.h", "build.ps1", "tests/missing.cpp",
                     "src/engine/core.h", "src/games/missing/mod.cpp", "CMakeLists.txt", "tests/test_util.h"):
            with self.subTest(path=path):
                self.assertEqual(self.pick("tests/ac.cpp", path), self.all)
        self.assertEqual(self.pick(), self.all)

    def test_all_final_stages(self):
        for stage in ("merge", "integration", "release"):
            self.assertEqual(self.pick("tests/ac.cpp", stage=stage), self.all)
            self.assertIsNone(verify.target_for(stage, ["tests/ac.cpp"]))

    def test_build_targets(self):
        self.assertEqual(verify.target_for("iterate", ["tests/ac.cpp"]), "sim_qvfr_tests")
        self.assertEqual(verify.target_for("iterate", ["tests/mod_api_shim_test.cpp"]), "mod_api_shim_test")
        self.assertIsNone(verify.target_for("area", ["tests/mod_api_shim_test.cpp"]))
        self.assertIsNone(verify.target_for("iterate", ["src/launcher/main.cpp"]))

    def test_lanes(self):
        batches = list(plan.batches(self.inv, self.all, 8))
        self.assertEqual([n for _, n, _ in batches], [8, 1, 1])
        self.assertIn("launcher_state_test", batches[1][2])
        self.assertIn("framegen_paced_d3d12_hookup_rest_d_test", batches[2][2])
        self.assertEqual(sorted(k for _, _, group in batches for k in group), sorted(self.all))
        for _, _, group in batches:
            self.assertIn(plan.FIXTURE, plan.expected(self.inv, group))

    def test_malformed(self):
        for bad in (entry("bad.*"), entry("ac_test"), entry("disabled", DISABLED=True)):
            data = fixture()
            data["tests"].append(bad)
            with self.assertRaises(ValueError):
                plan.inventory(data)
        with self.assertRaises(ValueError):
            plan.inventory({"tests": []})
        with self.assertRaises(ValueError):
            list(plan.batches(self.inv, set(), 4))

    def test_environment(self):
        for key in ("SQVFR_HOOKUP_ONLY", "SQVFR_PRESENTER_PART", "SIM_QVFR_TEST_DEVICE", "SIM_QVFR_TEST"):
            with patch.dict(os.environ, {key: "1"}), self.assertRaises(ValueError):
                verify.context()

    def test_listing_preserves_last_test(self):
        with tempfile.TemporaryDirectory() as name:
            build = Path(name)
            last = build / "Testing/Temporary/LastTest.log"
            last.parent.mkdir(parents=True)
            last.write_text("actual test results")
            (build / "verification-sources.tsv").write_text("ac_test\ttests/ac.cpp\n")
            stamp = last.stat().st_mtime_ns

            def list_tests(cmd, **kwargs):
                self.assertIn("--show-only=json-v1", cmd)
                folder = Path(cmd[cmd.index("--test-dir") + 1])
                # Even CTest's listing mode writes an empty LastTest.log.
                log = folder / "Testing/Temporary/LastTest.log"
                log.parent.mkdir(parents=True, exist_ok=True)
                log.write_text("empty listing")
                doc = fixture()
                doc["tests"][0]["properties"].append(
                    dict(name="WORKING_DIRECTORY", value=(folder / "..").as_posix()))
                return verify.json.dumps(doc)

            with patch.object(verify.subprocess, "check_output", side_effect=list_tests):
                first, _, signature = verify.catalog(build)
                self.assertEqual(first, self.inv)
                self.assertEqual(verify.catalog(build)[2], signature)
            self.assertEqual(last.read_text(), "actual test results")
            self.assertEqual(last.stat().st_mtime_ns, stamp)
            self.assertEqual({p.name for p in build.iterdir()}, {"Testing", "verification-sources.tsv"})

    def test_scene(self):
        args = argparse.Namespace(case="ac_test", scene="anything")
        with self.assertRaises(ValueError):
            verify.choose(args, [], self.inv, {})
        args.case = "framegen_paced_d3d12_hookup_rest_d_test"
        self.assertEqual(verify.choose(args, [], self.inv, {})[0], {args.case})
        args.scene = "one,two"
        with self.assertRaises(ValueError):
            verify.choose(args, [], self.inv, {})

    def test_replay_preflight(self):
        replay = {"framegen_paced_d3d12_dump_replay_test"}
        with tempfile.TemporaryDirectory() as name, patch.dict(os.environ, clear=True):
            self.assertFalse(verify.missing_inputs({"ac_test"}))
            self.assertIn("SQVFR_PACED_DUMP_DIR", verify.missing_inputs(replay)[0])
            for invalid in (".", "absent", str(Path(name) / "absent"), name):
                os.environ["SQVFR_PACED_DUMP_DIR"] = invalid
                self.assertTrue(verify.missing_inputs(replay))
            frame = Path(name) / "framegen-paced-dump-1"
            frame.mkdir()
            self.assertTrue(verify.missing_inputs(replay))
            (frame / "inputs.txt").write_text("synthetic")
            os.environ["SQVFR_PACED_DUMP_BOX"] = "2 3 9 10"
            self.assertTrue(verify.missing_inputs(replay))  # One dump can never make a pair.
            other = Path(name) / "framegen-paced-dump-3"
            other.mkdir()
            (other / "inputs.txt").write_text("synthetic")
            self.assertTrue(verify.missing_inputs(replay))  # Frame 2 is absent.
            other.rename(Path(name) / "framegen-paced-dump-0002")
            self.assertFalse(verify.missing_inputs(replay))
            os.environ["SQVFR_PACED_DUMP_DIR"] = str(frame)
            self.assertTrue(verify.missing_inputs(replay))  # Siblings are outside this root.
            nested = frame / "framegen-paced-dump-2"
            nested.mkdir()
            (nested / "inputs.txt").write_text("synthetic")
            self.assertFalse(verify.missing_inputs(replay))

    def test_replay_needs_a_usable_box(self):
        replay = {"framegen_paced_d3d12_dump_replay_test"}
        with tempfile.TemporaryDirectory() as name, patch.dict(os.environ, clear=True):
            os.environ["SQVFR_PACED_DUMP_DIR"] = name
            for i in (4, 5):
                frame = Path(name) / f"framegen-paced-dump-{i}"
                frame.mkdir()
                (frame / "inputs.txt").write_text("synthetic")
            self.assertIn("SQVFR_PACED_DUMP_BOX", verify.missing_inputs(replay)[0])
            for invalid in ("", "1 2 3", "a b c d", "1 1 1 2", "1 5 2 4", "1 1 2 3 4", "0 0 2147483648 1"):
                os.environ["SQVFR_PACED_DUMP_BOX"] = invalid
                self.assertIn("SQVFR_PACED_DUMP_BOX", verify.missing_inputs(replay)[0])
            os.environ["SQVFR_PACED_DUMP_BOX"] = "  10 20   30 40 "
            self.assertFalse(verify.missing_inputs(replay))


class Evidence(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.build = Path(tmp.name)
        self.folder = self.build / "verification"
        self.run = self.folder / ("f" * 32)
        self.run.mkdir(parents=True)
        self.last = self.build / "Testing/Temporary/LastTest.log"
        self.last.parent.mkdir(parents=True)
        self.last.write_text("one final batch")
        (self.build / "CMakeCache.txt").write_text("cache")
        (self.build / "CTestTestfile.cmake").write_text("tests")
        (self.build / "verification-sources.tsv").write_text("map")
        release = self.build / "Release"
        release.mkdir()
        for leaf in ("sim_qvfr_tests.exe", "sim-qvfr.dll", "sim-qvfr-launcher.exe"):
            (release / leaf).write_bytes(b"synthetic")
        self.batches = []
        for lane, name in (("parallel", "ac_test"), ("timing", "special_test")):
            path = self.run / (lane + ".xml")
            status = {plan.FIXTURE: "run", name: "run"}
            xml(path, status)
            self.batches.append(dict(cases=results.cases(path, set(status)), lane=lane, exit=0, sha256=results.digest(path)))
        names = [plan.FIXTURE, "ac_test", "special_test"]
        self.identity = dict(binaries=results.binaries(self.build), cache=results.digest(self.build / "CMakeCache.txt"),
                             inventory=names, source="original", definitions=results.definitions(self.build))
        self.record = dict(version=results.VERSION, id=self.run.name, identity=self.identity, stage="integration",
                           scan=True, diagnostic=False, state="passed", batches=self.batches,
                           coverage=results.coverage(self.batches, names),
                           last=[self.last.stat().st_mtime_ns, results.digest(self.last)])
        self.save()

    def save(self):
        results.save(self.run / "report.json", self.record)
        results.save(self.folder / "latest.json", dict(id=self.run.name, state="passed",
                                                      sha256=results.digest(self.run / "report.json")))

    def refuse(self, source="original"):
        with self.assertRaises((ValueError, OSError)):
            results.package_note(self.build, source)

    def test_union_and_shared_fixture(self):
        self.assertIn("3/3", results.package_note(self.build, "original"))

    def test_wrong_identity(self):
        self.refuse("new")
        (self.build / "Release/sim-qvfr.dll").write_bytes(b"changed")
        self.refuse()

    def test_added_binary(self):
        (self.build / "Release/other.dll").write_bytes(b"changed")
        self.refuse()

    def test_mod_metadata_drift(self):
        mod = self.build / "Release/mods/test"
        mod.mkdir(parents=True)
        for name in ("settings.json", "layout.json", "mod.json"):
            with self.subTest(name=name):
                file = mod / name
                file.write_text("original")
                self.identity["binaries"] = results.binaries(self.build)
                self.save()
                self.assertIn("3/3", results.package_note(self.build, "original"))
                file.write_text("edited")
                self.refuse()

    def test_staged_change(self):
        stage = self.build / "stage"
        (stage / "layer").mkdir(parents=True)
        (stage / "sim-qvfr-launcher.exe").write_bytes(b"synthetic")
        (stage / "layer/sim-qvfr.dll").write_bytes(b"synthetic")
        self.assertIn("3/3", results.package_note(self.build, "original", stage))
        (stage / "layer/sim-qvfr.dll").write_bytes(b"drift")
        with self.assertRaises(ValueError):
            results.package_note(self.build, "original", stage)

    def test_missing_staged_mod(self):
        mod = self.build / "Release/mods/test"
        mod.mkdir(parents=True)
        (mod / "test.dll").write_bytes(b"mod")
        self.identity["binaries"] = results.binaries(self.build)
        self.save()
        stage = self.build / "stage"
        (stage / "layer").mkdir(parents=True)
        (stage / "sim-qvfr-launcher.exe").write_bytes(b"synthetic")
        (stage / "layer/sim-qvfr.dll").write_bytes(b"synthetic")
        with self.assertRaisesRegex(ValueError, "inventory"):
            results.package_note(self.build, "original", stage)

    def test_changed_cache(self):
        (self.build / "CMakeCache.txt").write_text("other")
        self.refuse()

    def test_changed_test_definitions(self):
        for name in ("CTestTestfile.cmake", "verification-sources.tsv"):
            path = self.build / name
            original = path.read_bytes()
            path.write_text("changed")
            self.refuse()
            path.write_bytes(original)

    def test_progress_is_advisory(self):
        self.record["selected"] = self.identity["inventory"]
        self.record["batches"] = self.batches[:1]
        self.save()
        results.save(self.folder / "latest.json", dict(id=self.run.name, state="running"))
        (self.run / "timing.log").write_text(
            "    Start 3: test_scratch\n1/2 Test #3: test_scratch .... Passed 0.01 sec\n"
            "    Start 2: special_test\n    Start 7: unrelated\n")
        live = results.progress(self.folder)
        self.assertEqual(live["lane"], "timing")
        self.assertEqual(live["finished"], 2)
        self.assertEqual(live["active"], ["special_test"])
        self.assertEqual(live["selected"], 3)
        self.refuse()

    def test_progress_before_report(self):
        new_id = "b" * 32
        started = self.folder / new_id
        started.mkdir()
        (started / "build.log").write_text("building")
        results.save(self.folder / "latest.json", dict(id=new_id, state="running"))
        self.assertEqual(results.progress(self.folder)["lane"], "build")
        self.assertFalse((started / "report.json").exists())

    def test_last_rerun(self):
        self.last.write_text("new ctest run")
        self.refuse()

    def test_failed_or_partial(self):
        for key, value in (("stage", "iterate"), ("scan", False), ("state", "failed"), ("diagnostic", True)):
            before = self.record[key]
            self.record[key] = value
            self.save()
            self.refuse()
            self.record[key] = before

    def test_missing_case(self):
        self.batches.pop()
        self.save()
        self.refuse()

    def test_duplicate_case(self):
        self.batches.append(self.batches[0])
        self.save()
        self.refuse()

    def test_exit_code(self):
        self.batches[0]["exit"] = 8
        self.save()
        self.refuse()

    def test_changed_xml(self):
        xml(self.run / "parallel.xml", {"ac_test": "fail", plan.FIXTURE: "run"})
        self.refuse()

    def test_interrupted(self):
        results.save(self.folder / "latest.json", dict(id=self.run.name, state="running"))
        self.refuse()

    def test_report_changed(self):
        results.save(self.run / "report.json", {"id": "changed"})
        self.refuse()

    def test_malformed_report_id(self):
        with self.assertRaises(ValueError):
            results.previous(self.folder, "../../elsewhere")

    def test_skip_or_crash(self):
        path = self.run / "parallel.xml"
        xml(path, {"a": "fail", "b": "notrun"})
        data = results.cases(path, {"a", "b"})
        self.assertEqual(data["a"]["result"], "fail")
        self.assertEqual(data["b"]["result"], "skipped")
        with self.assertRaises(ValueError):
            results.cases(path, {"a", "c"})

    def test_repeated_fixture_failure_preserved(self):
        self.batches[0]["cases"][plan.FIXTURE]["result"] = "fail"
        self.assertEqual(results.coverage(self.batches, self.identity["inventory"])["fail"], [plan.FIXTURE])

    def test_retry_selection(self):
        record = dict(identity=self.identity, state="failed", diagnostic=False,
                      coverage={"fail": ["ac_test"], "skipped": []})
        saved = copy.deepcopy(record)
        self.assertEqual(results.retry_cases(record, self.identity), {"ac_test"})
        self.assertEqual(record, saved)
        with self.assertRaises(ValueError):
            results.retry_cases(record, {})
        for change in ({"fail": [plan.FIXTURE]}, {"skipped": ["other"]}, {"fail": []}):
            with self.assertRaises(ValueError):
                results.retry_cases(dict(record, coverage={**record["coverage"], **change}), self.identity)


class Orchestration(unittest.TestCase):
    """Run the real coordinator against a tiny synthetic build. Never invoke the compiler or a test process."""
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.build = Path(tmp.name)
        self.folder = self.build / "verification"
        (self.build / "CMakeCache.txt").write_text("CMAKE_HOME_DIRECTORY:INTERNAL=" + str(verify.ROOT))
        (self.build / "CTestTestfile.cmake").write_text("tests")
        (self.build / "verification-sources.tsv").write_text("map")
        (self.build / "Release").mkdir()
        for name in ("sim_qvfr_tests.exe", "sim-qvfr.dll", "sim-qvfr-launcher.exe"):
            (self.build / "Release" / name).write_bytes(b"test")
        self.last = self.build / "Testing/Temporary/LastTest.log"
        self.last.parent.mkdir(parents=True)
        self.inv = plan.inventory(fixture())
        self.args = argparse.Namespace(build=self.build, note=False, history=False, status=False, base="HEAD", stage="integration",
                                       plan=False, jobs=1, test_jobs=3, case=None, scene=None, retry=None)
        self.fail = self.skip = self.error = None
        self.calls = []
        self.fast_probe = []
        self.chosen = []

    def invoke(self, cmd, log, env=None):
        self.calls.append(log.stem)
        log.write_bytes(b"defender_scan: clean")
        if self.error == log.stem:
            return 1, 0.5
        if log.stem in ("scan", "build"):
            return 0, 0.5
        states = {k: "fail" if k == self.fail else "notrun" if k == self.skip else "run" for k in self.chosen}
        if "scs_pass_probe_test" in self.chosen:
            self.fast_probe.append(env.get("SQVFR_VERIFY_BATCH"))
        xml(log.with_suffix(".xml"), states)
        self.last.write_text(log.stem)
        return int("fail" in states.values()), 0.75

    def preview(self, command, **kwargs):
        names = command[command.index("-R") + 1][2:-2].split("|")
        self.chosen = plan.expected(self.inv, names)
        return verify.json.dumps(dict(tests=[entry(n) for n in self.chosen]))

    def attempt(self, source="tree", env=None):
        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.dict(os.environ, env or {}, clear=True))
            stack.enter_context(patch.object(verify, "changes", return_value=("base", ["tests/ac.cpp"])))
            stack.enter_context(patch.object(verify, "source", return_value=source))
            stack.enter_context(patch.object(verify, "git", return_value="head"))
            stack.enter_context(patch.object(verify, "catalog", return_value=(self.inv, {}, "plan")))
            stack.enter_context(patch.object(verify, "timed", side_effect=self.invoke))
            stack.enter_context(patch.object(verify.subprocess, "check_output", side_effect=self.preview))
            stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
            return verify.run(self.args)

    def latest(self):
        return results.previous(self.folder, results.read(self.folder / "latest.json")["id"])

    def test_complete(self):
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.calls, ["build", "scan", "parallel", "isolated", "timing"])
        self.assertIn(f"{len(self.inv)}/{len(self.inv)}", results.package_note(self.build, "tree"))
        # Fresh integration always executes again.
        old = self.latest()["id"]
        self.assertEqual(self.attempt(), 0)
        self.assertNotEqual(old, self.latest()["id"])
        self.assertEqual(self.calls.count("build"), 2)

    def test_diagnostic(self):
        self.args.stage, self.args.case = "iterate", "ac_test"
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.latest()["selected"], ["ac_test", plan.FIXTURE])
        with self.assertRaises(ValueError):
            results.package_note(self.build, "tree")

    def test_skip_is_gap(self):
        self.skip = "ac_test"
        self.assertEqual(self.attempt(), 1)
        self.assertEqual(self.latest()["coverage"]["skipped"], ["ac_test"])
        with self.assertRaises(ValueError):
            results.package_note(self.build, "tree")

    def test_failure_stays_red_after_retry(self):
        self.fail = "ac_test"
        self.assertEqual(self.attempt(), 1)
        original = self.latest()
        self.args.stage, self.args.retry = "iterate", original["id"]
        self.fail = None
        self.calls.clear()
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.calls, ["scan", "parallel"])
        self.assertEqual(self.chosen, {plan.FIXTURE, "ac_test"})
        self.assertEqual(results.previous(self.folder, original["id"]), original)
        history = results.history(self.folder)
        self.assertEqual(history["first_failures"], {"ac_test": 1})
        self.assertEqual(history["passed_on_retry"], {"ac_test": 1})
        with self.assertRaises(ValueError):
            results.package_note(self.build, "tree")

    def test_changed_retry(self):
        self.fail = "ac_test"
        self.assertEqual(self.attempt(), 1)
        self.args.stage, self.args.retry = "iterate", self.latest()["id"]
        with self.assertRaises(ValueError):
            self.attempt("new-source")

    def test_scan_failure(self):
        self.error = "scan"
        with self.assertRaises(ValueError):
            self.attempt()
        self.assertEqual(self.calls, ["build", "scan"])
        self.assertEqual(self.latest()["state"], "incomplete")

    def test_missing_replay_stops_before_expensive_tests(self):
        self.inv["framegen_paced_d3d12_dump_replay_test"] = self.inv["ac_test"]
        with self.assertRaisesRegex(ValueError, "SQVFR_PACED_DUMP_DIR"):
            self.attempt()
        self.assertEqual(self.calls, ["build"])
        self.assertEqual(self.latest()["state"], "incomplete")

    def test_no_box_stops_before_scan_and_ctest(self):
        self.inv["framegen_paced_d3d12_dump_replay_test"] = self.inv["ac_test"]
        for i in (7, 8):
            frame = self.build / f"framegen-paced-dump-{i}"
            frame.mkdir()
            (frame / "inputs.txt").write_text("synthetic")
        with self.assertRaisesRegex(ValueError, "SQVFR_PACED_DUMP_BOX"):
            self.attempt(env={"SQVFR_PACED_DUMP_DIR": str(self.build)})
        self.assertEqual(self.calls, ["build"])
        self.assertEqual(self.latest()["state"], "incomplete")

    def test_failed_build(self):
        self.error = "build"
        with self.assertRaises(ValueError):
            self.attempt()
        self.assertEqual(self.calls, ["build"])
        self.assertFalse(self.latest()["scan"])

    def test_no_partial_integration(self):
        self.args.case = "ac_test"
        with self.assertRaises(ValueError):
            self.attempt()
        self.assertFalse(self.calls)

    def test_probe_acceleration_is_iteration_only(self):
        self.assertEqual(self.attempt(), 0)
        self.args.stage, self.args.case = "iterate", "scs_pass_probe_test"
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.fast_probe, [None, "1"])

    def test_output_location(self):
        # Only repository layout queries. Never configure or create a real build.
        with patch.object(verify, "git", return_value=""), patch.object(verify.subprocess, "run") as cmd:
            cmd.return_value.returncode = 1
            with self.assertRaises(ValueError):
                verify.check_output(verify.ROOT / "unignored-output")
            cmd.return_value.returncode = 0
            verify.check_output(verify.ROOT / "build")
        with self.assertRaises(ValueError):
            verify.check_output(verify.ROOT)


if __name__ == "__main__":
    unittest.main()
