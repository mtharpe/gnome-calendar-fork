#!/usr/bin/env python3
"""Validate a Flatpak OSTree repo and generate GitHub Pages metadata (.flatpakrepo, index.html, .nojekyll)."""

from __future__ import annotations

import argparse
import base64
import configparser
from datetime import datetime, timezone
import html
import os
from pathlib import Path
import re
import subprocess
import sys


ALLOWED_APP_IDS = frozenset({
    "io.github.mtharpe.gnome_calendar",
    "io.github.mtharpe.gnome_calendar.Devel",
})
FORBIDDEN_APP_IDS = frozenset({
    "org.gnome.Calendar",
    "org.gnome.Calendar.Devel",
})
REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA_RE = re.compile(r"^[0-9a-f]{40}$")
REMOTE_NAME = "gnome-calendar-fork"
FLATPAKREPO_FILENAME = "gnome-calendar.flatpakrepo"


class PagesPrepError(RuntimeError):
    """Raised when the OSTree repo or generated Pages metadata fails validation."""


def default_pages_url(repo: str) -> str:
    if not REPO_RE.fullmatch(repo):
        raise PagesPrepError(f"Invalid GitHub repo {repo!r}.")
    owner, name = repo.split("/", 1)
    return f"https://{owner.lower()}.github.io/{name}"


def discover_app_refs(repo_dir: Path) -> list[str]:
    app_heads = repo_dir / "refs" / "heads" / "app"
    if not app_heads.is_dir():
        raise PagesPrepError(f"OSTree repo is missing refs/heads/app: {repo_dir}")
    refs: list[str] = []
    for path in sorted(app_heads.rglob("*")):
        if path.is_file():
            rel = path.relative_to(repo_dir / "refs" / "heads").as_posix()
            refs.append(rel)
    if not refs:
        raise PagesPrepError(f"No app refs found in OSTree repo: {repo_dir}")
    return refs


def validate_ostree_repo(repo_dir: Path) -> list[str]:
    if not (repo_dir / "config").is_file():
        raise PagesPrepError(f"OSTree repo is missing config file: {repo_dir}")
    if not (repo_dir / "summary").is_file():
        raise PagesPrepError(f"OSTree repo is missing summary file (run flatpak build-update-repo): {repo_dir}")

    refs = discover_app_refs(repo_dir)
    found_app_ids: set[str] = set()
    for ref in refs:
        parts = ref.split("/")
        if len(parts) != 4 or parts[0] != "app":
            raise PagesPrepError(f"Unexpected ref format in OSTree repo: {ref}")
        app_id = parts[1]
        if app_id in FORBIDDEN_APP_IDS or app_id not in ALLOWED_APP_IDS:
            raise PagesPrepError(f"Forbidden or unexpected app ID in public Flatpak repo: {app_id}")
        found_app_ids.add(app_id)

    missing = sorted(ALLOWED_APP_IDS - found_app_ids)
    if missing:
        raise PagesPrepError(f"OSTree repo is missing expected app IDs: {', '.join(missing)}")
    return refs


def encode_gpg_key(pubkey_path: Path) -> str:
    raw = pubkey_path.read_bytes()
    if not raw:
        raise PagesPrepError(f"GPG public key file is empty: {pubkey_path}")
    return base64.b64encode(raw).decode("ascii")


def render_flatpakrepo(pages_url: str, source_repo: str, gpg_key_b64: str | None = None) -> str:
    base = pages_url.rstrip("/")
    lines = [
        "[Flatpak Repo]",
        "Title=Calendar (GNOME Calendar Fork)",
        "Comment=GNOME Calendar with video conferencing, invitation replies, and reminder snooze",
        f"Url={base}/repo",
        f"Homepage=https://github.com/{source_repo}",
    ]
    if gpg_key_b64:
        lines.append(f"GPGKey={gpg_key_b64}")
    content = "\n".join(lines) + "\n"

    # Parse back with configparser to guarantee valid INI syntax.
    parser = configparser.ConfigParser()
    parser.read_string(content)
    if parser.get("Flatpak Repo", "Url") != f"{base}/repo":
        raise PagesPrepError("Generated .flatpakrepo failed Url verification.")
    return content


