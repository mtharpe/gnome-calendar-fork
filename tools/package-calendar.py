#!/usr/bin/env python3
"""Create one Calendar release containing the Flatpak and reminder extension."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import tarfile
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[1]
EXTENSION_UUID = "calendar-reminder-snooze@mtharpe.github.io"
RUNTIME_FILES = ("extension.js", "snooze.js", "stylesheet.css", "metadata.json")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--flatpak", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--app-id", choices=["io.github.mtharpe.gnome_calendar", "io.github.mtharpe.gnome_calendar.Devel", "org.gnome.Calendar"], default="io.github.mtharpe.gnome_calendar")
    parser.add_argument("--branch", default="master")
    args = parser.parse_args()
    if not (os.environ.get("CALENDAR_CI") or Path("/run/.containerenv").exists() or Path("/.dockerenv").exists()):
        parser.error("Development and packaging must run inside the container (or CI with CALENDAR_CI=1)")
    if not args.flatpak.is_file() or args.flatpak.is_symlink():
        parser.error("--flatpak must name a regular built Flatpak bundle")
    if not args.branch or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-" for c in args.branch):
        parser.error("Invalid Flatpak branch")

    extension = ROOT / "extension" / EXTENSION_UUID
    metadata = json.loads((extension / "metadata.json").read_text())
    if metadata["uuid"] != EXTENSION_UUID or not metadata.get("shell-version"):
        parser.error("Invalid bundled extension metadata")
    for name in RUNTIME_FILES:
        if not (extension / name).is_file() or (extension / name).is_symlink():
            parser.error(f"Missing regular extension runtime file: {name}")

    args.output_dir.mkdir(parents=True, exist_ok=True)
    destination = args.output_dir / "gnome-calendar-custom"
    archive_path = args.output_dir / "gnome-calendar-custom.tar.xz"
    if destination.exists() or archive_path.exists():
        parser.error("Release output already exists; select a fresh output directory")

    with tempfile.TemporaryDirectory(prefix=".calendar-package-", dir=args.output_dir) as temporary:
        staging = Path(temporary) / destination.name
        staging.mkdir()
        shutil.copyfile(args.flatpak, staging / "gnome-calendar.flatpak")
        with zipfile.ZipFile(staging / "calendar-reminders.shell-extension.zip", "w", zipfile.ZIP_DEFLATED) as archive:
            for name in RUNTIME_FILES:
                archive.write(extension / name, arcname=name)
        shutil.copyfile(ROOT / "tools/install-calendar.sh", staging / "install.sh")
        (staging / "install.sh").chmod(0o755)
        manifest = {
            "schema_version": 1, "app_id": args.app_id, "branch": args.branch,
            "extension_uuid": EXTENSION_UUID,
            "sha256": {
                name: hashlib.sha256((staging / name).read_bytes()).hexdigest()
                for name in ["gnome-calendar.flatpak", "calendar-reminders.shell-extension.zip", "install.sh"]
            },
        }
        (staging / "bundle.json").write_text(json.dumps(manifest, indent=2) + "\n")
        shutil.copyfile(ROOT / "docs/development/custom-calendar.md", staging / "CONFERENCING.md")
        readme_heading = (
            "GNOME Calendar development preview with integrated reminder snooze"
            if args.app_id.endswith(".Devel")
            else "GNOME Calendar with integrated reminder snooze"
        )
        (staging / "README.txt").write_text(
            f"{readme_heading}\n\n"
            "Zoom and Google Meet lifecycle checks passed; see CONFERENCING.md for provider availability and restrictions.\n"
            "Read CONFERENCING.md for setup, current restrictions, and validation status.\n"
            "The reminder extension supports GNOME Shell 50 and 51.\n\n"
            "Run ./install.sh on your GNOME desktop. It installs Calendar and its\n"
            "reminder extension together for your user account. Do not use sudo.\n"
            "Sign out and back in to load the installed extension update.\n"
            "No separate extension download or installation is needed.\n"
        )
        staging.rename(destination)
    with tarfile.open(archive_path, "w:xz") as archive:
        archive.add(destination, arcname=destination.name)
    print(f"Combined release: {archive_path}")
    print(f"Installer: {destination / 'install.sh'}")


if __name__ == "__main__":
    main()
