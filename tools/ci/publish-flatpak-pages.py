#!/usr/bin/env python3
"""Publish a prepared Flatpak OSTree repository directory to a GitHub Pages branch (gh-pages)."""

from __future__ import annotations

import argparse
import base64
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request


API_BASE = "https://api.github.com"
API_VERSION = "2022-11-28"
USER_AGENT = "gnome-calendar-flatpak-pages"
GITHUB_KNOWN_HOST = (
    "github.com ssh-ed25519 "
    "AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl\n"
)
REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA_RE = re.compile(r"^[0-9a-f]{40}$")
BRANCH_RE = re.compile(r"^[A-Za-z0-9._/-]+$")

ALLOWED_APP_IDS = frozenset({
    "io.github.mtharpe.gnome_calendar",
    "io.github.mtharpe.gnome_calendar.Devel",
})
REQUIRED_FILES = (
    "gnome-calendar.flatpakrepo",
    ".nojekyll",
    "index.html",
    "repo/config",
    "repo/summary",
)


class PagesPublishError(RuntimeError):
    """Raised when Pages validation or publishing fails."""


def validate_pages_dir(pages_dir: Path) -> None:
    if not pages_dir.is_dir():
        raise PagesPublishError(f"Pages directory does not exist: {pages_dir}")
    for rel in REQUIRED_FILES:
        target = pages_dir / rel
        if not target.is_file() or target.is_symlink():
            raise PagesPublishError(f"Missing required Flatpak Pages file: {rel}")
    app_heads = pages_dir / "repo" / "refs" / "heads" / "app"
    if not app_heads.is_dir():
        raise PagesPublishError("OSTree repo is missing refs/heads/app")
    found_ids: set[str] = set()
    for path in sorted(app_heads.rglob("*")):
        if path.is_file():
            parts = path.relative_to(pages_dir / "repo" / "refs" / "heads").parts
            if len(parts) != 4 or parts[0] != "app":
                raise PagesPublishError(f"Unexpected OSTree ref: {'/'.join(parts)}")
            app_id = parts[1]
            if app_id not in ALLOWED_APP_IDS:
                raise PagesPublishError(f"Forbidden app ID in public Flatpak Pages repo: {app_id}")
            found_ids.add(app_id)
    missing = sorted(ALLOWED_APP_IDS - found_ids)
    if missing:
        raise PagesPublishError(f"Missing expected app IDs in OSTree repo: {', '.join(missing)}")


def resolve_sha(explicit_sha: str | None) -> str:
    sha = (explicit_sha or os.environ.get("CIRCLE_SHA1", "")).strip().lower()
    if not sha:
        res = subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True, check=False)
        if res.returncode == 0:
            sha = res.stdout.strip().lower()
    if not SHA_RE.fullmatch(sha):
        raise PagesPublishError(f"Commit SHA must be 40 lowercase hex digits (got {sha!r}).")
    return sha


