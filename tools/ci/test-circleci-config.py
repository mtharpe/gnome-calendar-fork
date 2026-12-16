#!/usr/bin/python3
# Guards the CircleCI workflow shape: the SDK test suite (the sdk-tests job, which
# builds with meson and runs tools/ci/run-sdk-tests-container.sh) must run on every
# branch so a fix's regression test is checked before it lands, while the release
# bundle build and publishing stay main-only.
import sys
import unittest
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
CONFIG = ROOT / ".circleci" / "config.yml"


def jobs_by_name(config):
    jobs = {}
    for job in config["workflows"]["validate"]["jobs"]:
        if isinstance(job, str):
            jobs[job] = {}
        else:
            (name, settings), = job.items()
            jobs[name] = settings or {}
    return jobs


def only_branches(job):
    only = job.get("filters", {}).get("branches", {}).get("only")
    if only is None:
        return []
    return [only] if isinstance(only, str) else list(only)


def requires(job):
    return list(job.get("requires", []))


def run_commands(job):
    """Every shell command a job's run steps execute."""
    commands = []
    for step in job.get("steps", []):
        if not isinstance(step, dict) or "run" not in step:
            continue
        run = step["run"]
        commands.append(run if isinstance(run, str) else run.get("command", ""))
    return commands


class WorkflowShape(unittest.TestCase):
    def setUp(self):
        self.config = yaml.safe_load(CONFIG.read_text())
        self.jobs = jobs_by_name(self.config)

    def test_sdk_tests_runs_on_every_branch(self):
        self.assertEqual(only_branches(self.jobs["sdk-tests"]), [],
                         "sdk-tests must run on every branch")
        branches = self.jobs["sdk-tests"].get("filters", {}).get("branches", {})
        self.assertNotIn("ignore", branches,
                         "sdk-tests must not ignore any branch")

    def test_sdk_tests_runs_and_judges_the_suite(self):
        commands = "\n".join(run_commands(self.config["jobs"]["sdk-tests"]))
        self.assertIn("tools/ci/run-sdk-tests-container.sh", commands,
                      "sdk-tests must run the SDK suite")
        self.assertIn("check-test-results.py", commands,
                      "sdk-tests must judge the suite with check-test-results.py")
        self.assertIn("--exact", commands,
                      "sdk-tests must judge the suite with --exact")
        self.assertIn("--skips tools/ci/expected-skips.txt", commands,
                      "sdk-tests must pass the expected-skips list")
        self.assertIn(".superpowers/build-sdk/meson-logs/testlog.json", commands,
                      "sdk-tests must judge the SDK testlog.json")

    def test_release_jobs_wait_for_sdk_tests(self):
        for name in ("wayland-tests", "build-flatpaks"):
            self.assertIn("sdk-tests", requires(self.jobs[name]), name)

    def test_build_flatpaks_stays_on_main(self):
        self.assertEqual(only_branches(self.jobs["build-flatpaks"]), ["main"])

    def test_publishing_stays_on_main(self):
        for name in ("publish-github-release", "publish-flatpak-repo"):
            self.assertEqual(only_branches(self.jobs[name]), ["main"], name)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
