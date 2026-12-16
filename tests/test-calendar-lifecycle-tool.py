#!/usr/bin/env python3
"""Offline safety and serialization checks for the compiled invitation harness."""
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
    if os.environ.get('CALENDAR_BUILD_DIR'):
        return Path(os.environ['CALENDAR_BUILD_DIR'])
    if os.environ.get('G_TEST_BUILDDIR'):
        test_build = Path(os.environ['G_TEST_BUILDDIR'])
        if (test_build / 'tools').is_dir():
            return test_build
        return test_build.parent
    return ROOT / 'build'


BUILD_DIR = resolve_build_dir()


class CalendarLifecycleToolTests(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run(
            [str(BUILD_DIR / 'tools/verify-calendar-lifecycle'), *map(str, args)],
            text=True, capture_output=True, timeout=10,
            env={**{k: v for k, v in os.environ.items() if not k.startswith('CALENDAR_INVITATION_')},
                 'DBUS_SESSION_BUS_ADDRESS': 'unix:path=/nonexistent-invitation-test'})

    def test_fixture_projection_and_mutation_boundaries(self):
        result = self.run_tool('--self-test-invitation')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('invitation_boundaries_verified=true', result.stdout)

    def test_offline_plan_is_private_exclusive_and_never_armed(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'plan.json'
            result = self.run_tool('--invitation-plan', path)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            original = path.read_bytes()
            plan = json.loads(original)
            self.assertEqual(plan['phase'], 'plan_only')
            self.assertEqual(plan['recipient'], 'user@example.com')
            self.assertEqual(plan['expectedAccount'], 'organizer@example.com')
            self.assertIn('RRULE:FREQ=WEEKLY;COUNT=2', plan['desiredIcs'])
            self.assertIn('DTSTART:20261116T120000Z', plan['desiredIcs'])
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            self.assertNotEqual(self.run_tool('--invitation-plan', path).returncode, 0)
            self.assertEqual(path.read_bytes(), original)
            result = self.run_tool('--invitation-step', 'create', path)
            self.assertNotEqual(result.returncode, 0)
            self.assertNotIn('identity_verified=', result.stdout)
            self.assertEqual(path.read_bytes(), original)

    def test_tampered_recipient_rejected_before_identity_lookup(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'plan.json'
            self.assertEqual(self.run_tool('--invitation-plan', path).returncode, 0)
            plan = json.loads(path.read_text())
            plan['phase'] = 'prepared_invitation'
            plan['recipient'] = 'unapproved@example.com'
            path.write_text(json.dumps(plan))
            result = self.run_tool('--invitation-step', 'create', path)
            self.assertNotEqual(result.returncode, 0)
            self.assertNotIn('identity_verified=', result.stdout)
            self.assertNotIn('private_bus_ready=', result.stdout)

    def test_plan_cannot_follow_symlink(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / 'target'
            target.write_text('preserve')
            path = Path(directory) / 'plan.json'
            path.symlink_to(target)
            self.assertNotEqual(self.run_tool('--invitation-plan', path).returncode, 0)
            self.assertEqual(target.read_text(), 'preserve')

    def test_wrong_step_and_changed_intent_fail_before_bus_access(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'plan.json'
            self.assertEqual(self.run_tool('--invitation-plan', path).returncode, 0)
            fixture = json.loads(path.read_text())
            for phase, step in [
                ('prepared_invitation', 'cancel'),
                ('creating_unknown_invitation', 'update'),
                ('updating_unknown_invitation', 'create'),
                ('deleting_unknown_invitation', 'create'),
                ('deleted_invitation', 'create'),
            ]:
                fixture['phase'] = phase
                path.write_text(json.dumps(fixture))
                result = self.run_tool('--invitation-step', step, path)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn('private_bus_ready=', result.stdout)
            fixture['phase'] = 'prepared_invitation'
            for field, value in [('desiredIcs', 'BEGIN:VEVENT\r\nEND:VEVENT\r\n'),
                                 ('expectedRemoteId', 'unrelated-event')]:
                changed = {**fixture, field: value}
                path.write_text(json.dumps(changed))
                result = self.run_tool('--invitation-step', 'create', path)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn('private_bus_ready=', result.stdout)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument('--build-dir', default=None)
    known, remaining = parser.parse_known_args()
    if known.build_dir:
        BUILD_DIR = resolve_build_dir(known.build_dir)
    unittest.main(argv=[sys.argv[0], *remaining])
