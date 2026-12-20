"""Check sdk/schemas/mod.schema.json against the mod.json files Sim-QVFR ships and the SDK's examples, and its
optional keys against hand-made cases (ctest mod_schema_test; needs Python's jsonschema, else the test isn't made).

Every first-party mod.json and every example must stay valid (an older mod.json never stops validating); the demo
mod's game with "features": {"upscaler": true} is valid; the controls, which must fail: "upscaler" not a boolean, and a
feature key the schema doesn't know.
"""
import copy
import glob
import json
import os
import sys

import jsonschema

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def main():
    schema = load(os.path.join(ROOT, "sdk", "schemas", "mod.schema.json"))
    validator_class = jsonschema.validators.validator_for(schema)
    validator_class.check_schema(schema)
    validator = validator_class(schema)
    failures = 0

    def check(ok, what):
        nonlocal failures
        print(("ok   " if ok else "FAIL ") + what)
        failures += 0 if ok else 1

    files = sorted(glob.glob(os.path.join(ROOT, "src", "games", "*", "mod.json")) +
                   glob.glob(os.path.join(ROOT, "sdk", "examples", "*", "mod.json")))
    for path in files:
        errors = [e.message for e in validator.iter_errors(load(path))]
        check(not errors, "valid as shipped: " + os.path.relpath(path, ROOT) + ("" if not errors else ": " + errors[0]))

    demo = load(os.path.join(ROOT, "sdk", "examples", "demo-mod", "mod.json"))
    with_key = copy.deepcopy(demo)
    with_key["games"][0].setdefault("features", {})["upscaler"] = True
    check(validator.is_valid(with_key), 'a game\'s "features": {"upscaler": true} is valid')
    absent = copy.deepcopy(demo)
    absent["games"][0].setdefault("features", {}).pop("upscaler", None)
    check(validator.is_valid(absent), "the key absent: valid (as before)")
    not_bool = copy.deepcopy(with_key)
    not_bool["games"][0]["features"]["upscaler"] = "yes"
    check(not validator.is_valid(not_bool), 'control: "upscaler": "yes" is refused (a boolean only)')
    unknown = copy.deepcopy(demo)
    unknown["games"][0].setdefault("features", {})["upscalerService"] = True
    check(not validator.is_valid(unknown), "control: a feature key the schema doesn't know is refused")

    # "openvr": {"accept": [{"contains": ...}]}: files a mod accepts in place of its own.
    def with_openvr(accept):
        m = copy.deepcopy(demo)
        vr = {"dll": "x64\\openvr_api.dll", "provide": "openvr_api.dll"}
        if accept is not None:
            vr["accept"] = accept
        m["games"][0]["openvr"] = vr
        return m
    check(validator.is_valid(with_openvr(None)), 'an "openvr" block without "accept": valid (as before)')
    check(validator.is_valid(with_openvr([{"contains": "ams2_qvfr_proxy_mode"}])), '"accept": [{"contains": ...}] is valid')
    check(not validator.is_valid(with_openvr([{"contains": "short"}])), "control: an accept text under 8 characters is refused")
    check(not validator.is_valid(with_openvr(["ams2_qvfr_proxy_mode"])), "control: an accept entry that isn't an object is refused")
    check(not validator.is_valid(with_openvr([{"sha256": "00"}])), "control: an accept entry without contains is refused")
    check(not validator.is_valid(with_openvr([{"contains": "text_%d_x" % i} for i in range(5)])),
          "control: more than 4 accept entries are refused")

    print("RESULT: " + ("pass" if failures == 0 else "FAIL"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
