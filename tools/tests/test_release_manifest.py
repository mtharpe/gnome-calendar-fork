"""A release manifest is the development manifest with a release identity (#73)."""

import json
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "build-aux/org.gnome.Calendar.json"


class ReleaseManifestTest(unittest.TestCase):
    def generate(self, identity="public"):
        folder = tempfile.TemporaryDirectory(prefix="release manifest ")
        self.addCleanup(folder.cleanup)
        output = Path(folder.name) / f"org.gnome.Calendar.{identity}.json"
        result = subprocess.run(
            ["python3", str(ROOT / "tools/release-manifest.py"), "--identity", identity, "--output", str(output)],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(output.read_text()), json.loads(SOURCE.read_text())

    def check_identity(self, identity, app_id):
        release, _ = self.generate(identity)
        self.assertEqual(release["app-id"], app_id)
        self.assertNotIn("devel", release.get("tags", []))
        app = next(m for m in release["modules"] if isinstance(m, dict) and m.get("name") == "gnome-calendar")
        self.assertIn("-Dprofile=default", app["config-opts"])
        self.assertNotIn("-Dprofile=development", app["config-opts"])
        self.assertEqual([o for o in app["config-opts"] if o.startswith("-Dapp_id=")], [f"-Dapp_id={app_id}"])

    def test_public_identity_and_profile(self):
        self.check_identity("public", "io.github.mtharpe.gnome_calendar")

    def test_private_identity_and_profile(self):
        self.check_identity("private", "org.gnome.Calendar")

    def test_development_uses_the_public_development_id(self):
        development = json.loads(SOURCE.read_text())
        self.assertEqual(development["app-id"], "io.github.mtharpe.gnome_calendar.Devel")
        app = next(m for m in development["modules"] if isinstance(m, dict) and m.get("name") == "gnome-calendar")
        # The meson default app_id is the public one; .Devel comes from the profile.
        self.assertFalse(any(o.startswith("-Dapp_id=") for o in app["config-opts"]))

    def test_identity_is_required(self):
        with tempfile.TemporaryDirectory() as folder:
            result = subprocess.run(
                ["python3", str(ROOT / "tools/release-manifest.py"), "--output", str(Path(folder) / "out.json")],
                capture_output=True, text=True,
            )
        self.assertNotEqual(result.returncode, 0)

    def test_everything_else_is_unchanged(self):
        release, development = self.generate()
        for key in ("runtime", "runtime-version", "sdk", "command", "finish-args", "cleanup"):
            self.assertEqual(release[key], development[key], key)
        self.assertEqual(len(release["modules"]), len(development["modules"]))
        self.assertEqual(release["modules"][-1], development["modules"][-1])

    def test_source_paths_resolve_from_build_aux(self):
        release, development = self.generate()
        app = next(m for m in release["modules"] if isinstance(m, dict) and m.get("name") == "gnome-calendar")
        self.assertEqual(app["sources"][0]["path"], "../")

    def test_release_is_not_a_debug_build(self):
        release, development = self.generate()
        release_app = next(m for m in release["modules"] if isinstance(m, dict) and m.get("name") == "gnome-calendar")
        development_app = next(m for m in development["modules"] if isinstance(m, dict) and m.get("name") == "gnome-calendar")
        self.assertIn("-Dbuildtype=release", release_app["config-opts"])
        self.assertNotIn("-Dbuildtype=release", development_app.get("config-opts", []))


if __name__ == "__main__":
    unittest.main()
