#!/usr/bin/env python3
"""Fail-closed tag and draft-release transaction used by release.yml.

The helpers are injected with an API client so the Tests workflow can exercise
all decision paths without creating tags or releases.
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import tarfile

TAG_RE = re.compile(r"v[0-9A-Za-z._-]+\Z")
SHA_RE = re.compile(r"[0-9a-f]{40}\Z")
ASSET_NAMES = {
    "calendar-development.flatpak",
    "calendar-public.flatpak",
    "gnome-calendar-custom-development.tar.xz",
    "gnome-calendar-custom-public.tar.xz",
    "SHA256SUMS-development.txt",
    "SHA256SUMS-public.txt",
}
PROFILE_ASSETS = {
    "development": {"calendar-development.flatpak", "gnome-calendar-custom-development.tar.xz"},
    # Only the public identity is published (#73); the private org.gnome.Calendar
    # drop-in stays a workflow artifact for the owner.
    "public": {"calendar-public.flatpak", "gnome-calendar-custom-public.tar.xz"},
}
# What each published bundle must contain, checked from its bytes (#73).
PROFILE_APP_IDS = {
    "development": "io.github.mtharpe.gnome_calendar.Devel",
    "public": "io.github.mtharpe.gnome_calendar",
}
# The owner's private drop-in; no published asset may carry it.
PRIVATE_APP_ID = "org.gnome.Calendar"
BUNDLE_DIR = "gnome-calendar-custom"


class GateError(RuntimeError):
    """A release invariant was not proven."""

    def __init__(self, message, evidence=None):
        super().__init__(message)
        self.evidence = evidence or {}


class ApiError(GateError):
    """GitHub returned an error or an invalid API response."""


def _require_tag(tag):
    if not isinstance(tag, str) or not TAG_RE.fullmatch(tag):
        raise GateError(f"Invalid release tag: {tag!r}")


def _require_sha(value, label="commit SHA"):
    if not isinstance(value, str) or not SHA_RE.fullmatch(value):
        raise GateError(f"{label} must be a full lowercase 40-character SHA")


def _release_id(release):
    """The positive integer ID of a release record, or None."""
    value = release.get("id") if isinstance(release, dict) else None
    if isinstance(value, int) and not isinstance(value, bool) and value > 0:
        return value
    return None


def releases_for_tag(api, tag):
    """Every release named `tag`, drafts included (#85).

    GET releases/tags/{tag} only returns published releases (a draft 404s there),
    so nothing here asks by tag: the paginated release list is filtered by tag_name
    instead. GitHub lists drafts only to a token with push access, so the
    read-only preflights can still miss a draft; the write jobs (create-tag and
    stage-draft, contents: write) repeat the check and are the ones that count.
    A malformed list fails closed.
    """
    _require_tag(tag)
    releases = api.list_releases()
    if not isinstance(releases, list):
        raise ApiError("Release list response was not a list")
    matches = []
    for release in releases:
        if not isinstance(release, dict) or not isinstance(release.get("tag_name"), str):
            raise ApiError("Release list contains a malformed release record")
        if release["tag_name"] == tag:
            matches.append(release)
    return matches


def _describe_releases(releases):
    return ", ".join(
        f"{_release_id(release) or 'no ID'} ({'draft' if release.get('draft') is True else 'published'})"
        for release in releases
    ) or "none"


def require_no_release(api, tag, message):
    """Fail closed when any release, draft or published, already names `tag`.

    An existing draft is never reused: it was staged by an earlier run whose assets,
    notes and target this run's owner approval does not cover. The owner deletes it
    by hand (after checking it), then starts a new dispatch.
    """
    existing = releases_for_tag(api, tag)
    if existing:
        raise GateError(f"{message}: {_describe_releases(existing)}; reconcile manually by ID")


def single_release(api, tag, context, *, expected_id=None):
    """The one release named `tag`; 0 or more than 1 (duplicate drafts) fails closed.

    With `expected_id`, the single match must also be that release.
    """
    matches = releases_for_tag(api, tag)
    if len(matches) != 1:
        raise GateError(
            f"{context}: expected exactly one release for {tag}, found {len(matches)} "
            f"({_describe_releases(matches)}); reconcile manually by ID"
        )
    release_id = _release_id(matches[0])
    if release_id is None:
        raise GateError(f"{context}: the release for {tag} has no valid ID")
    if expected_id is not None and release_id != expected_id:
        raise GateError(
            f"{context}: the release for {tag} is {release_id}, not {expected_id}; reconcile manually by ID"
        )
    return matches[0]


def created_draft_id(api, tag, created):
    """The ID of the draft `create_draft_release` just made (#85).

    The ID the create call returned is used when there is one; `gh release create`
    returns none, so the draft is then found in the release list. Either way the
    list must hold exactly one release for the tag, and it must be a draft: the
    preflight just saw none, so 0 or 2+ means something else is writing releases.
    """
    release = single_release(api, tag, "Draft creation", expected_id=_release_id(created))
    if release.get("draft") is not True:
        raise GateError(
            f"Draft creation: release {_release_id(release)} for {tag} is not a draft; reconcile manually by ID"
        )
    return _release_id(release)


def _object(value, label):
    if not isinstance(value, dict):
        raise GateError(f"Malformed {label}: object is missing")
    kind = value.get("type")
    digest = value.get("sha")
    if kind not in {"tag", "commit"}:
        raise GateError(f"Malformed {label}: unsupported object type {kind!r}")
    _require_sha(digest, f"{label} SHA")
    return kind, digest


def verify_tag_ref(tag, expected_sha, get_ref, get_tag, max_depth=5):
    """Resolve a singular tag ref, peel bounded tag objects, and require SHA equality.

    `get_ref(tag)` returns a JSON ref object or None only for an HTTP 404.
    `get_tag(sha)` reads one annotated tag object. All other API errors must raise.
    """
    _require_tag(tag)
    _require_sha(expected_sha, "build SHA")
    if not isinstance(max_depth, int) or isinstance(max_depth, bool) or max_depth < 0:
        raise GateError("Tag peel depth must be a non-negative integer")
    response = get_ref(tag)
    if response is None:
        raise GateError(f"Tag {tag} is absent")
    if not isinstance(response, dict) or response.get("ref") != f"refs/tags/{tag}":
        raise GateError("Malformed tag ref response: exact ref name is missing or mismatched")

    kind, digest = _object(response.get("object"), "tag ref object")
    seen = set()
    depth = 0
    while kind == "tag":
        if digest in seen:
            raise GateError(f"Tag object cycle detected while peeling {tag}")
        seen.add(digest)
        if depth >= max_depth:
            raise GateError(f"Tag {tag} exceeds the maximum peel depth of {max_depth}")
        annotated = get_tag(digest)
        if not isinstance(annotated, dict):
            raise GateError(f"Malformed annotated tag object {digest}")
        kind, digest = _object(annotated.get("object"), f"annotated tag object {digest}")
        depth += 1

    if kind != "commit":
        raise GateError(f"Tag {tag} does not resolve to a commit")
    if digest != expected_sha:
        raise GateError(f"Tag {tag} points at {digest}, not the build SHA {expected_sha}")
    return digest


def _match_ruleset_ref_pattern(full_ref, pattern):
    """Match a full Git ref against a GitHub ruleset ref_name pattern."""
    if not isinstance(pattern, str) or not pattern:
        return False
    if pattern == "~ALL":
        return True
    parts = []
    i = 0
    length = len(pattern)
    while i < length:
        if pattern[i:i + 3] == "**/":
            parts.append("(?:.*/)?")
            i += 3
        elif pattern[i:i + 2] == "**":
            parts.append(".*")
            i += 2
        elif pattern[i] == "*":
            parts.append("[^/]*")
            i += 1
        elif pattern[i] == "?":
            parts.append("[^/]")
            i += 1
        else:
            parts.append(re.escape(pattern[i]))
            i += 1
    return re.fullmatch("".join(parts), full_ref) is not None


def verify_tag_protection(ruleset, ruleset_id, repository, tag, *, owner_attested_no_bypass=False,
                          defer_bypass_attestation=False):
    """Require an active repo-scoped update/delete ruleset covering this tag."""
    _require_tag(tag)
    try:
        expected_id = int(ruleset_id)
    except (TypeError, ValueError):
        raise GateError("RELEASE_TAG_RULESET_ID must identify the enforced release-tag ruleset")
    if isinstance(ruleset_id, bool) or expected_id <= 0:
        raise GateError("RELEASE_TAG_RULESET_ID must be a positive integer")
    if not isinstance(ruleset, dict) or ruleset.get("id") != expected_id:
        raise GateError("Configured release-tag ruleset was not found")
    if ruleset.get("source_type") != "Repository" or str(ruleset.get("source", "")).lower() != repository.lower():
        raise GateError("Release-tag ruleset must be scoped to this repository")
    if ruleset.get("target") != "tag" or ruleset.get("enforcement") != "active":
        raise GateError("Release-tag ruleset must target tags and be actively enforced")

    conditions = ruleset.get("conditions")
    ref_name = conditions.get("ref_name") if isinstance(conditions, dict) else None
    includes = ref_name.get("include") if isinstance(ref_name, dict) else None
    excludes = ref_name.get("exclude") if isinstance(ref_name, dict) else None
    if not isinstance(includes, list) or not isinstance(excludes, list):
        raise GateError("Release-tag ruleset has malformed ref-name conditions")
    full_ref = f"refs/tags/{tag}"
    if not any(_match_ruleset_ref_pattern(full_ref, pattern) for pattern in includes):
        raise GateError(f"Release-tag ruleset does not include {full_ref}")
    if any(_match_ruleset_ref_pattern(full_ref, pattern) for pattern in excludes):
        raise GateError(f"Release-tag ruleset excludes {full_ref}")

    rules = ruleset.get("rules")
    if not isinstance(rules, list):
        raise GateError("Release-tag ruleset has malformed rules")
    types = {rule.get("type") for rule in rules if isinstance(rule, dict)}
    if not {"update", "deletion"}.issubset(types) or "creation" in types:
        raise GateError("Release-tag ruleset must block updates/deletions and allow create-only refs")
    bypass = ruleset.get("bypass_actors")
    if bypass is None and "bypass_actors" not in ruleset and owner_attested_no_bypass:
        bypass_evidence = "owner-attested"
    elif bypass is None and "bypass_actors" not in ruleset and defer_bypass_attestation:
        bypass_evidence = "awaiting-owner-attestation"
    elif isinstance(bypass, list) and not bypass:
        bypass_evidence = "api"
    else:
        raise GateError("Release-tag ruleset must have no bypass actors")
    updated_at = ruleset.get("updated_at")
    if not isinstance(updated_at, str) or not updated_at:
        raise GateError("Release-tag ruleset has no update timestamp to bind approval")
    return {"id": expected_id, "name": ruleset.get("name", ""),
            "updated_at": updated_at, "bypass_evidence": bypass_evidence}


def ensure_tag_ref(tag, expected_sha, event, get_ref, get_tag, create_ref):
    """Preserve and verify existing tags; only workflow_dispatch may create an absent ref.

    A create conflict or uncertain API response is an error. There is no retry or
    update path. A successful create is followed by a fresh strict ref read.
    """
    _require_tag(tag)
    _require_sha(expected_sha, "build SHA")
    current = get_ref(tag)
    if current is not None:
        verify_tag_ref(tag, expected_sha, lambda _tag: current, get_tag)
        return "preserved"
    if event != "workflow_dispatch":
        raise GateError(f"Tag {tag} is absent for a tag-push release")

    created = create_ref(tag, expected_sha)
    expected_ref = f"refs/tags/{tag}"
    if not isinstance(created, dict) or created.get("ref") != expected_ref:
        raise GateError("Tag creation response was malformed; no retry will be attempted")
    kind, digest = _object(created.get("object"), "tag creation response")
    if kind != "commit" or digest != expected_sha:
        raise GateError("Tag creation response did not confirm the requested commit SHA")
    verify_tag_ref(tag, expected_sha, get_ref, get_tag)
    return "created"


def make_asset_manifest(asset_dir):
    """Hash expected local release assets and verify each profile checksum file."""
    root = pathlib.Path(asset_dir)
    if not root.is_dir():
        raise GateError(f"Release assets directory is missing: {root}")
    entries = list(root.iterdir())
    if any(p.is_symlink() or not p.is_file() for p in entries):
        raise GateError("Release assets directory contains a non-regular file")
    paths = {p.name: p for p in entries}
    if set(paths) != ASSET_NAMES:
        missing = sorted(ASSET_NAMES - set(paths))
        extra = sorted(set(paths) - ASSET_NAMES)
        raise GateError(f"Unexpected release asset set (missing={missing}, extra={extra})")

    manifest = {}
    for name, path in paths.items():
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        manifest[name] = {"sha256": digest, "size": path.stat().st_size}

    for profile, expected_names in PROFILE_ASSETS.items():
        checksum_name = f"SHA256SUMS-{profile}.txt"
        entries = {}
        for line in paths[checksum_name].read_text().splitlines():
            pieces = line.split(maxsplit=1)
            if len(pieces) != 2:
                raise GateError(f"Malformed checksum line in {checksum_name}")
            checksum, filename = pieces
            filename = filename.lstrip("*")
            if not re.fullmatch(r"[0-9a-f]{64}", checksum) or filename in entries:
                raise GateError(f"Malformed or duplicate checksum in {checksum_name}")
            entries[filename] = checksum
        if set(entries) != expected_names:
            raise GateError(f"{checksum_name} does not list exactly the {profile} bundle assets")
        for filename, checksum in entries.items():
            if checksum != manifest[filename]["sha256"]:
                raise GateError(f"Checksum mismatch for {filename}")
    for profile, app_id in PROFILE_APP_IDS.items():
        verify_bundle_identity(paths, profile, app_id)
    return manifest


def _flatpak_ref_app_ids(data):
    """App IDs named by Flatpak refs ("app/<id>/<arch>/<branch>") in bundle bytes.

    A Flatpak bundle stores its ref uncompressed in the superblock metadata."""
    return {m.decode() for m in re.findall(rb"app/([A-Za-z0-9_.-]+)/[A-Za-z0-9_]+/[A-Za-z0-9_.-]+\x00", data)}


def verify_bundle_identity(paths, profile, app_id):
    """Check one profile's assets carry app_id by content, not by file name (#73)."""
    flatpak = paths[f"calendar-{profile}.flatpak"].read_bytes()
    found = _flatpak_ref_app_ids(flatpak)
    if found != {app_id}:
        raise GateError(f"calendar-{profile}.flatpak is not {app_id} (refs: {sorted(found)})")
    archive_name = f"gnome-calendar-custom-{profile}.tar.xz"
    try:
        with tarfile.open(paths[archive_name], "r:xz") as archive:
            manifest = json.load(archive.extractfile(f"{BUNDLE_DIR}/bundle.json"))
            inner = archive.extractfile(f"{BUNDLE_DIR}/gnome-calendar.flatpak").read()
    except (tarfile.TarError, KeyError, AttributeError, OSError, ValueError) as error:
        raise GateError(f"{archive_name} is not a readable Calendar bundle: {error}") from None
    if not isinstance(manifest, dict) or manifest.get("app_id") != app_id:
        raise GateError(f"{archive_name} declares app_id {manifest.get('app_id') if isinstance(manifest, dict) else None!r}, expected {app_id}")
    if inner != flatpak:
        raise GateError(f"{archive_name} does not contain calendar-{profile}.flatpak")
    if PRIVATE_APP_ID in found or manifest.get("app_id") == PRIVATE_APP_ID:
        raise GateError(f"{profile} assets carry the private {PRIVATE_APP_ID} identity")


def verify_release_record(release, release_id, tag, expected_sha, asset_manifest, draft):
    """Verify one release record by ID, expected tag/SHA, draft state, and uploaded assets."""
    _require_tag(tag)
    _require_sha(expected_sha, "build SHA")
    if not isinstance(release_id, int) or isinstance(release_id, bool) or release_id <= 0:
        raise GateError("Release ID must be a positive integer")
    if not isinstance(release, dict) or release.get("id") != release_id:
        raise GateError("Release response did not match the staged release ID")
    if release.get("tag_name") != tag or release.get("target_commitish") != expected_sha:
        raise GateError("Release tag or expected build SHA did not match")
    if release.get("draft") is not draft:
        raise GateError(f"Release draft state was not {draft}")
    assets = release.get("assets")
    if not isinstance(assets, list):
        raise GateError("Release assets response was malformed")
    by_name = {}
    for asset in assets:
        if not isinstance(asset, dict) or not isinstance(asset.get("name"), str):
            raise GateError("Release contains a malformed asset")
        name = asset["name"]
        if name in by_name:
            raise GateError(f"Release contains duplicate asset {name}")
        by_name[name] = asset
    if set(by_name) != set(asset_manifest):
        raise GateError("Release asset names did not match the staged assets")
    for name, expected in asset_manifest.items():
        asset = by_name[name]
        if asset.get("state") != "uploaded":
            raise GateError(f"Release asset {name} is not uploaded")
        if asset.get("digest") != f"sha256:{expected['sha256']}" or asset.get("size") != expected["size"]:
            raise GateError(f"Release asset digest or size mismatch for {name}")
    return True


def read_draft_verification(path, expected_file_sha256, *, repository, tag,
                            expected_sha, release_id, asset_manifest,
                            ruleset_id, ruleset_updated_at):
    """Verify the stager's exact draft record and complete asset manifest artifact."""
    draft_path = pathlib.Path(path)
    if draft_path.is_symlink() or not draft_path.is_file():
        raise GateError("Stager draft-verification artifact is missing or not a regular file")
    raw = draft_path.read_bytes()
    actual_file_sha = hashlib.sha256(raw).hexdigest()
    if not isinstance(expected_file_sha256, str) or actual_file_sha != expected_file_sha256:
        raise GateError("Stager draft-verification artifact SHA-256 changed")
    try:
        record = json.loads(raw)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise GateError("Stager draft-verification artifact is malformed JSON") from error
    expected_fields = {
        "schema", "repository", "tag", "build_sha", "tag_sha", "draft",
        "release_id", "asset_manifest", "asset_manifest_sha256",
        "ruleset_id", "ruleset_updated_at",
    }
    if not isinstance(record, dict) or set(record) != expected_fields:
        raise GateError("Stager draft-verification artifact has missing or unexpected fields")
    if record.get("schema") != "gnome-calendar-release-draft/v1":
        raise GateError("Unsupported stager draft-verification schema")
    if isinstance(ruleset_id, bool):
        raise GateError("RELEASE_TAG_RULESET_ID must be a positive integer")
    try:
        expected_ruleset_id = int(ruleset_id)
    except (TypeError, ValueError):
        raise GateError("RELEASE_TAG_RULESET_ID must be a positive integer")
    if expected_ruleset_id <= 0:
        raise GateError("RELEASE_TAG_RULESET_ID must be a positive integer")
    if (record.get("repository") != repository or record.get("tag") != tag
            or record.get("build_sha") != expected_sha or record.get("tag_sha") != expected_sha
            or record.get("release_id") != release_id or isinstance(record.get("release_id"), bool)
            or record.get("draft") is not True
            or isinstance(record.get("ruleset_id"), bool)
            or record.get("ruleset_id") != expected_ruleset_id
            or record.get("ruleset_updated_at") != ruleset_updated_at):
        raise GateError("Stager draft-verification artifact does not match the expected transaction")
    if record.get("asset_manifest") != asset_manifest:
        raise GateError("Stager draft-verification manifest differs from the local assets")
    canonical = json.dumps(asset_manifest, sort_keys=True, separators=(",", ":")).encode("utf-8")
    manifest_sha = hashlib.sha256(canonical).hexdigest()
    if record.get("asset_manifest_sha256") != manifest_sha:
        raise GateError("Stager draft-verification manifest digest is invalid")
    return record


def _get_protected_ruleset(api, repository, ruleset_id, tag, *, owner_attested_no_bypass=False,
                           defer_bypass_attestation=False):
    if isinstance(ruleset_id, bool):
        raise GateError("RELEASE_TAG_RULESET_ID must be positive")
    try:
        expected_id = int(ruleset_id)
    except (TypeError, ValueError):
        raise GateError("RELEASE_TAG_RULESET_ID is not configured")
    if expected_id <= 0:
        raise GateError("RELEASE_TAG_RULESET_ID must be positive")
    summaries = api.list_tag_rulesets()
    if not isinstance(summaries, list):
        raise ApiError("Malformed repository rulesets response")
    matches = [item for item in summaries if isinstance(item, dict) and item.get("id") == expected_id]
    if len(matches) != 1:
        raise GateError("Configured release-tag ruleset is missing or ambiguous")
    summary = matches[0]
    if summary.get("source_type") != "Repository" or str(summary.get("source", "")).lower() != repository.lower():
        raise GateError("Configured ruleset must be repository-scoped")
    detail = api.get_tag_ruleset(expected_id)
    return verify_tag_protection(
        detail, expected_id, repository, tag,
        owner_attested_no_bypass=owner_attested_no_bypass,
        defer_bypass_attestation=defer_bypass_attestation,
    )


def run_release_transaction(api, *, repo, tag, sha, event, ruleset_id, assets,
                            title="Calendar release", notes="", prerelease=False):
    """Create/verify a protected tag, stage a draft, verify assets, then publish by ID.

    `api` is a GitHub API adapter. The operation is intentionally single-attempt:
    uncertain create/publish responses are reconciled by read, never retried or deleted.
    """
    _require_tag(tag)
    _require_sha(sha, "build SHA")
    if not isinstance(assets, dict) or not assets:
        raise GateError("No staged assets were supplied")
    evidence = {"tag": tag, "expected_sha": sha, "release_id": None, "tag_action": None}

    def protected():
        return _get_protected_ruleset(api, repo, ruleset_id, tag)

    try:
        evidence["ruleset"] = protected()
        require_no_release(api, tag, f"A release for {tag} already exists; refusing reuse")

        evidence["tag_action"] = ensure_tag_ref(
            tag, sha, event, api.get_tag_ref, api.get_annotated_tag, api.create_tag_ref
        )
        evidence["tag_sha"] = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        evidence["ruleset"] = protected()

        try:
            draft = api.create_draft_release(tag, sha, assets, title=title, notes=notes, prerelease=prerelease)
        except Exception as error:
            # Read once to capture a draft ID if creation response was uncertain. Never retry.
            try:
                uncertain = releases_for_tag(api, tag)
                if len(uncertain) != 1 or _release_id(uncertain[0]) is None:
                    evidence["create_reconciliation"] = (
                        f"{len(uncertain)} releases name the tag: {_describe_releases(uncertain)}"
                    )
                else:
                    evidence["release_id"] = _release_id(uncertain[0])
                    observed = api.get_release(evidence["release_id"])
                    if isinstance(observed, dict):
                        evidence["create_reconciled_by_id"] = {
                            "draft": observed.get("draft"),
                            "tag_name": observed.get("tag_name"),
                            "asset_names": sorted(
                                asset.get("name", "") for asset in (observed.get("assets") or [])
                                if isinstance(asset, dict)
                            ),
                        }
                    else:
                        evidence["create_reconciliation"] = "release lookup returned malformed data"
            except Exception:
                evidence["create_reconciliation"] = "release ID could not be confirmed"
            raise GateError(f"Draft creation failed or was uncertain; do not retry automatically: {error}", evidence) from error

        release_id = created_draft_id(api, tag, draft)
        evidence["release_id"] = release_id
        draft = api.get_release(release_id)
        verify_release_record(draft, release_id, tag, sha, assets, draft=True)
        evidence["asset_digests"] = {name: data["sha256"] for name, data in sorted(assets.items())}

        draft = api.get_release(release_id)
        verify_release_record(draft, release_id, tag, sha, assets, draft=True)
        evidence["ruleset"] = protected()
        evidence["tag_sha"] = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        try:
            api.publish_release(release_id)
        except Exception as error:
            evidence["publish_response"] = "uncertain"
            # Reconcile the exact staged release by ID. No second PATCH is attempted.
            observed = api.get_release(release_id)
            if observed.get("draft") is True:
                raise GateError(f"Publish outcome uncertain; release {release_id} remains draft; no retry: {error}", evidence) from error
            evidence["reconciled_by_id"] = True

        published = api.get_release(release_id)
        verify_release_record(published, release_id, tag, sha, assets, draft=False)
        evidence["ruleset"] = protected()
        evidence["tag_sha"] = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        evidence["published"] = True
        return evidence
    except GateError as error:
        if not error.evidence:
            error.evidence = evidence
        raise


def _owner_approval(api, *, repo, tag, sha, ruleset_id, stage, nonce,
                    run_id, run_attempt, accepted_commit_sha,
                    accepted_claim_sha256, issued_at, expires_at,
                    ruleset_updated_at, preflight_release_absent=None,
                    preflight_tag_state=None, check_preflight=False,
                    draft_release_id=None, assets=None,
                    asset_manifest_sha256=None):
    """Re-fetch and verify the exact owner approval accepted by the read-only wait job."""
    from owner_assertion import verify_owner_assertion_ref

    owner = repo.split("/", 1)[0]
    ruleset = _get_protected_ruleset(
        api, repo, ruleset_id, tag, defer_bypass_attestation=True,
    )
    if ruleset["updated_at"] != ruleset_updated_at:
        raise GateError("Release-tag ruleset changed after the owner challenge")

    if stage == "pre-tag":
        if preflight_release_absent is not True or preflight_tag_state not in {"absent", "matching"}:
            raise GateError("Pre-tag approval is missing its release/tag preflight evidence")
        if check_preflight:
            # Runs in the write job, whose token sees drafts: a draft left by an earlier
            # dispatch stops the run here, before the tag is created (#85).
            require_no_release(api, tag, "A release appeared for this tag after the pre-tag challenge")
            ref = api.get_tag_ref(tag)
            if ref is None:
                current_tag_state = "absent"
            else:
                verify_tag_ref(tag, sha, lambda _tag: ref, api.get_annotated_tag)
                current_tag_state = "matching"
            if current_tag_state != preflight_tag_state:
                raise GateError("Tag state changed after the pre-tag owner challenge")

    build = api.get_commit(sha)
    build_commit = build.get("commit") if isinstance(build, dict) else None
    build_tree_obj = build_commit.get("tree") if isinstance(build_commit, dict) else None
    build_tree = build_tree_obj.get("sha") if isinstance(build_tree_obj, dict) else None
    if not isinstance(build_tree, str) or not SHA_RE.fullmatch(build_tree):
        raise GateError("Build commit has no full tree SHA to bind the owner assertion")
    manifest_hash = None
    if stage == "final-publish":
        if not isinstance(assets, dict) or not assets:
            raise GateError("Final owner assertion requires the verified local asset manifest")
        canonical = json.dumps(assets, sort_keys=True, separators=(",", ":")).encode("utf-8")
        manifest_hash = hashlib.sha256(canonical).hexdigest()
    expected = {
        "repository": repo,
        "owner": owner,
        "ruleset_id": int(ruleset_id),
        "ruleset_updated_at": ruleset["updated_at"],
        "run_id": run_id,
        "run_attempt": run_attempt,
        "nonce": nonce,
        "build_sha": sha,
        "build_tree_sha": build_tree,
        "tag": tag,
        "stage": stage,
        "issued_at": issued_at,
        "expires_at": expires_at,
        "preflight_release_absent": preflight_release_absent,
        "preflight_tag_state": preflight_tag_state,
        "draft_release_id": draft_release_id if stage == "final-publish" else None,
        "asset_manifest_sha256": asset_manifest_sha256 if stage == "final-publish" else None,
    }
    if stage == "final-publish" and manifest_hash != asset_manifest_sha256:
        raise GateError("Final approval asset manifest does not match the staged files")
    approval = verify_owner_assertion_ref(
        api, owner=owner, owner_email=f"{owner}@users.noreply.github.com",
        run_id=run_id, run_attempt=run_attempt, stage=stage, nonce=nonce,
        expected=expected,
    )
    if approval["commit_sha"] != accepted_commit_sha:
        raise GateError("Owner assertion ref moved after the read-only approval job accepted it")
    if approval["claim_sha256"] != accepted_claim_sha256:
        raise GateError("Owner assertion claim changed after the read-only approval job accepted it")
    # The signed owner claim is the narrowly scoped no-bypass evidence when the
    # workflow token cannot see bypass_actors. Other visible ruleset fields have
    # already been checked, and a non-empty visible bypass list always fails.
    observed = _get_protected_ruleset(
        api, repo, ruleset_id, tag, owner_attested_no_bypass=True,
    )
    if observed["updated_at"] != approval["claim"]["ruleset_updated_at"]:
        raise GateError("Release-tag ruleset changed after the owner assertion was issued")
    return approval, observed


def run_release_phase(api, *, phase, repo, tag, sha, ruleset_id, event, assets,
                      run_id, run_attempt, nonce, draft_release_id=None,
                      title="Calendar release", notes="", prerelease=False,
                      accepted_commit_sha="", accepted_claim_sha256="",
                      issued_at="", expires_at="", ruleset_updated_at="",
                      preflight_release_absent=None, preflight_tag_state=None,
                      draft_verification_path=None, draft_verification_sha256=None):
    """Run exactly one approval-bound write phase; never retry uncertain writes."""
    _require_tag(tag)
    _require_sha(sha, "build SHA")
    if event != "workflow_dispatch" or isinstance(run_attempt, bool) or run_attempt != 1:
        raise GateError("Release writes require the first workflow_dispatch attempt")
    if phase == "create-tag":
        approval, _ruleset = _owner_approval(
            api, repo=repo, tag=tag, sha=sha, ruleset_id=ruleset_id,
            stage="pre-tag", nonce=nonce, run_id=run_id, run_attempt=run_attempt,
            accepted_commit_sha=accepted_commit_sha,
            accepted_claim_sha256=accepted_claim_sha256,
            issued_at=issued_at, expires_at=expires_at,
            ruleset_updated_at=ruleset_updated_at,
            preflight_release_absent=preflight_release_absent,
            preflight_tag_state=preflight_tag_state, check_preflight=True,
        )
        try:
            tag_action = ensure_tag_ref(
                tag, sha, event, api.get_tag_ref, api.get_annotated_tag, api.create_tag_ref,
            )
        except Exception as error:
            evidence = {"tag": tag, "expected_sha": sha, "write": "create-tag",
                        "write_response": "uncertain", "automatic_retry": False}
            try:
                observed_ref = api.get_tag_ref(tag)
                if observed_ref is None:
                    evidence["observed_tag_state"] = "absent"
                else:
                    evidence["observed_tag_sha"] = verify_tag_ref(
                        tag, sha, lambda _tag: observed_ref, api.get_annotated_tag,
                    )
            except Exception as read_error:
                evidence["reconciliation_error"] = str(read_error)
            raise GateError(
                f"Tag create failed or was uncertain; no retry, reconcile manually: {error}",
                evidence,
            ) from error
        tag_sha = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        ruleset = _get_protected_ruleset(
            api, repo, ruleset_id, tag, owner_attested_no_bypass=True,
        )
        if ruleset["updated_at"] != approval["claim"]["ruleset_updated_at"]:
            raise GateError("Release-tag ruleset changed during tag creation")
        return {"phase": phase, "tag_action": tag_action, "tag_sha": tag_sha,
                "ruleset": ruleset, "approval_ref": approval["ref"]}

    if phase == "stage-draft":
        approval, ruleset = _owner_approval(
            api, repo=repo, tag=tag, sha=sha, ruleset_id=ruleset_id,
            stage="pre-tag", nonce=nonce, run_id=run_id, run_attempt=run_attempt,
            accepted_commit_sha=accepted_commit_sha,
            accepted_claim_sha256=accepted_claim_sha256,
            issued_at=issued_at, expires_at=expires_at,
            ruleset_updated_at=ruleset_updated_at,
            preflight_release_absent=preflight_release_absent,
            preflight_tag_state=preflight_tag_state,
        )
        tag_sha = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        require_no_release(api, tag, "A release already exists for this tag")
        try:
            draft = api.create_draft_release(
                tag, sha, assets, title=title, notes=notes,
                prerelease=prerelease or ("-" in tag),
            )
        except Exception as error:
            evidence = {"tag": tag, "expected_sha": sha, "write": "create-draft",
                        "write_response": "uncertain", "release_id": None,
                        "automatic_retry": False}
            try:
                uncertain = releases_for_tag(api, tag)
                if len(uncertain) > 1:
                    evidence["observed_release_ids"] = [_release_id(item) for item in uncertain]
                    evidence["reconciliation_error"] = f"{len(uncertain)} releases name the tag"
                elif uncertain:
                    release_id = _release_id(uncertain[0])
                    if release_id is not None:
                        evidence["release_id"] = release_id
                        observed = api.get_release(release_id)
                        if isinstance(observed, dict):
                            evidence["observed_draft"] = observed.get("draft")
                            evidence["observed_tag"] = observed.get("tag_name")
                            evidence["observed_asset_names"] = sorted(
                                asset.get("name", "") for asset in (observed.get("assets") or [])
                                if isinstance(asset, dict)
                            )
                        else:
                            evidence["reconciliation_error"] = "Release lookup returned a non-object response"
                    else:
                        evidence["reconciliation_error"] = "Release lookup returned no valid ID"
                else:
                    evidence["observed_release_state"] = "absent"
            except Exception as read_error:
                evidence["reconciliation_error"] = str(read_error)
            raise GateError(
                f"Draft create failed or was uncertain; no retry or deletion, reconcile manually: {error}",
                evidence,
            ) from error
        release_id = created_draft_id(api, tag, draft)
        verify_release_record(api.get_release(release_id), release_id, tag, sha, assets, draft=True)
        canonical = json.dumps(assets, sort_keys=True, separators=(",", ":")).encode("utf-8")
        latest_ruleset = _get_protected_ruleset(
            api, repo, ruleset_id, tag, owner_attested_no_bypass=True,
        )
        if latest_ruleset["updated_at"] != approval["claim"]["ruleset_updated_at"]:
            raise GateError("Release-tag ruleset changed while staging the draft")
        manifest_sha256 = hashlib.sha256(canonical).hexdigest()
        draft_verification = {
            "schema": "gnome-calendar-release-draft/v1",
            "repository": repo,
            "tag": tag,
            "build_sha": sha,
            "tag_sha": tag_sha,
            "draft": True,
            "release_id": release_id,
            "asset_manifest": assets,
            "asset_manifest_sha256": manifest_sha256,
            "ruleset_id": int(ruleset_id),
            "ruleset_updated_at": latest_ruleset["updated_at"],
        }
        return {"phase": phase, "release_id": release_id, "tag_sha": tag_sha,
                "asset_manifest_sha256": manifest_sha256,
                "draft_verification": draft_verification,
                "ruleset": latest_ruleset}

    if phase == "publish":
        if draft_verification_path is None:
            raise GateError("Publishing requires the stager's verified draft artifact")
        draft_verification = read_draft_verification(
            draft_verification_path, draft_verification_sha256,
            repository=repo, tag=tag, expected_sha=sha,
            release_id=draft_release_id, asset_manifest=assets,
            ruleset_id=ruleset_id, ruleset_updated_at=ruleset_updated_at,
        )
        approval, _ruleset = _owner_approval(
            api, repo=repo, tag=tag, sha=sha, ruleset_id=ruleset_id,
            stage="final-publish", nonce=nonce, run_id=run_id,
            run_attempt=run_attempt, draft_release_id=draft_release_id, assets=assets,
            accepted_commit_sha=accepted_commit_sha,
            accepted_claim_sha256=accepted_claim_sha256,
            issued_at=issued_at, expires_at=expires_at,
            ruleset_updated_at=ruleset_updated_at,
            preflight_release_absent=None, preflight_tag_state=None,
            asset_manifest_sha256=draft_verification["asset_manifest_sha256"],
        )
        if not isinstance(draft_release_id, int) or isinstance(draft_release_id, bool) or draft_release_id <= 0:
            raise GateError("Publishing requires the exact staged draft release ID")
        by_tag = single_release(
            api, tag, "The tag does not identify the approved draft", expected_id=draft_release_id,
        )
        if by_tag.get("draft") is not True:
            raise GateError("The tag does not identify the approved draft; reconcile manually by ID")
        tag_sha = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        draft = api.get_release(draft_release_id)
        verify_release_record(draft, draft_release_id, tag, sha, assets, draft=True)
        ruleset = _get_protected_ruleset(
            api, repo, ruleset_id, tag, owner_attested_no_bypass=True,
        )
        if ruleset["updated_at"] != approval["claim"]["ruleset_updated_at"]:
            raise GateError("Release-tag ruleset changed before publish")
        try:
            api.publish_release(draft_release_id)
        except Exception as error:
            evidence = {
                "tag": tag,
                "expected_sha": sha,
                "write": "publish",
                "write_response": "uncertain",
                "release_id": draft_release_id,
                "automatic_retry": False,
            }
            try:
                observed = api.get_release(draft_release_id)
            except Exception as read_error:
                evidence["reconciliation_error"] = str(read_error)
                raise GateError(
                    f"Publish outcome uncertain; could not reconcile release {draft_release_id}; do not retry: {error}",
                    evidence,
                ) from error
            if not isinstance(observed, dict):
                evidence["reconciliation_error"] = "Release lookup returned a non-object response"
                raise GateError(
                    f"Publish outcome uncertain; malformed release response for {draft_release_id}; do not retry: {error}",
                    evidence,
                ) from error
            evidence["observed_draft"] = observed.get("draft")
            evidence["observed_tag"] = observed.get("tag_name")
            if observed.get("draft") is True:
                raise GateError(
                    f"Publish outcome uncertain; draft remains; do not retry: {error}",
                    evidence,
                ) from error
            if observed.get("draft") is not False:
                evidence["reconciliation_error"] = "Release draft state was neither true nor false"
                raise GateError(
                    f"Publish outcome uncertain; draft state could not be confirmed; do not retry: {error}",
                    evidence,
                ) from error
        published = api.get_release(draft_release_id)
        verify_release_record(published, draft_release_id, tag, sha, assets, draft=False)
        final_ref_sha = verify_tag_ref(tag, sha, api.get_tag_ref, api.get_annotated_tag)
        final_ruleset = _get_protected_ruleset(
            api, repo, ruleset_id, tag, owner_attested_no_bypass=True,
        )
        if final_ruleset["updated_at"] != approval["claim"]["ruleset_updated_at"]:
            raise GateError("Release-tag ruleset changed during publication")
        return {"phase": phase, "published": True, "release_id": draft_release_id,
                "tag_sha": final_ref_sha, "approval_ref": approval["ref"],
                "asset_manifest_sha256": approval["claim"]["asset_manifest_sha256"],
                "ruleset": final_ruleset}
    raise GateError(f"Unknown release transaction phase: {phase}")


class GitHubApi:
    """Small `gh` adapter; all GitHub network access stays in the approved CLI."""
    def __init__(self, repository):
        self.repository = repository

    def _api(self, endpoint, method="GET", fields=None, paginate=False, allow_404=False):
        command = ["gh", "api"]
        if paginate:
            command += ["--paginate", "--slurp"]
        if method != "GET":
            command += ["--method", method]
        for key, value in (fields or {}).items():
            command += ["--field", f"{key}={str(value).lower() if isinstance(value, bool) else value}"]
        command.append(endpoint)
        process = subprocess.run(command, capture_output=True, text=True)
        if process.returncode:
            if allow_404 and re.search(r"HTTP 404\b", process.stderr):
                return None
            raise ApiError(f"GitHub API {method} {endpoint} failed: {process.stderr.strip()}")
        try:
            return json.loads(process.stdout)
        except json.JSONDecodeError as error:
            raise ApiError(f"GitHub API {method} {endpoint} returned malformed JSON") from error

    def list_tag_rulesets(self):
        pages = self._api(
            f"repos/{self.repository}/rulesets?targets=tag&includes_parents=true&per_page=100",
            paginate=True,
        )
        if not isinstance(pages, list):
            raise ApiError("Repository rulesets response was not a list")
        if pages and all(isinstance(page, list) for page in pages):
            return [rule for page in pages for rule in page]
        return pages

    def get_tag_ruleset(self, ruleset_id):
        return self._api(f"repos/{self.repository}/rulesets/{ruleset_id}")

    def get_ref(self, ref):
        return self._api(f"repos/{self.repository}/git/ref/{ref}", allow_404=True)

    def get_commit(self, commit_sha):
        return self._api(f"repos/{self.repository}/commits/{commit_sha}")

    def get_owner_ssh_signing_keys(self, owner):
        pages = self._api(f"users/{owner}/ssh_signing_keys?per_page=100", paginate=True)
        if not isinstance(pages, list):
            raise ApiError("Owner SSH signing-key response was malformed")
        if all(isinstance(page, list) for page in pages):
            keys = [item for page in pages for item in page]
        else:
            keys = pages
        return [item["key"] for item in keys if isinstance(item, dict) and isinstance(item.get("key"), str)]

    def get_tag_ref(self, tag):
        return self._api(f"repos/{self.repository}/git/ref/tags/{tag}", allow_404=True)

    def get_annotated_tag(self, object_sha):
        return self._api(f"repos/{self.repository}/git/tags/{object_sha}")

    def create_tag_ref(self, tag, commit_sha):
        return self._api(
            f"repos/{self.repository}/git/refs", method="POST",
            fields={"ref": f"refs/tags/{tag}", "sha": commit_sha},
        )

    def list_releases(self):
        """Every release of the repository, all pages; drafts only for a push token (#85)."""
        pages = self._api(f"repos/{self.repository}/releases?per_page=100", paginate=True)
        if not isinstance(pages, list):
            raise ApiError("Release list response was not a list")
        if all(isinstance(page, list) for page in pages):
            return [release for page in pages for release in page]
        return pages

    def create_draft_release(self, tag, commit_sha, asset_manifest, *, title, notes, prerelease):
        asset_paths = [str(pathlib.Path(os.environ.get("RELEASE_ASSET_DIR", "assets")) / name)
                       for name in sorted(asset_manifest)]
        command = [
            "gh", "release", "create", tag, *asset_paths,
            "--draft", "--verify-tag", "--target", commit_sha,
            "--title", title, "--notes", notes, "--repo", self.repository,
        ]
        if prerelease:
            command.append("--prerelease")
        process = subprocess.run(command, capture_output=True, text=True)
        if process.returncode:
            raise ApiError(f"Draft release command failed: {process.stderr.strip()}")
        # `gh release create` prints the release URL, not its ID (a draft's URL names an
        # untagged-* placeholder), and GET releases/tags/{tag} 404s on drafts (#85): the
        # caller finds the new draft in the release list (created_draft_id).
        return None

    def get_release(self, release_id):
        return self._api(f"repos/{self.repository}/releases/{release_id}")

    def publish_release(self, release_id):
        return self._api(
            f"repos/{self.repository}/releases/{release_id}", method="PATCH", fields={"draft": False}
        )

def _write_summary(evidence, error=None, state=None):
    summary_path = os.environ.get("GITHUB_STEP_SUMMARY")
    if not summary_path:
        return
    if state is None:
        state = "BLOCKED" if error else "PUBLISHED"
    lines = [f"## Release transaction: {state}", "", "```json",
             json.dumps(evidence, sort_keys=True, indent=2), "```"]
    if error:
        lines.extend(["", f"Failure: {error}"])
    with open(summary_path, "a", encoding="utf-8") as output:
        output.write("\n".join(lines) + "\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-protection-only", action="store_true",
                        help="verify the configured active tag ruleset and exit")
    parser.add_argument("--phase", choices=("create-tag", "stage-draft", "publish"),
                        help="execute one approval-bound release transaction stage")
    parser.add_argument("--check-release-absent", action="store_true",
                        help="fail unless no release, draft or published, names TAG (read-only)")
    args = parser.parse_args(argv)
    repo = os.environ.get("GH_REPO", "")
    tag = os.environ.get("TAG", "")
    sha = os.environ.get("SHA", "")
    event = os.environ.get("EVENT", "")
    ruleset_id = os.environ.get("RELEASE_TAG_RULESET_ID", "")
    title = os.environ.get("RELEASE_TITLE", f"Calendar {tag}")
    notes = os.environ.get("RELEASE_NOTES") or (
        f"Installable Calendar bundles built by GitHub Actions from {sha}.\n"
        "Per profile: calendar-<profile>.flatpak (the app) and "
        "gnome-calendar-custom-<profile>.tar.xz (the bundle with the reminder "
        "extension and install.sh). SHA256SUMS-<profile>.txt lists the checksums. "
        "Install by hand; public installs io.github.mtharpe.gnome_calendar next to "
        "GNOME Calendar, development installs io.github.mtharpe.gnome_calendar.Devel."
    )
    prerelease_input = os.environ.get("PRERELEASE_INPUT", os.environ.get("PRERELEASE", "false"))
    prerelease = prerelease_input.lower() == "true" or "-" in tag
    evidence = {"tag": tag, "expected_sha": sha, "release_id": None}
    try:
        if not repo:
            raise GateError("GH_REPO is required")
        api = GitHubApi(repo)
        if args.check_release_absent:
            # tools/ci/check-release-tag.sh, early and read-only: it sees drafts only if
            # the token can; the create-tag phase repeats the check with a write token.
            require_no_release(api, tag, f"A release for {tag} already exists; refusing to touch it")
            print(f"No release for {tag} yet (a draft shows only to a token with push access).")
            return 0
        if args.check_protection_only:
            if not tag:
                raise GateError("TAG is required for release-tag protection verification")
            evidence["ruleset"] = _get_protected_ruleset(api, repo, ruleset_id, tag)
            _write_summary(evidence, state="PROTECTION VERIFIED (NO RELEASE)")
            print(json.dumps(evidence, sort_keys=True))
            return 0
        if args.phase:
            try:
                run_id = int(os.environ.get("GITHUB_RUN_ID", ""))
                run_attempt = int(os.environ.get("GITHUB_RUN_ATTEMPT", ""))
                draft_id = os.environ.get("DRAFT_RELEASE_ID", "")
                draft_id = int(draft_id) if draft_id else None
            except ValueError as error:
                raise GateError("Workflow run and draft IDs must be integers") from error
            preflight_value = os.environ.get("PREFLIGHT_RELEASE_ABSENT", "")
            if preflight_value.lower() not in {"", "true", "false"}:
                raise GateError("PREFLIGHT_RELEASE_ABSENT must be true, false, or empty")
            preflight_release_absent = True if preflight_value.lower() == "true" else (
                False if preflight_value.lower() == "false" else None
            )
            if os.environ.get("GITHUB_REF") != "refs/heads/main":
                raise GateError("Release workflow must run from refs/heads/main")
            assets = {} if args.phase == "create-tag" else make_asset_manifest(
                os.environ.get("RELEASE_ASSET_DIR", "assets")
            )
            evidence = run_release_phase(
                api, phase=args.phase, repo=repo, tag=tag, sha=sha,
                ruleset_id=ruleset_id, event=os.environ.get("EVENT", ""),
                assets=assets, run_id=run_id, run_attempt=run_attempt,
                nonce=os.environ.get("APPROVAL_NONCE", ""),
                draft_release_id=draft_id,
                title=title,
                notes=notes,
                prerelease=prerelease,
                accepted_commit_sha=os.environ.get("ACCEPTED_ASSERTION_COMMIT_SHA", ""),
                accepted_claim_sha256=os.environ.get("ACCEPTED_ASSERTION_CLAIM_SHA256", ""),
                issued_at=os.environ.get("APPROVAL_ISSUED_AT", ""),
                expires_at=os.environ.get("APPROVAL_EXPIRES_AT", ""),
                ruleset_updated_at=os.environ.get("APPROVAL_RULESET_UPDATED_AT", ""),
                preflight_release_absent=preflight_release_absent,
                preflight_tag_state=os.environ.get("PREFLIGHT_TAG_STATE") or None,
                draft_verification_path=os.environ.get("DRAFT_VERIFICATION_PATH", "draft-verification.json"),
                draft_verification_sha256=os.environ.get("DRAFT_VERIFICATION_SHA256", ""),
            )
            if args.phase == "stage-draft":
                draft_verification = evidence.get("draft_verification")
                if not isinstance(draft_verification, dict):
                    raise GateError("Draft staging returned no verified draft artifact")
                verification_path = pathlib.Path(
                    os.environ.get("DRAFT_VERIFICATION_PATH", "draft-verification.json")
                )
                if verification_path.is_symlink():
                    raise GateError("Draft verification output path must not be a symlink")
                verification_path.write_text(
                    json.dumps(draft_verification, sort_keys=True, separators=(",", ":")) + "\n",
                    encoding="utf-8",
                )
                evidence["draft_verification_sha256"] = hashlib.sha256(
                    verification_path.read_bytes()
                ).hexdigest()
            output = os.environ.get("GITHUB_OUTPUT")
            if output:
                with open(output, "a", encoding="utf-8") as stream:
                    for key in ("release_id", "asset_manifest_sha256", "draft_verification_sha256"):
                        if key in evidence:
                            stream.write(f"{key}={evidence[key]}\n")
            state = {"create-tag": "TAG VERIFIED", "stage-draft": "DRAFT STAGED",
                     "publish": "PUBLISHED"}[args.phase]
            _write_summary(evidence, state=state)
            print(json.dumps(evidence, sort_keys=True))
            return 0
        if not event:
            raise GateError("EVENT is required")
        assets = make_asset_manifest(os.environ.get("RELEASE_ASSET_DIR", "assets"))
        evidence = run_release_transaction(
            api, repo=repo, tag=tag, sha=sha, event=event,
            ruleset_id=ruleset_id, assets=assets, title=title, notes=notes,
            prerelease=prerelease,
        )
        _write_summary(evidence)
        print(json.dumps(evidence, sort_keys=True))
        return 0
    except Exception as error:
        if isinstance(error, GateError) and error.evidence:
            evidence = error.evidence
        _write_summary(evidence, str(error))
        print(f"release gate failed closed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
