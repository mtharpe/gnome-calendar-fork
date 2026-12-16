#!/usr/bin/env python3
"""Publish verified public and development Calendar Flatpak bundles to GitHub Releases."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request


API_BASE = "https://api.github.com"
UPLOADS_BASE = "https://uploads.github.com"
API_VERSION = "2022-11-28"
USER_AGENT = "gnome-calendar-circleci-release"

PROFILES = ("public", "development")
EXPECTED_ASSETS = tuple(
    name
    for profile in PROFILES
    for name in (
        f"calendar-{profile}.flatpak",
        f"gnome-calendar-custom-{profile}.tar.xz",
        f"SHA256SUMS-{profile}.txt",
    )
)

REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA_RE = re.compile(r"^[0-9a-f]{40}$")
TAG_RE = re.compile(r"^(?:build-[0-9]{8}-[0-9a-f]{7,40}|v[0-9A-Za-z._-]+)$")
CHECKSUM_LINE_RE = re.compile(r"^([0-9a-f]{64})  ([^\s/]+)$")


class ReleaseError(RuntimeError):
    """Raised when validation or a GitHub Releases API call fails."""


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def content_type_for(filename: str) -> str:
    if filename.endswith(".tar.xz"):
        return "application/x-xz"
    if filename.endswith(".txt"):
        return "text/plain; charset=utf-8"
    return "application/octet-stream"


def resolve_repo(explicit_repo: str | None, env: dict[str, str]) -> str:
    repo = explicit_repo or env.get("GITHUB_RELEASE_REPO", "").strip()
    if not repo:
        owner = env.get("CIRCLE_PROJECT_USERNAME", "").strip()
        name = env.get("CIRCLE_PROJECT_REPONAME", "").strip()
        if owner and name:
            repo = f"{owner}/{name}"
    if not repo or not REPO_RE.fullmatch(repo):
        raise ReleaseError(
            "Target GitHub repository is missing or invalid; set --repo, GITHUB_RELEASE_REPO, "
            "or CIRCLE_PROJECT_USERNAME/CIRCLE_PROJECT_REPONAME."
        )
    return repo


def resolve_sha(explicit_sha: str | None, env: dict[str, str], cwd: Path | None = None) -> str:
    sha = (explicit_sha or env.get("CIRCLE_SHA1", "")).strip().lower()
    if not sha:
        result = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=cwd,
            capture_output=True,
            text=True,
            check=False,
        )
        if result.returncode == 0:
            sha = result.stdout.strip().lower()
    if not SHA_RE.fullmatch(sha):
        raise ReleaseError(f"Commit SHA must be 40 lowercase hex digits (got {sha!r}).")
    return sha


def resolve_commit_date_utc(sha: str, cwd: Path | None = None) -> str:
    result = subprocess.run(
        ["git", "show", "-s", "--format=%ct", sha],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode == 0 and result.stdout.strip().isdigit():
        ts = int(result.stdout.strip())
        return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%Y%m%d")
    return datetime.now(tz=timezone.utc).strftime("%Y%m%d")


def default_tag_for(sha: str, date_yyyymmdd: str) -> str:
    return f"build-{date_yyyymmdd}-{sha[:8]}"


def validate_assets(assets_dir: Path) -> dict[str, Path]:
    if not assets_dir.is_dir():
        raise ReleaseError(f"Assets directory does not exist: {assets_dir}")

    entries = sorted(assets_dir.iterdir(), key=lambda p: p.name)
    present_names = [entry.name for entry in entries]
    expected_sorted = sorted(EXPECTED_ASSETS)
    if present_names != expected_sorted:
        missing = sorted(set(expected_sorted) - set(present_names))
        unexpected = sorted(set(present_names) - set(expected_sorted))
        parts = []
        if missing:
            parts.append(f"missing: {', '.join(missing)}")
        if unexpected:
            parts.append(f"unexpected: {', '.join(unexpected)}")
        raise ReleaseError(f"Release assets mismatch ({'; '.join(parts)}).")

    asset_map: dict[str, Path] = {}
    for entry in entries:
        if entry.is_symlink() or not entry.is_file():
            raise ReleaseError(f"Release asset must be a regular file (not symlink/dir): {entry.name}")
        if entry.stat().st_size == 0:
            raise ReleaseError(f"Release asset is empty: {entry.name}")
        asset_map[entry.name] = entry

    for profile in PROFILES:
        sums_name = f"SHA256SUMS-{profile}.txt"
        expected_targets = {
            f"calendar-{profile}.flatpak",
            f"gnome-calendar-custom-{profile}.tar.xz",
        }
        recorded: dict[str, str] = {}
        for lineno, raw_line in enumerate(asset_map[sums_name].read_text(encoding="utf-8").splitlines(), 1):
            line = raw_line.strip()
            if not line:
                continue
            match = CHECKSUM_LINE_RE.fullmatch(line)
            if not match:
                raise ReleaseError(f"Malformed checksum line in {sums_name}:{lineno}")
            digest, filename = match.groups()
            if filename in recorded:
                raise ReleaseError(f"Duplicate checksum entry for {filename} in {sums_name}")
            recorded[filename] = digest

        if set(recorded) != expected_targets:
            raise ReleaseError(
                f"{sums_name} entries {sorted(recorded)} do not match expected {sorted(expected_targets)}."
            )
        for filename, expected_digest in recorded.items():
            actual_digest = sha256_file(asset_map[filename])
            if actual_digest != expected_digest:
                raise ReleaseError(
                    f"SHA-256 mismatch for {filename} in {sums_name}: "
                    f"expected {expected_digest}, actual {actual_digest}"
                )

    return {name: asset_map[name] for name in EXPECTED_ASSETS}


def build_release_body(
    tag: str,
    sha: str,
    asset_map: dict[str, Path],
    build_url: str | None = None,
) -> str:
    public_sums = asset_map["SHA256SUMS-public.txt"].read_text(encoding="utf-8").strip()
    dev_sums = asset_map["SHA256SUMS-development.txt"].read_text(encoding="utf-8").strip()
    lines = [
        f"Automated CircleCI Flatpak release for commit `{sha}` (`{tag}`).",
        "",
        "### Profiles included",
        "- **`public`** (`io.github.mtharpe.gnome_calendar`): installs alongside stock GNOME Calendar.",
        "- **`development`** (`io.github.mtharpe.gnome_calendar.Devel`): preview build with striped icon.",
        "",
        "### Automatic upgrades via Flatpak remote (`flatpak update` / GNOME Software)",
        "Add the GPG-signed GitHub Pages Flatpak repository once and install from it (switches an existing bundle install in place while preserving `~/.var/app/io.github.mtharpe.gnome_calendar/`):",
        "```sh",
        "flatpak remote-add --user --if-not-exists gnome-calendar-fork https://mtharpe.github.io/gnome-calendar-fork/gnome-calendar.flatpakrepo",
        "flatpak install --user -y --reinstall gnome-calendar-fork io.github.mtharpe.gnome_calendar",
        "```",
        "Then upgrade anytime with:",
        "```sh",
        "flatpak update --user io.github.mtharpe.gnome_calendar",
        "```",
        "",
        "### Manual install or upgrade (`public`)",
        "Standalone Flatpak (stops any running instance and upgrades in place while preserving `~/.var/app/io.github.mtharpe.gnome_calendar/`):",
        "```sh",
        "flatpak kill io.github.mtharpe.gnome_calendar 2>/dev/null || true",
        "flatpak install --user -y --noninteractive --reinstall --bundle calendar-public.flatpak",
        "```",
        "",
        "Full bundle (installs or upgrades Flatpak + GNOME Shell reminder snooze extension in place):",
        "```sh",
        "sha256sum --check --ignore-missing SHA256SUMS-public.txt",
        "tar xf gnome-calendar-custom-public.tar.xz",
        "cd gnome-calendar-custom && ./install.sh",
        "```",
        "Sign out and back in after upgrading the full bundle so GNOME Shell reloads the reminder extension.",
        "",
        "### SHA-256 Checksums",
        "```",
        public_sums,
        dev_sums,
        "```",
    ]
    if build_url:
        lines.extend(["", f"CircleCI build: {build_url}"])
    return "\n".join(lines) + "\n"


class GitHubReleaseClient:
    """Minimal stdlib client for GitHub Releases REST API."""

    def __init__(self, repo: str, token: str, api_base: str = API_BASE, uploads_base: str = UPLOADS_BASE):
        self.repo = repo
        self.token = token
        self.api_base = api_base.rstrip("/")
        self.uploads_base = uploads_base.rstrip("/")

    def _headers(self, content_type: str | None = None) -> dict[str, str]:
        headers = {
            "Authorization": f"Bearer {self.token}",
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": API_VERSION,
            "User-Agent": USER_AGENT,
        }
        if content_type:
            headers["Content-Type"] = content_type
        return headers

    def _request_json(
        self,
        method: str,
        url: str,
        payload: dict | None = None,
        allow_404: bool = False,
    ) -> dict | list | None:
        data = json.dumps(payload).encode("utf-8") if payload is not None else None
        headers = self._headers("application/json; charset=utf-8" if payload is not None else None)
        req = urllib.request.Request(url, data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:
                raw = resp.read()
                return json.loads(raw.decode("utf-8")) if raw else None
        except urllib.error.HTTPError as exc:
            if allow_404 and exc.code == 404:
                return None
            detail = self._extract_error_message(exc)
            raise ReleaseError(f"GitHub API {method} {url} failed (HTTP {exc.code}): {detail}") from None
        except urllib.error.URLError as exc:
            raise ReleaseError(f"GitHub API {method} {url} network error: {exc.reason}") from None

    def _request_upload(self, url: str, data: bytes, content_type: str) -> dict:
        headers = self._headers(content_type)
        headers["Content-Length"] = str(len(data))
        req = urllib.request.Request(url, data=data, headers=headers, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=300) as resp:
                raw = resp.read()
                return json.loads(raw.decode("utf-8")) if raw else {}
        except urllib.error.HTTPError as exc:
            detail = self._extract_error_message(exc)
            raise ReleaseError(f"GitHub asset upload failed (HTTP {exc.code}): {detail}") from None
        except urllib.error.URLError as exc:
            raise ReleaseError(f"GitHub asset upload network error: {exc.reason}") from None

    @staticmethod
    def _extract_error_message(exc: urllib.error.HTTPError) -> str:
        try:
            raw = exc.read().decode("utf-8", errors="replace")
            parsed = json.loads(raw)
            if isinstance(parsed, dict) and parsed.get("message"):
                return str(parsed["message"])
            return raw.strip()[:200] or exc.reason
        except Exception:
            return str(exc.reason)

    def find_release_by_tag(self, tag: str) -> dict | None:
        encoded = urllib.parse.quote(tag, safe="")
        published = self._request_json(
            "GET",
            f"{self.api_base}/repos/{self.repo}/releases/tags/{encoded}",
            allow_404=True,
        )
        if isinstance(published, dict):
            return published
        releases = self._request_json(
            "GET",
            f"{self.api_base}/repos/{self.repo}/releases?per_page=30",
        )
        if isinstance(releases, list):
            for rel in releases:
                if isinstance(rel, dict) and rel.get("tag_name") == tag:
                    return rel
        return None

    def create_draft_release(self, tag: str, sha: str, name: str, body: str) -> dict:
        result = self._request_json(
            "POST",
            f"{self.api_base}/repos/{self.repo}/releases",
            payload={
                "tag_name": tag,
                "target_commitish": sha,
                "name": name,
                "body": body,
                "draft": True,
                "prerelease": False,
            },
        )
        if not isinstance(result, dict) or "id" not in result:
            raise ReleaseError("GitHub API returned an invalid response when creating draft release.")
        return result

    def update_release(self, release_id: int, payload: dict) -> dict:
        result = self._request_json(
            "PATCH",
            f"{self.api_base}/repos/{self.repo}/releases/{release_id}",
            payload=payload,
        )
        if not isinstance(result, dict) or "id" not in result:
            raise ReleaseError(f"GitHub API returned an invalid response when updating release {release_id}.")
        return result

    def delete_asset(self, asset_id: int) -> None:
        self._request_json(
            "DELETE",
            f"{self.api_base}/repos/{self.repo}/releases/assets/{asset_id}",
        )

    def upload_asset(self, release: dict, path: Path) -> dict:
        upload_template = release.get("upload_url") or ""
        if upload_template:
            base = upload_template.split("{", 1)[0]
        else:
            base = f"{self.uploads_base}/repos/{self.repo}/releases/{release['id']}/assets"
        url = f"{base}?name={urllib.parse.quote(path.name)}"
        return self._request_upload(url, path.read_bytes(), content_type_for(path.name))


def publish_release(
    client: GitHubReleaseClient,
    tag: str,
    sha: str,
    asset_map: dict[str, Path],
    build_url: str | None = None,
) -> dict:
    title = f"Calendar {tag}"
    body = build_release_body(tag, sha, asset_map, build_url=build_url)

    existing = client.find_release_by_tag(tag)
    if existing is None:
        release = client.create_draft_release(tag=tag, sha=sha, name=title, body=body)
    else:
        existing_commit = str(existing.get("target_commitish") or "").lower()
        if SHA_RE.fullmatch(existing_commit) and existing_commit != sha:
            raise ReleaseError(
                f"Existing release {tag} targets commit {existing_commit}, refusing to overwrite with {sha}."
            )
        release = client.update_release(
            int(existing["id"]),
            {
                "tag_name": tag,
                "target_commitish": sha,
                "name": title,
                "body": body,
            },
        )
        for asset in existing.get("assets") or []:
            if isinstance(asset, dict) and asset.get("name") in asset_map and "id" in asset:
                client.delete_asset(int(asset["id"]))

    for name in EXPECTED_ASSETS:
        client.upload_asset(release, asset_map[name])

    published = client.update_release(
        int(release["id"]),
        {
            "tag_name": tag,
            "target_commitish": sha,
            "name": title,
            "body": body,
            "draft": False,
            "prerelease": False,
            "make_latest": "true",
        },
    )
    return published


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assets-dir", type=Path, required=True, help="Directory with the 6 release assets")
    parser.add_argument("--repo", help="GitHub owner/repo (defaults to GITHUB_RELEASE_REPO or CircleCI env)")
    parser.add_argument("--sha", help="40-character commit SHA (defaults to CIRCLE_SHA1 or git HEAD)")
    parser.add_argument("--tag", help="Release tag (defaults to build-YYYYMMDD-<shortsha>)")
    parser.add_argument("--build-url", help="Optional CircleCI build URL (defaults to CIRCLE_BUILD_URL)")
    parser.add_argument("--dry-run", action="store_true", help="Validate inputs and print plan without calling GitHub")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    env = dict(os.environ)

    try:
        repo = resolve_repo(args.repo, env)
        sha = resolve_sha(args.sha, env)
        tag = (args.tag or "").strip() or default_tag_for(sha, resolve_commit_date_utc(sha))
        if not TAG_RE.fullmatch(tag):
            raise ReleaseError(f"Invalid release tag {tag!r}.")
        asset_map = validate_assets(args.assets_dir)
        build_url = args.build_url or env.get("CIRCLE_BUILD_URL", "").strip() or None

        if args.dry_run:
            print(f"DRY RUN: would publish {tag} ({sha}) to {repo}")
            for name in EXPECTED_ASSETS:
                print(f"  - {name} ({asset_map[name].stat().st_size} bytes)")
            return 0

        token = env.get("GITHUB_TOKEN", "").strip() or env.get("GH_TOKEN", "").strip()
        if not token:
            raise ReleaseError(
                "Missing GITHUB_TOKEN (or GH_TOKEN) environment variable. "
                f"Add a fine-grained GitHub PAT with Contents: Read and write on {repo} "
                "in CircleCI Project Settings -> Environment Variables."
            )

        client = GitHubReleaseClient(repo=repo, token=token)
        published = publish_release(
            client=client,
            tag=tag,
            sha=sha,
            asset_map=asset_map,
            build_url=build_url,
        )
        print(f"Published release {tag}: {published.get('html_url', f'https://github.com/{repo}/releases/tag/{tag}')}")
        return 0
    except ReleaseError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