def render_index_html(
    pages_url: str,
    source_repo: str,
    sha: str,
    built_utc: str,
    gpg_signed: bool,
) -> str:
    base = pages_url.rstrip("/")
    flatpakrepo_url = f"{base}/{FLATPAKREPO_FILENAME}"
    gpg_flag = "" if gpg_signed else "--no-gpg-verify "
    esc_url = html.escape(flatpakrepo_url)
    esc_sha = html.escape(sha)
    esc_short = html.escape(sha[:8])
    esc_built = html.escape(built_utc)
    esc_repo = html.escape(source_repo)
    signing_note = (
        "GPG-signed repository."
        if gpg_signed
        else "Unsigned repository (uses <code>--no-gpg-verify</code> until a GPG key is configured in CI)."
    )
    return f"""<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Calendar — Flatpak Repository</title>
  <style>
    body {{ font-family: system-ui, -apple-system, sans-serif; max-width: 760px; margin: 2.5rem auto; padding: 0 1.25rem; line-height: 1.55; color: #1f2328; }}
    pre {{ background: #f6f8fa; padding: 0.9rem 1rem; border-radius: 8px; overflow-x: auto; }}
    code {{ font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 0.92em; }}
    h1, h2 {{ line-height: 1.25; }}
    .meta {{ color: #59636e; font-size: 0.92rem; }}
  </style>
</head>
<body>
  <h1>Calendar (GNOME Calendar Fork) — Flatpak Repository</h1>
  <p class="meta">Latest build: <code>{esc_short}</code> (<code>{esc_sha}</code>) &middot; Updated {esc_built} &middot; {signing_note}</p>

  <h2>Add remote &amp; install (supports <code>flatpak update</code> and GNOME Software)</h2>
  <pre><code>flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak remote-add --user --if-not-exists {gpg_flag}{REMOTE_NAME} {esc_url}
flatpak install --user -y --reinstall {REMOTE_NAME} io.github.mtharpe.gnome_calendar</code></pre>

  <h2>Upgrade anytime</h2>
  <pre><code>flatpak update --user io.github.mtharpe.gnome_calendar</code></pre>

  <h2>Development preview (optional, installs side by side)</h2>
  <pre><code>flatpak install --user -y --reinstall {REMOTE_NAME} io.github.mtharpe.gnome_calendar.Devel</code></pre>

  <p>Descriptor file: <a href="{FLATPAKREPO_FILENAME}"><code>{FLATPAKREPO_FILENAME}</code></a> &middot; Source: <a href="https://github.com/{esc_repo}">github.com/{esc_repo}</a></p>
</body>
</html>
"""


def resolve_sha(explicit_sha: str | None) -> str:
    sha = (explicit_sha or os.environ.get("CIRCLE_SHA1", "")).strip().lower()
    if not sha:
        res = subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True, check=False)
        if res.returncode == 0:
            sha = res.stdout.strip().lower()
    if not SHA_RE.fullmatch(sha):
        raise PagesPrepError(f"Commit SHA must be 40 lowercase hex digits (got {sha!r}).")
    return sha


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pages-dir", type=Path, required=True, help="Directory containing repo/ to prepare for GitHub Pages")
    parser.add_argument("--pages-repo", default=os.environ.get("FLATPAK_PAGES_REPO", "mtharpe/gnome-calendar-fork"))
    parser.add_argument("--pages-url", help="Public GitHub Pages base URL (default derived from --pages-repo)")
    parser.add_argument("--sha", help="40-character commit SHA (defaults to CIRCLE_SHA1 or git HEAD)")
    parser.add_argument("--gpg-pubkey-file", type=Path, help="Optional binary/armored GPG public key exported for .flatpakrepo")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        pages_dir: Path = args.pages_dir
        repo_dir = pages_dir / "repo"
        refs = validate_ostree_repo(repo_dir)
        sha = resolve_sha(args.sha)
        pages_url = (args.pages_url or "").strip() or default_pages_url(args.pages_repo)
        gpg_key_b64 = encode_gpg_key(args.gpg_pubkey_file) if args.gpg_pubkey_file else None
        built_utc = datetime.now(tz=timezone.utc).strftime("%Y-%m-%d %H:%M UTC")

        (pages_dir / FLATPAKREPO_FILENAME).write_text(
            render_flatpakrepo(pages_url, args.pages_repo, gpg_key_b64=gpg_key_b64),
            encoding="utf-8",
        )
        (pages_dir / ".nojekyll").write_text("", encoding="utf-8")
        (pages_dir / "index.html").write_text(
            render_index_html(pages_url, args.pages_repo, sha, built_utc, gpg_signed=bool(gpg_key_b64)),
            encoding="utf-8",
        )
        print(f"Prepared Flatpak Pages site in {pages_dir} for {pages_url} ({len(refs)} app refs, gpg_signed={bool(gpg_key_b64)})")
        return 0
    except PagesPrepError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
