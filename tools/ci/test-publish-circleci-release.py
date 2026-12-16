#!/usr/bin/env python3
"""Unit tests for tools/ci/publish-circleci-release.py and .circleci/config.yml release wiring."""

from __future__ import annotations

import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.parse

import yaml


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/ci/publish-circleci-release.py"
CIRCLECI_CONFIG = ROOT / ".circleci/config.yml"
SAMPLE_SHA = "a1b2c3d4e5f60718293a4b5c6d7e8f9012345678"
OTHER_SHA = "9999999999999999999999999999999999999999"


def load_module():
    spec = importlib.util.spec_from_file_location("publish_circleci_release", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


MOD = load_module()


def make_assets(directory: Path) -> Path:
    directory.mkdir(parents=True, exist_ok=True)
    for profile in ("public", "development"):
        fp = directory / f"calendar-{profile}.flatpak"
        tar = directory / f"gnome-calendar-custom-{profile}.tar.xz"
        fp.write_bytes(f"flatpak-bytes-{profile}".encode("utf-8"))
        tar.write_bytes(f"tar-bytes-{profile}".encode("utf-8"))
        fp_sum = hashlib.sha256(fp.read_bytes()).hexdigest()
        tar_sum = hashlib.sha256(tar.read_bytes()).hexdigest()
        (directory / f"SHA256SUMS-{profile}.txt").write_text(
            f"{fp_sum}  {fp.name}\n{tar_sum}  {tar.name}\n",
            encoding="utf-8",
        )
    return directory


class FakeGitHubServer:
    """In-process mock GitHub Releases + Uploads server."""

    def __init__(self, initial_releases: list[dict] | None = None):
        self.releases: dict[int, dict] = {}
        self.next_release_id = 100
        self.next_asset_id = 500
        self.requests: list[tuple[str, str, dict | None]] = []
        self.uploaded_assets: dict[str, tuple[str, bytes]] = {}
        self.deleted_asset_ids: list[int] = []
        for rel in initial_releases or []:
            self.releases[rel["id"]] = rel

        parent = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                return

            def _send(self, code: int, payload: dict | list | None = None):
                body = json.dumps(payload).encode("utf-8") if payload is not None else b""
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if body:
                    self.wfile.write(body)

            def _read_body(self) -> bytes:
                length = int(self.headers.get("Content-Length", "0"))
                return self.rfile.read(length) if length else b""

            def do_GET(self):
                parsed = urllib.parse.urlsplit(self.path)
                parent.requests.append(("GET", parsed.path, None))
                if "/releases/tags/" in parsed.path:
                    tag = urllib.parse.unquote(parsed.path.rsplit("/releases/tags/", 1)[1])
                    for rel in parent.releases.values():
                        if rel.get("tag_name") == tag and not rel.get("draft"):
                            self._send(200, rel)
                            return
                    self._send(404, {"message": "Not Found"})
                    return
                if parsed.path.endswith("/releases"):
                    self._send(200, list(parent.releases.values()))
                    return
                self._send(404, {"message": "Not Found"})

            def do_POST(self):
                parsed = urllib.parse.urlsplit(self.path)
                raw = self._read_body()
                if parsed.path.endswith("/assets"):
                    qs = urllib.parse.parse_qs(parsed.query)
                    name = qs["name"][0]
                    ctype = self.headers.get("Content-Type", "")
                    parent.requests.append(("POST", f"{parsed.path}?name={name}", None))
                    parent.uploaded_assets[name] = (ctype, raw)
                    asset_id = parent.next_asset_id
                    parent.next_asset_id += 1
                    self._send(201, {"id": asset_id, "name": name})
                    return

                payload = json.loads(raw.decode("utf-8"))
                parent.requests.append(("POST", parsed.path, payload))
                rel_id = parent.next_release_id
                parent.next_release_id += 1
                rel = {
                    "id": rel_id,
                    "tag_name": payload["tag_name"],
                    "target_commitish": payload["target_commitish"],
                    "name": payload["name"],
                    "body": payload["body"],
                    "draft": payload.get("draft", False),
                    "prerelease": payload.get("prerelease", False),
                    "assets": [],
                    "upload_url": f"http://127.0.0.1:{parent.port}/repos/owner/repo/releases/{rel_id}/assets{{?name,label}}",
                    "html_url": f"https://example.org/owner/repo/releases/tag/{payload['tag_name']}",
                }
                parent.releases[rel_id] = rel
                self._send(201, rel)

            def do_PATCH(self):
                parsed = urllib.parse.urlsplit(self.path)
                payload = json.loads(self._read_body().decode("utf-8"))
                parent.requests.append(("PATCH", parsed.path, payload))
                rel_id = int(parsed.path.rsplit("/", 1)[1])
                rel = parent.releases[rel_id]
                rel.update(payload)
                self._send(200, rel)

            def do_DELETE(self):
                parsed = urllib.parse.urlsplit(self.path)
                parent.requests.append(("DELETE", parsed.path, None))
                asset_id = int(parsed.path.rsplit("/", 1)[1])
                parent.deleted_asset_ids.append(asset_id)
                self._send(204, None)

        self.server = HTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *args):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


class PublishCircleCIReleaseTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.assets = make_assets(Path(self.tmp.name) / "assets")

    def test_validate_assets_accepts_exact_public_and_development_set(self):
        asset_map = MOD.validate_assets(self.assets)
        self.assertEqual(tuple(asset_map.keys()), MOD.EXPECTED_ASSETS)

    def test_validate_assets_rejects_private_bundle(self):
        (self.assets / "calendar-private.flatpak").write_bytes(b"forbidden")
        with self.assertRaises(MOD.ReleaseError) as ctx:
            MOD.validate_assets(self.assets)
        self.assertIn("unexpected", str(ctx.exception))

    def test_validate_assets_rejects_missing_file(self):
        (self.assets / "calendar-development.flatpak").unlink()
        with self.assertRaises(MOD.ReleaseError) as ctx:
            MOD.validate_assets(self.assets)
        self.assertIn("missing", str(ctx.exception))

    def test_validate_assets_rejects_checksum_mismatch(self):
        (self.assets / "calendar-public.flatpak").write_bytes(b"tampered")
        with self.assertRaises(MOD.ReleaseError) as ctx:
            MOD.validate_assets(self.assets)
        self.assertIn("SHA-256 mismatch", str(ctx.exception))

    def test_validate_assets_rejects_symlink(self):
        target = Path(self.tmp.name) / "outside.flatpak"
        target.write_bytes(b"outside")
        fp = self.assets / "calendar-public.flatpak"
        fp.unlink()
        fp.symlink_to(target)
        with self.assertRaises(MOD.ReleaseError) as ctx:
            MOD.validate_assets(self.assets)
        self.assertIn("regular file", str(ctx.exception))

    def test_resolve_repo_and_default_tag(self):
        env = {"CIRCLE_PROJECT_USERNAME": "example-org", "CIRCLE_PROJECT_REPONAME": "calendar"}
        self.assertEqual(MOD.resolve_repo(None, env), "example-org/calendar")
        env["GITHUB_RELEASE_REPO"] = "override-org/override-repo"
        self.assertEqual(MOD.resolve_repo(None, env), "override-org/override-repo")
        self.assertEqual(MOD.default_tag_for(SAMPLE_SHA, "20261209"), "build-20261209-a1b2c3d4")

    def test_publish_fresh_release_is_atomic_draft_upload_publish_latest(self):
        asset_map = MOD.validate_assets(self.assets)
        with FakeGitHubServer() as gh:
            client = MOD.GitHubReleaseClient("owner/repo", "example-tok", gh.base_url, gh.base_url)
            published = MOD.publish_release(
                client=client,
                tag="build-20261209-a1b2c3d4",
                sha=SAMPLE_SHA,
                asset_map=asset_map,
                build_url="https://example.org/build/42",
            )
            self.assertFalse(published["draft"])
            self.assertFalse(published["prerelease"])
            self.assertEqual(published["make_latest"], "true")

            methods_paths = [(m, p) for m, p, _ in gh.requests]
            create_idx = methods_paths.index(("POST", "/repos/owner/repo/releases"))
            self.assertTrue(gh.requests[create_idx][2]["draft"])

            upload_indices = [i for i, (m, p) in enumerate(methods_paths) if m == "POST" and "/assets?name=" in p]
            self.assertEqual(len(upload_indices), 6)

            publish_idx = methods_paths.index(("PATCH", "/repos/owner/repo/releases/100"))
            self.assertGreater(min(upload_indices), create_idx)
            self.assertGreater(publish_idx, max(upload_indices))
            self.assertEqual(set(gh.uploaded_assets.keys()), set(MOD.EXPECTED_ASSETS))
            self.assertEqual(gh.uploaded_assets["calendar-public.flatpak"][0], "application/octet-stream")
            self.assertEqual(gh.uploaded_assets["gnome-calendar-custom-public.tar.xz"][0], "application/x-xz")
            self.assertEqual(gh.uploaded_assets["SHA256SUMS-public.txt"][0], "text/plain; charset=utf-8")
            self.assertIn("flatpak kill io.github.mtharpe.gnome_calendar", published["body"])
            self.assertIn(
                "flatpak install --user -y --noninteractive --reinstall --bundle calendar-public.flatpak",
                published["body"],
            )

    def test_rerun_replaces_existing_draft_assets_for_same_commit(self):
        asset_map = MOD.validate_assets(self.assets)
        existing_draft = {
            "id": 77,
            "tag_name": "build-20261209-a1b2c3d4",
            "target_commitish": SAMPLE_SHA,
            "draft": True,
            "prerelease": False,
            "assets": [{"id": 901, "name": "calendar-public.flatpak"}],
        }
        with FakeGitHubServer([existing_draft]) as gh:
            existing_draft["upload_url"] = f"{gh.base_url}/repos/owner/repo/releases/77/assets{{?name,label}}"
            client = MOD.GitHubReleaseClient("owner/repo", "example-tok", gh.base_url, gh.base_url)
            published = MOD.publish_release(client, "build-20261209-a1b2c3d4", SAMPLE_SHA, asset_map)
            self.assertEqual(published["id"], 77)
            self.assertFalse(published["draft"])
            self.assertEqual(gh.deleted_asset_ids, [901])
            self.assertEqual(len(gh.uploaded_assets), 6)

    def test_refuses_to_overwrite_release_for_different_commit(self):
        asset_map = MOD.validate_assets(self.assets)
        existing = {
            "id": 88,
            "tag_name": "build-20261209-a1b2c3d4",
            "target_commitish": OTHER_SHA,
            "draft": False,
            "assets": [],
        }
        with FakeGitHubServer([existing]) as gh:
            client = MOD.GitHubReleaseClient("owner/repo", "example-tok", gh.base_url, gh.base_url)
            with self.assertRaises(MOD.ReleaseError) as ctx:
                MOD.publish_release(client, "build-20261209-a1b2c3d4", SAMPLE_SHA, asset_map)
            self.assertIn("refusing to overwrite", str(ctx.exception))

    def test_cli_dry_run_and_missing_token_error(self):
        base_env = {
            "PATH": os.environ.get("PATH", ""),
            "CIRCLE_PROJECT_USERNAME": "example-org",
            "CIRCLE_PROJECT_REPONAME": "gnome-calendar",
            "CIRCLE_SHA1": SAMPLE_SHA,
        }
        dry = subprocess.run(
            ["python3", "-I", str(SCRIPT), "--assets-dir", str(self.assets), "--tag", "build-20261209-a1b2c3d4", "--dry-run"],
            env=base_env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertIn("DRY RUN: would publish build-20261209-a1b2c3d4", dry.stdout)

        missing = subprocess.run(
            ["python3", "-I", str(SCRIPT), "--assets-dir", str(self.assets), "--tag", "build-20261209-a1b2c3d4"],
            env=base_env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(missing.returncode, 1)
        self.assertIn("GITHUB_TOKEN", missing.stderr)

    def test_circleci_config_wires_main_release_jobs_and_consistent_fedora_pin(self):
        raw = CIRCLECI_CONFIG.read_text(encoding="utf-8")
        cfg = yaml.safe_load(raw)
        jobs = cfg["jobs"]
        self.assertIn("build-flatpaks", jobs)
        self.assertIn("publish-github-release", jobs)

        wf_jobs = cfg["workflows"]["validate"]["jobs"]
        by_name = {}
        for entry in wf_jobs:
            if isinstance(entry, str):
                by_name[entry] = {}
            else:
                name, body = next(iter(entry.items()))
                by_name[name] = body

        # Every test suite gates the release build: the SDK suite and the
        # Wayland-only UI suite both have to pass before Flatpaks are built.
        self.assertEqual(by_name["build-flatpaks"]["requires"], ["sdk-tests", "wayland-tests"])
        self.assertEqual(by_name["build-flatpaks"]["filters"]["branches"]["only"], "main")
        self.assertEqual(by_name["publish-github-release"]["requires"], ["build-flatpaks"])
        self.assertEqual(by_name["publish-github-release"]["filters"]["branches"]["only"], "main")

        # Never build the private drop-in profile in CircleCI.
        build_steps_text = json.dumps(jobs["build-flatpaks"]["steps"])
        self.assertNotIn("CALENDAR_PROFILE=private", build_steps_text)
        self.assertNotIn("CALENDAR_PROFILE=release", build_steps_text)
        self.assertIn("for profile in public development", build_steps_text)

        # Every pinned Fedora digest in .circleci/config.yml must agree.
        pins = re.findall(r"fedora:[0-9A-Za-z._-]+@sha256:[0-9a-f]{64}", raw)
        self.assertGreaterEqual(len(pins), 2)
        self.assertEqual(len(set(pins)), 1, f"Mismatched Fedora image pins: {pins}")


if __name__ == "__main__":
    unittest.main()
