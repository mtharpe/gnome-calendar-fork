#!/usr/bin/env python3
"""Exercise the compiled developer tool's no-network safety gates."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def resolve_build_dir(cli_build_dir=None):
    if cli_build_dir:
        return Path(cli_build_dir)
    if os.environ.get("CALENDAR_BUILD_DIR"):
        return Path(os.environ["CALENDAR_BUILD_DIR"])
    if os.environ.get("G_TEST_BUILDDIR"):
        test_build = Path(os.environ["G_TEST_BUILDDIR"])
        if (test_build / "tools").is_dir():
            return test_build
        return test_build.parent
    return ROOT / "build"


BUILD_DIR = resolve_build_dir()


class LifecycleToolTests(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run(
            [str(BUILD_DIR / "tools/verify-zoom-lifecycle"), *map(str, args)],
            text=True, capture_output=True, timeout=5,
            env={**os.environ, "DISPLAY": "", "WAYLAND_DISPLAY": ""})

    def test_recurring_plan_is_scoped_exclusive_and_unarmed(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "recurring.json"
            self.assertEqual(self.run_tool("--prepare-recurring", path).returncode, 0)
            original = path.read_bytes()
            plan = json.loads(original)
            self.assertEqual(plan["stage"], "prepared-recurring")
            self.assertEqual(plan["title"], "GNOME Calendar recurring Zoom compatibility test")
            self.assertEqual(plan["start"], "2026-11-16T12:00:00Z")
            self.assertTrue(plan["recurring"])
            self.assertFalse(plan["calendarEvent"])
            self.assertEqual(plan["attendees"], [])
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            self.assertNotEqual(self.run_tool("--prepare-recurring", path).returncode, 0)
            self.assertEqual(path.read_bytes(), original)
            result = self.run_tool("--run", Path(directory) / "profile", path)
            self.assertEqual(result.returncode, 2)
            self.assertFalse((Path(directory) / "profile").exists())

    def test_recurring_unknown_create_and_tampered_intent_never_open_profile(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "recurring.json"
            self.assertEqual(self.run_tool("--prepare-recurring", path).returncode, 0)
            fixture = json.loads(path.read_text())
            fixture.update(stage="identified-recurring", hostSubject="fixture-owner",
                           hostIssuer="https://zoom.us/accounts/fixture-org",
                           hostEmail="reviewed@example.com")
            for changes, step in [
                ({"stage": "recurring-create-dispatched"}, "create"),
                ({"stage": "recurring-update-dispatched"}, "update"),
                ({"title": "Unapproved title"}, "create"),
                ({"recurring": False}, "create"),
                ({"attendees": ["unapproved@example.com"]}, "create"),
                ({"stage": "prepared-recurring"}, "delete"),
                ({}, "identify"),
                ({"stage": "recurring-created", "resource":
                  "('zoom', 'c898013e-1d5e-4bc8-bb32-bac760d15ec9', 'fixture-owner', "
                  "'https://zoom.us/accounts/fixture-org', '12345678901', "
                  "'https://zoom.us/j/12345678901?pwd=participant', '', uint32 5)"}, "delete"),
            ]:
                path.write_text(json.dumps({**fixture, **changes}))
                result = self.run_tool("--recurring-step", step, Path(directory) / "profile", path)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertFalse((Path(directory) / "profile").exists())

    def test_recurring_scope_and_resource_roundtrip(self):
        result = self.run_tool("--self-test-recurring")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("recurring_scope_verified=true", result.stdout)

    def test_recurring_reconnect_rejects_host_org_and_email_changes(self):
        result = self.run_tool("--self-test-recurring-identity")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("identity_mismatches_blocked=3", result.stdout)
        self.assertIn("approved_identity_unchanged=true", result.stdout)

    def test_unidentified_recurring_plan_cannot_create(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "recurring.json"
            self.assertEqual(self.run_tool("--prepare-recurring", path).returncode, 0)
            original = path.read_bytes()
            result = self.run_tool("--recurring-step", "create", Path(directory) / "profile", path)
            self.assertEqual(result.returncode, 2)
            self.assertEqual(path.read_bytes(), original)
            self.assertFalse((Path(directory) / "profile").exists())

    def test_cleanup_reads_its_own_resource_record(self):
        self.assertEqual(self.run_tool("--self-test").returncode, 0)

    def test_preparation_is_exclusive_and_private(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "journal.json"
            self.assertEqual(self.run_tool("--prepare", path).returncode, 0)
            original = path.read_bytes()
            self.assertEqual(json.loads(original)["stage"], "prepared")
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            self.assertNotEqual(self.run_tool("--prepare", path).returncode, 0)
            self.assertEqual(path.read_bytes(), original)

    def test_symlink_cannot_be_reserved(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "target"
            target.write_text("preserve")
            path = Path(directory) / "journal.json"
            path.symlink_to(target)
            self.assertNotEqual(self.run_tool("--prepare", path).returncode, 0)
            self.assertEqual(target.read_text(), "preserve")

    def test_dispatched_create_is_never_replayed(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "journal.json"
            self.assertEqual(self.run_tool("--prepare", path).returncode, 0)
            journal = json.loads(path.read_text())
            journal["stage"] = "create-dispatched"
            path.write_text(json.dumps(journal))
            result = self.run_tool("--run", Path(directory) / "profile", path)
            self.assertEqual(result.returncode, 2)
            self.assertIn("no network action", result.stderr)
            self.assertFalse((Path(directory) / "profile").exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--build-dir", default=None)
    known, remaining = parser.parse_known_args()
    if known.build_dir:
        BUILD_DIR = resolve_build_dir(known.build_dir)
    unittest.main(argv=[sys.argv[0], *remaining])
