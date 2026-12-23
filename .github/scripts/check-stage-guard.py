#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

import argparse
import pathlib
import shutil
import sys
import tempfile

import yaml

ALLOWED_ACTIONS = ("actions/checkout",)
SELF = pathlib.Path(__file__).name


def audit(root, option, workflow):
    github = root / ".github"
    own = github / "workflows" / workflow
    violations = []

    for path in sorted(github.rglob("*")):
        if not path.is_file() or path == own:
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue
        if option in text:
            violations.append(f"{path.relative_to(root)}: names {option}")

    if not own.is_file():
        return violations + [f"{own.relative_to(root)}: not found"]
    text = own.read_text(encoding="utf-8")
    jobs = (yaml.safe_load(text) or {}).get("jobs") or {}
    for name, job in jobs.items():
        runs = [step.get("run") or "" for step in job.get("steps") or []]
        audits_itself = any(SELF in run for run in runs)
        if "uses" not in job and not audits_itself and not any(f"-D{option}=ON" in run for run in runs):
            violations.append(f"job {name}: does not set {option}")
        if "uses" in job:
            violations.append(f"job {name}: calls the reusable workflow {job['uses']}")
        for step in job.get("steps") or []:
            action = step.get("uses")
            if action is not None and action.split("@")[0] not in ALLOWED_ACTIONS:
                violations.append(f"job {name}: uses the action {action}")
    return violations


def self_test(root, option, workflow):
    passed = 0
    failed = 0
    wf = pathlib.Path(".github") / "workflows"

    def edit(copy_root, change):
        path = copy_root / wf / workflow
        data = yaml.safe_load(path.read_text(encoding="utf-8"))
        change(data["jobs"])
        path.write_text(yaml.safe_dump(data), encoding="utf-8")

    def add_upload(copy_root):
        def change(jobs):
            list(jobs.values())[-1]["steps"].append(
                {"uses": "actions/upload-artifact@v4", "with": {"path": "build"}}
            )

        edit(copy_root, change)

    def add_reusable(copy_root):
        edit(
            copy_root,
            lambda jobs: jobs.update({"reuse": {"uses": "./.github/workflows/x.yml"}}),
        )

    def drop_option(copy_root):
        def change(jobs):
            for step in list(jobs.values())[-1]["steps"]:
                if "run" in step:
                    step["run"] = step["run"].replace(f"-D{option}=ON", "")

        edit(copy_root, change)

    def add_second_workflow(copy_root):
        (copy_root / wf / "other.yml").write_text(
            f"env:\n  FLAG: {option}\n", encoding="utf-8"
        )

    with open(root / wf / workflow, encoding="utf-8") as f:
        last = list(yaml.safe_load(f)["jobs"])[-1]

    cases = [
        ("valid tree", lambda copy_root: None, []),
        (
            "upload step",
            add_upload,
            [f"job {last}: uses the action actions/upload-artifact@v4"],
        ),
        (
            "second workflow",
            add_second_workflow,
            [f".github/workflows/other.yml: names {option}"],
        ),
        (
            "reusable workflow",
            add_reusable,
            ["job reuse: calls the reusable workflow ./.github/workflows/x.yml"],
        ),
        ("job without the option", drop_option, [f"job {last}: does not set {option}"]),
    ]
    for label, prepare, expected in cases:
        with tempfile.TemporaryDirectory() as tmp:
            copy_root = pathlib.Path(tmp)
            shutil.copytree(root / ".github", copy_root / ".github")
            prepare(copy_root)
            found = audit(copy_root, option, workflow)
        if found == expected:
            passed += 1
        else:
            failed += 1
            print(f"FAIL: {label}: expected {expected}, found {found}")
    print(f"{passed} passed")
    return failed == 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--option", required=True)
    parser.add_argument("--workflow", required=True)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    root = pathlib.Path(__file__).resolve().parents[2]
    if args.self_test:
        return 0 if self_test(root, args.option, args.workflow) else 1
    violations = audit(root, args.option, args.workflow)
    for violation in violations:
        print(violation)
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