def run_git(args: list[str], cwd: Path, env: dict[str, str]) -> None:
    res = subprocess.run(
        ["git", *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        # Never echo env vars or auth headers.
        stderr = (res.stderr or res.stdout or "").strip()
        raise PagesPublishError(f"git {' '.join(args[:2])} failed (rc={res.returncode}): {stderr[:400]}")


def decode_ssh_key(ssh_key_b64: str) -> bytes:
    try:
        raw = base64.b64decode(ssh_key_b64.strip(), validate=True)
    except Exception:
        raise PagesPublishError("FLATPAK_PAGES_SSH_KEY is not valid base64.") from None
    if not raw or b"PRIVATE KEY" not in raw:
        raise PagesPublishError("FLATPAK_PAGES_SSH_KEY does not contain a private key.")
    return raw


def push_pages_branch(
    pages_dir: Path,
    remote_url: str,
    branch: str,
    sha: str,
    token: str | None = None,
    ssh_key_b64: str | None = None,
) -> None:
    if not BRANCH_RE.fullmatch(branch) or ".." in branch:
        raise PagesPublishError(f"Invalid target branch: {branch!r}")

    with tempfile.TemporaryDirectory(prefix="flatpak-pages-push-") as tmp:
        tmp_path = Path(tmp)
        os.chmod(tmp_path, 0o700)
        work_dir = tmp_path / "site"
        shutil.copytree(pages_dir, work_dir)
        git_dir = work_dir / ".git"
        if git_dir.exists():
            shutil.rmtree(git_dir)

        git_env = {
            "PATH": os.environ.get("PATH", ""),
            "HOME": str(tmp_path),
            "GIT_TERMINAL_PROMPT": "0",
            "GIT_CONFIG_NOSYSTEM": "1",
        }
        if ssh_key_b64:
            key_bytes = decode_ssh_key(ssh_key_b64)
            key_file = tmp_path / "deploy_key"
            known_hosts = tmp_path / "known_hosts"
            old_umask = os.umask(0o077)
            try:
                key_file.write_bytes(key_bytes)
                known_hosts.write_text(GITHUB_KNOWN_HOST, encoding="utf-8")
            finally:
                os.umask(old_umask)
            git_env["GIT_SSH_COMMAND"] = (
                f"ssh -i {key_file} -o IdentitiesOnly=yes "
                f"-o StrictHostKeyChecking=yes -o UserKnownHostsFile={known_hosts}"
            )
        elif token:
            cfg = tmp_path / "gitconfig"
            basic = base64.b64encode(f"x-access-token:{token}".encode("utf-8")).decode("ascii")
            old_umask = os.umask(0o077)
            try:
                cfg.write_text(
                    "[http \"https://github.com/\"]\n"
                    f"\textraHeader = Authorization: Basic {basic}\n",
                    encoding="utf-8",
                )
            finally:
                os.umask(old_umask)
            git_env["GIT_CONFIG_GLOBAL"] = str(cfg)

        run_git(["init", "--initial-branch", branch], cwd=work_dir, env=git_env)
        run_git(["config", "user.name", "CircleCI Flatpak Publisher"], cwd=work_dir, env=git_env)
        run_git(["config", "user.email", "noreply@users.noreply.github.com"], cwd=work_dir, env=git_env)
        run_git(["config", "commit.gpgsign", "false"], cwd=work_dir, env=git_env)
        run_git(["add", "--all"], cwd=work_dir, env=git_env)
        run_git(
            ["commit", "-m", f"Publish Flatpak OSTree repo for {sha[:8]}"],
            cwd=work_dir,
            env=git_env,
        )
        run_git(["remote", "add", "pages", remote_url], cwd=work_dir, env=git_env)
        run_git(["push", "--force", "pages", f"HEAD:refs/heads/{branch}"], cwd=work_dir, env=git_env)


def ensure_github_pages_enabled(repo: str, branch: str, token: str, api_base: str = API_BASE) -> str | None:
    """Best-effort check/enable of GitHub Pages on the target branch; never fails the publish."""
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": API_VERSION,
        "User-Agent": USER_AGENT,
    }
    url = f"{api_base.rstrip('/')}/repos/{repo}/pages"
    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            data = json.loads(resp.read().decode("utf-8"))
            return data.get("html_url")
    except urllib.error.HTTPError as exc:
        if exc.code != 404:
            return None
    except urllib.error.URLError:
        return None

    payload = json.dumps({"source": {"branch": branch, "path": "/"}}).encode("utf-8")
    post_headers = dict(headers, **{"Content-Type": "application/json; charset=utf-8"})
    post_req = urllib.request.Request(url, data=payload, headers=post_headers, method="POST")
    try:
        with urllib.request.urlopen(post_req, timeout=30) as resp:
            data = json.loads(resp.read().decode("utf-8"))
            return data.get("html_url")
    except (urllib.error.HTTPError, urllib.error.URLError):
        return None


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pages-dir", type=Path, required=True, help="Prepared Flatpak Pages directory")
    parser.add_argument("--repo", default=os.environ.get("FLATPAK_PAGES_REPO", "mtharpe/gnome-calendar-fork"))
    parser.add_argument("--branch", default=os.environ.get("FLATPAK_PAGES_BRANCH", "gh-pages"))
    parser.add_argument("--sha", help="40-character commit SHA (defaults to CIRCLE_SHA1 or git HEAD)")
    parser.add_argument("--remote-url", help="Explicit git remote URL override (used in tests)")
    parser.add_argument("--dry-run", action="store_true", help="Validate staged directory without pushing")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        if not args.remote_url and not REPO_RE.fullmatch(args.repo):
            raise PagesPublishError(f"Invalid GitHub repository {args.repo!r}.")
        sha = resolve_sha(args.sha)
        validate_pages_dir(args.pages_dir)

        if args.dry_run:
            print(f"DRY RUN: would publish {args.pages_dir} ({sha[:8]}) to {args.repo} branch {args.branch}")
            return 0

        ssh_key_b64 = os.environ.get("FLATPAK_PAGES_SSH_KEY", "").strip()
        token = (
            os.environ.get("FLATPAK_PAGES_TOKEN", "").strip()
            or os.environ.get("GITHUB_TOKEN", "").strip()
            or os.environ.get("GH_TOKEN", "").strip()
        )
        if not args.remote_url and not ssh_key_b64 and not token:
            raise PagesPublishError(
                f"Missing FLATPAK_PAGES_SSH_KEY, FLATPAK_PAGES_TOKEN, or GITHUB_TOKEN for publishing to {args.repo}. "
                "Add a write deploy key as FLATPAK_PAGES_SSH_KEY (base64) or a fine-grained GitHub PAT "
                f"with Contents: Read and write on {args.repo} in CircleCI Project Settings -> Environment Variables."
            )

        if args.remote_url:
            remote_url = args.remote_url
        elif ssh_key_b64:
            remote_url = f"git@github.com:{args.repo}.git"
        else:
            remote_url = f"https://github.com/{args.repo}.git"

        push_pages_branch(
            pages_dir=args.pages_dir,
            remote_url=remote_url,
            branch=args.branch,
            sha=sha,
            token=token if (not args.remote_url and not ssh_key_b64) else None,
            ssh_key_b64=ssh_key_b64 if not args.remote_url else None,
        )

        pages_url = None
        if not args.remote_url and token:
            pages_url = ensure_github_pages_enabled(args.repo, args.branch, token)
        owner, name = args.repo.split("/", 1)
        expected_url = pages_url or f"https://{owner.lower()}.github.io/{name}/"
        print(f"Published Flatpak OSTree repo ({sha[:8]}) to {args.repo}:{args.branch} -> {expected_url}")
        if not args.remote_url and pages_url is None:
            print(
                f"Note: verify GitHub Pages is enabled on {args.repo} (Settings -> Pages -> Deploy from branch '{args.branch}', folder '/')."
            )
        return 0
    except PagesPublishError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
