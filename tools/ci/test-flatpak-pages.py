#!/usr/bin/env python3
"""Unit tests for tools/ci/prepare-flatpak-pages.py, publish-flatpak-pages.py, and CircleCI wiring."""

from __future__ import annotations

import base64
import configparser
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]
PREP_SCRIPT = ROOT / "tools/ci/prepare-flatpak-pages.py"
PUB_SCRIPT = ROOT / "tools/ci/publish-flatpak-pages.py"
CIRCLECI_CONFIG = ROOT / ".circleci/config.yml"
SAMPLE_SHA = "a1b2c3d4e5f60718293a4b5c6d7e8f9012345678"


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


PREP = load_module("prepare_flatpak_pages", PREP_SCRIPT)
PUB = load_module("publish_flatpak_pages", PUB_SCRIPT)


def make_ostree_repo(pages_dir: Path, app_ids=("io.github.mtharpe.gnome_calendar", "io.github.mtharpe.gnome_calendar.Devel")) -> Path:
    repo = pages_dir / "repo"
    repo.mkdir(parents=True, exist_ok=True)
    (repo / "config").write_text("[core]\nrepo_version=1\nmode=archive-z2\n", encoding="utf-8")
    (repo / "summary").write_bytes(b"ostree-summary-bytes")
    for app_id in app_ids:
        ref_file = repo / "refs" / "heads" / "app" / app_id / "x86_64" / "master"
        ref_file.parent.mkdir(parents=True, exist_ok=True)
        ref_file.write_text(f"{SAMPLE_SHA}\n", encoding="utf-8")
    return pages_dir


class FlatpakPagesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.pages_dir = make_ostree_repo(Path(self.tmp.name) / "flatpak-pages")

    def test_prepare_generates_valid_unsigned_pages_site(self):
        res = subprocess.run(
            [
                "python3", "-I", str(PREP_SCRIPT),
                "--pages-dir", str(self.pages_dir),
                "--pages-repo", "example-org/calendar-fork",
                "--sha", SAMPLE_SHA,
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue((self.pages_dir / ".nojekyll").is_file())
        self.assertTrue((self.pages_dir / "index.html").is_file())
        repo_file = self.pages_dir / "gnome-calendar.flatpakrepo"
        self.assertTrue(repo_file.is_file())

        parser = configparser.ConfigParser()
        parser.read(repo_file)
        self.assertEqual(parser.get("Flatpak Repo", "Url"), "https://example-org.github.io/calendar-fork/repo")
        self.assertFalse(parser.has_option("Flatpak Repo", "GPGKey"))

        index_html = (self.pages_dir / "index.html").read_text(encoding="utf-8")
        self.assertIn("--no-gpg-verify", index_html)
        self.assertIn("flatpak update --user io.github.mtharpe.gnome_calendar", index_html)
        self.assertIn(SAMPLE_SHA[:8], index_html)

    def test_prepare_embeds_gpg_key_when_provided(self):
        pubkey = Path(self.tmp.name) / "pubkey.gpg"
        pubkey.write_bytes(b"binary-gpg-pubkey-fixture")
        res = subprocess.run(
            [
                "python3", "-I", str(PREP_SCRIPT),
                "--pages-dir", str(self.pages_dir),
                "--pages-repo", "example-org/calendar-fork",
                "--sha", SAMPLE_SHA,
                "--gpg-pubkey-file", str(pubkey),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        parser = configparser.ConfigParser()
        parser.read(self.pages_dir / "gnome-calendar.flatpakrepo")
        self.assertEqual(
            parser.get("Flatpak Repo", "GPGKey"),
            base64.b64encode(b"binary-gpg-pubkey-fixture").decode("ascii"),
        )
        index_html = (self.pages_dir / "index.html").read_text(encoding="utf-8")
        self.assertNotIn("--no-gpg-verify", index_html)
        self.assertIn("GPG-signed repository", index_html)

    def test_prepare_refuses_private_org_gnome_calendar_ref(self):
        bad_dir = make_ostree_repo(
            Path(self.tmp.name) / "bad-pages",
            app_ids=("io.github.mtharpe.gnome_calendar", "io.github.mtharpe.gnome_calendar.Devel", "org.gnome.Calendar"),
        )
        res = subprocess.run(
            ["python3", "-I", str(PREP_SCRIPT), "--pages-dir", str(bad_dir), "--sha", SAMPLE_SHA],
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("org.gnome.Calendar", res.stderr)

    def test_publish_pushes_clean_single_commit_to_gh_pages(self):
        prep = subprocess.run(
            [
                "python3", "-I", str(PREP_SCRIPT),
                "--pages-dir", str(self.pages_dir),
                "--pages-repo", "example-org/calendar-fork",
                "--sha", SAMPLE_SHA,
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(prep.returncode, 0, prep.stderr)

        bare = Path(self.tmp.name) / "remote.git"
        subprocess.run(["git", "init", "--bare", str(bare)], check=True, capture_output=True)

        pub = subprocess.run(
            [
                "python3", "-I", str(PUB_SCRIPT),
                "--pages-dir", str(self.pages_dir),
                "--repo", "example-org/calendar-fork",
                "--branch", "gh-pages",
                "--sha", SAMPLE_SHA,
                "--remote-url", str(bare),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(pub.returncode, 0, pub.stderr)

        files = subprocess.run(
            ["git", "-C", str(bare), "ls-tree", "-r", "--name-only", "refs/heads/gh-pages"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.splitlines()
        self.assertIn(".nojekyll", files)
        self.assertIn("index.html", files)
        self.assertIn("gnome-calendar.flatpakrepo", files)
        self.assertIn("repo/summary", files)
        self.assertIn("repo/refs/heads/app/io.github.mtharpe.gnome_calendar/x86_64/master", files)

        count = subprocess.run(
            ["git", "-C", str(bare), "rev-list", "--count", "refs/heads/gh-pages"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()
        self.assertEqual(count, "1")

    def test_publish_dry_run_and_missing_token_error(self):
        subprocess.run(
            ["python3", "-I", str(PREP_SCRIPT), "--pages-dir", str(self.pages_dir), "--sha", SAMPLE_SHA],
            check=True,
            capture_output=True,
        )
        clean_env = {"PATH": os.environ.get("PATH", ""), "CIRCLE_SHA1": SAMPLE_SHA}
        dry = subprocess.run(
            ["python3", "-I", str(PUB_SCRIPT), "--pages-dir", str(self.pages_dir), "--dry-run"],
            env=clean_env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertIn("DRY RUN", dry.stdout)

        missing = subprocess.run(
            ["python3", "-I", str(PUB_SCRIPT), "--pages-dir", str(self.pages_dir)],
            env=clean_env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(missing.returncode, 1)
        self.assertIn("FLATPAK_PAGES_SSH_KEY", missing.stderr)

    def test_decode_ssh_key_validates_base64_and_header(self):
        with self.assertRaises(PUB.PagesPublishError):
            PUB.decode_ssh_key("not-valid-base64!!!")
        with self.assertRaises(PUB.PagesPublishError):
            PUB.decode_ssh_key(base64.b64encode(b"not a key").decode("ascii"))
        sample = b"FAKE OPENSSH PRIVATE KEY FIXTURE"
        self.assertEqual(PUB.decode_ssh_key(base64.b64encode(sample).decode("ascii")), sample)

    def test_circleci_wires_publish_flatpak_repo_on_main(self):
        cfg = yaml.safe_load(CIRCLECI_CONFIG.read_text(encoding="utf-8"))
        self.assertIn("publish-flatpak-repo", cfg["jobs"])

        wf_jobs = cfg["workflows"]["validate"]["jobs"]
        by_name = {}
        for entry in wf_jobs:
            if isinstance(entry, str):
                by_name[entry] = {}
            else:
                name, body = next(iter(entry.items()))
                by_name[name] = body

        self.assertEqual(by_name["publish-flatpak-repo"]["requires"], ["build-flatpaks"])
        self.assertEqual(by_name["publish-flatpak-repo"]["filters"]["branches"]["only"], "main")

        build_text = json.dumps(cfg["jobs"]["build-flatpaks"]["steps"])
        self.assertIn("flatpak build-update-repo", build_text)
        self.assertIn("prepare-flatpak-pages.py", build_text)
        self.assertIn("dist/flatpak-pages", build_text)

    def test_signed_build_signs_and_verifies_every_ref(self):
        # flatpak-builder writes appstream commits unsigned, and
        # build-update-repo keeps an unchanged one, so a remote with a GPGKey
        # refuses "appstream2/x86_64: no signatures found". The signed build
        # must sign every ref left unsigned and fail if any still is.
        raw = CIRCLECI_CONFIG.read_text(encoding="utf-8")
        cfg = yaml.safe_load(raw)
        build_text = json.dumps(cfg["jobs"]["build-flatpaks"]["steps"])
        self.assertIn("ostree gpg-sign", build_text)
        self.assertIn("--print-detached-metadata-key=ostree.gpgsigs", build_text)
        self.assertIn("Unsigned refs in the published repository", build_text)
        # The ostree CLI must be installed in the build container.
        self.assertRegex(raw, r"flatpak flatpak-builder[^\n]*\bostree\b")


if __name__ == "__main__":
    unittest.main()
