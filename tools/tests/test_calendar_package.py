"""Exercise release packaging and installer commands using container-local doubles."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest
import zipfile


ROOT = Path(__file__).resolve().parents[2]


class CalendarPackageTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="calendar package ")
        self.addCleanup(self.temp.cleanup)
        before_manifests = set((ROOT / "build-aux").glob(".org.gnome.Calendar.*.json"))

        def cleanup_manifests():
            for path in (ROOT / "build-aux").glob(".org.gnome.Calendar.*.json"):
                if path not in before_manifests:
                    path.unlink(missing_ok=True)

        self.addCleanup(cleanup_manifests)
        self.folder = Path(self.temp.name)
        self.flatpak = self.folder / "input app.flatpak"
        # Packaging tests exercise file integrity and commands, not Flatpak validity.
        self.flatpak.write_bytes(b"package-test-fixture")
        self.output = self.folder / "release"
        result = subprocess.run(
            ["python3", str(ROOT / "tools/package-calendar.py"),
             "--flatpak", str(self.flatpak), "--output-dir", str(self.output)],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.bundle = self.output / "gnome-calendar-custom"
        # The installer may remove a retired extension copy: keep that inside the test folder.
        self.data_home = self.folder / "data home"
        self.extensions = self.data_home / "gnome-shell/extensions"

    def test_bundle_contains_app_and_all_extension_runtime_files(self):
        self.assertEqual((self.bundle / "gnome-calendar.flatpak").read_bytes(), self.flatpak.read_bytes())
        with zipfile.ZipFile(self.bundle / "calendar-reminders.shell-extension.zip") as archive:
            self.assertEqual(set(archive.namelist()), {"extension.js", "snooze.js", "stylesheet.css", "metadata.json"})
            self.assertEqual(json.loads(archive.read("metadata.json"))["uuid"], "calendar-reminder-snooze@mtharpe.github.io")
            self.assertEqual(archive.read("snooze.js"), (ROOT / "extension/calendar-reminder-snooze@mtharpe.github.io/snooze.js").read_bytes())
        with tarfile.open(self.output / "gnome-calendar-custom.tar.xz") as archive:
            names = archive.getnames()
            self.assertIn("gnome-calendar-custom/install.sh", names)
            self.assertTrue(all(name.startswith("gnome-calendar-custom") and ".." not in Path(name).parts for name in names))
        manifest = json.loads((self.bundle / "bundle.json").read_text())
        for name, digest in manifest["sha256"].items():
            self.assertEqual(hashlib.sha256((self.bundle / name).read_bytes()).hexdigest(), digest)

    def test_readme_heading_matches_app_id(self):
        public_readme = (self.bundle / "README.txt").read_text()
        self.assertTrue(public_readme.startswith("GNOME Calendar with integrated reminder snooze\n"))
        self.assertNotIn("development preview", public_readme.lower())

        devel_out = self.folder / "release-devel"
        result = subprocess.run(
            ["python3", str(ROOT / "tools/package-calendar.py"),
             "--flatpak", str(self.flatpak), "--output-dir", str(devel_out),
             "--app-id", "io.github.mtharpe.gnome_calendar.Devel"],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        devel_readme = (devel_out / "gnome-calendar-custom/README.txt").read_text()
        self.assertTrue(devel_readme.startswith("GNOME Calendar development preview with integrated reminder snooze\n"))

    def install(self, *, shell_version="50.3", fail_enable=False, tamper=False, repack=False, optimize=False,
                python_path=None, enabled_extensions="['keep-me@example.org']", uid=1000, installed=False):
        fakebin = self.folder / "fakebin"
        fakebin.mkdir()
        log = self.folder / "commands.jsonl"
        for name in ["flatpak", "gnome-shell", "gnome-extensions", "gsettings", "id",
                     "update-desktop-database", "gtk-update-icon-cache"]:
            script = fakebin / name
            script.write_text(
                "#!/usr/bin/python3\n"
                "import json, os, pathlib, sys\n"
                "name=pathlib.Path(sys.argv[0]).name\n"
                "with open(os.environ['COMMAND_LOG'], 'a') as f: f.write(json.dumps([name, *sys.argv[1:]])+'\\n')\n"
                "if name=='flatpak' and len(sys.argv)>1 and sys.argv[1]=='info' and os.environ.get('FLATPAK_INSTALLED')!='1': sys.exit(1)\n"
                "if name=='gnome-shell': print('GNOME Shell '+os.environ['SHELL_VERSION'])\n"
                "if name=='gnome-extensions' and sys.argv[1]=='enable' and os.environ.get('FAIL_ENABLE')=='1': sys.exit(1)\n"
                "if name=='gsettings' and sys.argv[1]=='get': print(os.environ['ENABLED_EXTENSIONS'])\n"
                # CI runs as root in its container: the user ID comes from the test.
                "if name=='id': print(os.environ['FAKE_UID'])\n"
            )
            script.chmod(0o755)
        if tamper:
            (self.bundle / "calendar-reminders.shell-extension.zip").write_bytes(b"tampered")
        if repack:
            # Still a complete, readable extension: only its checksum can tell.
            archive_path = self.bundle / "calendar-reminders.shell-extension.zip"
            with zipfile.ZipFile(archive_path) as archive:
                files = {name: archive.read(name) for name in archive.namelist()}
            files["extension.js"] += b"\n// changed after packaging\n"
            with zipfile.ZipFile(archive_path, "w") as archive:
                for name, data in files.items():
                    archive.writestr(name, data)
        env = dict(os.environ, PATH=f"{fakebin}:{os.environ['PATH']}", COMMAND_LOG=str(log),
                   SHELL_VERSION=shell_version, FAIL_ENABLE="1" if fail_enable else "0",
                   ENABLED_EXTENSIONS=enabled_extensions, XDG_DATA_HOME=str(self.data_home),
                   FAKE_UID=str(uid), FLATPAK_INSTALLED="1" if installed else "0")
        if optimize:
            # Inherited from the user's shell, it strips Python assert statements.
            env["PYTHONOPTIMIZE"] = "1"
        if python_path:
            env["PYTHONPATH"] = str(python_path)
        result = subprocess.run([str(self.bundle / "install.sh")], env=env, capture_output=True, text=True)
        commands = [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
        return result, commands

    def test_one_installer_installs_and_enables_both_components(self):
        result, commands = self.install()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(["flatpak", "remote-add", "--user", "--if-not-exists", "flathub",
                       "https://flathub.org/repo/flathub.flatpakrepo"], commands)
        self.assertFalse(any(command[:2] == ["flatpak", "kill"] for command in commands))
        self.assertIn(["flatpak", "install", "--user", "--noninteractive", "--reinstall", "--assumeyes",
                       "--bundle", str(self.bundle / "gnome-calendar.flatpak")], commands)
        self.assertIn(["flatpak", "make-current", "--user", "io.github.mtharpe.gnome_calendar", "master"], commands)
        self.assertIn(["gnome-extensions", "install", "--force", str(self.bundle / "calendar-reminders.shell-extension.zip")], commands)
        self.assertIn(["gnome-extensions", "enable", "calendar-reminder-snooze@mtharpe.github.io"], commands)
        self.assertIn("Sign out", result.stdout)

    def test_upgrade_stops_running_app_reinstalls_and_refreshes_caches(self):
        apps_dir = self.data_home / "flatpak/exports/share/applications"
        icons_dir = self.data_home / "flatpak/exports/share/icons/hicolor"
        apps_dir.mkdir(parents=True)
        icons_dir.mkdir(parents=True)
        result, commands = self.install(installed=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        info_idx = commands.index(["flatpak", "info", "--user", "io.github.mtharpe.gnome_calendar"])
        kill_idx = commands.index(["flatpak", "kill", "io.github.mtharpe.gnome_calendar"])
        install_idx = commands.index(["flatpak", "install", "--user", "--noninteractive", "--reinstall",
                                      "--assumeyes", "--bundle", str(self.bundle / "gnome-calendar.flatpak")])
        self.assertLess(info_idx, kill_idx)
        self.assertLess(kill_idx, install_idx)
        self.assertIn(["update-desktop-database", "-q", str(apps_dir)], commands)
        self.assertIn(["gtk-update-icon-cache", "-f", "-t", "-q", str(icons_dir)], commands)
        self.assertIn("upgraded in place", result.stdout)
        self.assertIn("~/.var/app/io.github.mtharpe.gnome_calendar/", result.stdout)

    def test_root_is_refused_before_anything_is_installed(self):
        result, commands = self.install(uid=0)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not as root or with sudo", result.stderr)
        self.assertEqual([command for command in commands if command[0] != "id"], [])

    def set_bundle_app_id(self, app_id):
        path = self.bundle / "bundle.json"
        manifest = json.loads(path.read_text())
        manifest["app_id"] = app_id
        path.write_text(json.dumps(manifest))

    def test_private_drop_in_bundle_installs_the_regular_app(self):
        self.set_bundle_app_id("org.gnome.Calendar")
        result, commands = self.install()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(["flatpak", "make-current", "--user", "org.gnome.Calendar", "master"], commands)

    def test_retired_development_id_is_refused(self):
        # org.gnome.Calendar.Devel is GNOME Nightly's ID; the fork no longer builds it (#73).
        self.set_bundle_app_id("org.gnome.Calendar.Devel")
        result, commands = self.install()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Unexpected application ID", result.stderr)
        self.assertFalse(any(command[:2] == ["flatpak", "install"] for command in commands))

    def test_shell_51_installs_the_bundle(self):
        result, commands = self.install(shell_version="51.1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(any(command[:2] == ["gnome-extensions", "install"] for command in commands))

    def test_unsupported_shell_does_not_install_half_a_bundle(self):
        result, commands = self.install(shell_version="49.4")
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(any(command[0] == "flatpak" for command in commands))
        self.assertFalse(any(command[:2] == ["gnome-extensions", "install"] for command in commands))

    def test_tampered_extension_is_rejected_before_installation(self):
        result, commands = self.install(tamper=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(any(command[0] == "flatpak" for command in commands))

    def test_unsupported_shell_is_refused_under_python_optimization(self):
        result, commands = self.install(shell_version="49.4", optimize=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not support the running GNOME Shell version", result.stderr)
        self.assertFalse(any(command[0] == "flatpak" for command in commands))
        self.assertFalse(any(command[:2] == ["gnome-extensions", "install"] for command in commands))

    def test_python_path_cannot_change_the_checks(self):
        # A module on PYTHONPATH that answers every GNOME Shell version check
        # with a supported version must not reach the installer's checks.
        shadow = self.folder / "pythonpath"
        shadow.mkdir()
        (shadow / "sitecustomize.py").write_text(
            "import re\n"
            "_search = re.search\n"
            "def search(pattern, string, *args, **kwargs):\n"
            "    if 'GNOME Shell' in str(pattern):\n"
            "        string = 'GNOME Shell 51'\n"
            "    return _search(pattern, string, *args, **kwargs)\n"
            "re.search = search\n"
        )
        result, commands = self.install(shell_version="49.4", python_path=shadow)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not support the running GNOME Shell version", result.stderr)
        self.assertFalse(any(command[0] == "flatpak" for command in commands))

    def test_changed_extension_is_rejected_under_python_optimization(self):
        result, commands = self.install(repack=True, optimize=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Checksum mismatch", result.stderr)
        self.assertFalse(any(command[0] == "flatpak" for command in commands))
        self.assertFalse(any(command[:2] == ["gnome-extensions", "install"] for command in commands))

    def test_new_extension_is_enabled_for_next_session_without_losing_others(self):
        result, commands = self.install(fail_enable=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        settings = [command for command in commands if command[:2] == ["gsettings", "set"]]
        self.assertEqual(len(settings), 1)
        self.assertEqual(settings[0][2:4], ["org.gnome.shell", "enabled-extensions"])
        self.assertIn("keep-me@example.org", settings[0][4])
        self.assertIn("calendar-reminder-snooze@mtharpe.github.io", settings[0][4])

    def test_enabled_extension_needs_no_settings_change(self):
        result, commands = self.install()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(any(command[:2] == ["gsettings", "set"] for command in commands))

    def test_legacy_extension_is_retired_after_the_new_one_is_installed(self):
        legacy = self.extensions / "calendar-reminders@mtharpe"
        legacy.mkdir(parents=True)
        (legacy / "metadata.json").write_text('{"uuid": "calendar-reminders@mtharpe"}')
        unrelated = self.extensions / "other@example.org"
        unrelated.mkdir()
        (unrelated / "metadata.json").write_text('{"uuid": "other@example.org"}')
        result, commands = self.install(enabled_extensions="['keep-me@example.org', 'calendar-reminders@mtharpe']")
        self.assertEqual(result.returncode, 0, result.stderr)
        install = commands.index(["gnome-extensions", "install", "--force",
                                  str(self.bundle / "calendar-reminders.shell-extension.zip")])
        self.assertGreater(commands.index(["gnome-extensions", "disable", "calendar-reminders@mtharpe"]), install)
        self.assertGreater(commands.index(["gnome-extensions", "uninstall", "calendar-reminders@mtharpe"]), install)
        self.assertFalse(legacy.exists())
        self.assertTrue(unrelated.exists())
        settings = [command for command in commands if command[:2] == ["gsettings", "set"]]
        self.assertEqual(len(settings), 1)
        self.assertEqual(settings[0][4], "['keep-me@example.org']")

    def test_pre_release_extension_uuid_is_retired_too(self):
        interim = self.extensions / "calendar-reminder-snooze@gnome-calendar-fork"
        interim.mkdir(parents=True)
        (interim / "metadata.json").write_text('{"uuid": "calendar-reminder-snooze@gnome-calendar-fork"}')
        result, commands = self.install(
            enabled_extensions="['calendar-reminder-snooze@gnome-calendar-fork', 'keep-me@example.org']")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(["gnome-extensions", "uninstall", "calendar-reminder-snooze@gnome-calendar-fork"], commands)
        self.assertFalse(interim.exists())
        settings = [command for command in commands if command[:2] == ["gsettings", "set"]]
        self.assertEqual(len(settings), 1)
        self.assertEqual(settings[0][4], "['keep-me@example.org']")

    def test_legacy_folder_with_other_metadata_is_kept(self):
        legacy = self.extensions / "calendar-reminders@mtharpe"
        legacy.mkdir(parents=True)
        (legacy / "metadata.json").write_text('{"uuid": "someone-else@example.org"}')
        result, _ = self.install()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(legacy.exists())

    def test_new_extension_replaces_legacy_in_next_session_list(self):
        result, commands = self.install(fail_enable=True,
                                        enabled_extensions="['calendar-reminders@mtharpe', 'keep-me@example.org']")
        self.assertEqual(result.returncode, 0, result.stderr)
        settings = [command for command in commands if command[:2] == ["gsettings", "set"]]
        self.assertEqual(len(settings), 1)
        self.assertEqual(settings[0][4], "['keep-me@example.org', 'calendar-reminder-snooze@mtharpe.github.io']")

    def test_build_entrypoint_emits_the_combined_release(self):
        fakebin = self.folder / "buildbin"
        fakebin.mkdir()
        for name in ["flatpak", "flatpak-builder"]:
            script = fakebin / name
            script.write_text(
                "#!/usr/bin/python3\n"
                "import pathlib, sys\n"
                "if pathlib.Path(sys.argv[0]).name=='flatpak' and sys.argv[1]=='build-bundle':\n"
                " pathlib.Path(sys.argv[3]).write_bytes(b'built-test-fixture')\n"
            )
            script.chmod(0o755)
        release = self.folder / "built release"
        env = dict(os.environ, PATH=f"{fakebin}:{os.environ['PATH']}",
                   CALENDAR_RELEASE_DIR=str(release), CALENDAR_CONTAINER_STATE=str(self.folder / "sdk-state"),
                   CALENDAR_FLATPAK_RESOLVER_WORKAROUND="0")
        result = subprocess.run(["bash", str(ROOT / "build.sh")], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((release / "gnome-calendar-custom.tar.xz").is_file(), result.stdout)
        self.assertTrue((release / "gnome-calendar-custom/install.sh").is_file())


    def run_build(self, profile):
        fakebin = self.folder / f"buildbin-{profile}"
        fakebin.mkdir()
        calls = self.folder / f"calls-{profile}.txt"
        for name in ["flatpak", "flatpak-builder"]:
            script = fakebin / name
            script.write_text(
                "#!/usr/bin/python3\n"
                "import pathlib, sys\n"
                f"open({str(calls)!r}, 'a').write(' '.join(sys.argv[1:]) + '\\n')\n"
                "if pathlib.Path(sys.argv[0]).name=='flatpak' and sys.argv[1]=='build-bundle':\n"
                " pathlib.Path(sys.argv[3]).write_bytes(b'built-test-fixture')\n"
            )
            script.chmod(0o755)
        release = self.folder / f"built {profile}"
        env = dict(os.environ, PATH=f"{fakebin}:{os.environ['PATH']}",
                   CALENDAR_RELEASE_DIR=str(release), CALENDAR_CONTAINER_STATE=str(self.folder / "sdk-state"),
                   CALENDAR_FLATPAK_RESOLVER_WORKAROUND="0", CALENDAR_PROFILE=profile)
        # Under CI (GITHUB_ACTIONS or CIRCLECI) build.sh refuses the private profile (tested below).
        env.pop("GITHUB_ACTIONS", None)
        env.pop("CIRCLECI", None)
        result = subprocess.run(["bash", str(ROOT / "build.sh")], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        manifest = json.loads((release / "gnome-calendar-custom/bundle.json").read_text())
        bundle_call = next(line for line in calls.read_text().splitlines() if line.startswith("build-bundle"))
        words = bundle_call.split()
        return manifest["app_id"], words[words.index("master") - 1]

    def test_public_profile_builds_the_fork_identity(self):
        self.assertEqual(self.run_build("public"), ("io.github.mtharpe.gnome_calendar", "io.github.mtharpe.gnome_calendar"))

    def test_private_profile_builds_the_regular_app(self):
        self.assertEqual(self.run_build("private"), ("org.gnome.Calendar", "org.gnome.Calendar"))

    def test_release_is_an_alias_of_the_private_profile(self):
        self.assertEqual(self.run_build("release"), ("org.gnome.Calendar", "org.gnome.Calendar"))

    def test_default_profile_still_builds_the_development_app(self):
        self.assertEqual(self.run_build("development"),
                         ("io.github.mtharpe.gnome_calendar.Devel", "io.github.mtharpe.gnome_calendar.Devel"))

    def test_private_profile_is_refused_on_github_actions(self):
        # The owner's org.gnome.Calendar drop-in must never reach a workflow artifact (#73).
        for profile in ("private", "release"):
            env = dict(os.environ, CALENDAR_PROFILE=profile, GITHUB_ACTIONS="true")
            result = subprocess.run(["bash", str(ROOT / "build.sh")], env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, 2, profile)
            self.assertIn("Sprite", result.stderr)

    def test_private_profile_is_refused_on_circleci(self):
        for profile in ("private", "release"):
            env = dict(os.environ, CALENDAR_PROFILE=profile, CIRCLECI="true")
            env.pop("GITHUB_ACTIONS", None)
            result = subprocess.run(["bash", str(ROOT / "build.sh")], env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, 2, profile)
            self.assertIn("Sprite", result.stderr)

    def test_unknown_profile_is_refused(self):
        env = dict(os.environ, CALENDAR_PROFILE="stable")
        result = subprocess.run(["bash", str(ROOT / "build.sh")], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
