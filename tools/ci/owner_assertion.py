#!/usr/bin/env python3
"""Validate expiring owner assertions for the two release approval gates."""
import argparse
import datetime
import hashlib
import json
import os
import pathlib
import re
import secrets
import subprocess
import sys
import tempfile
import time

from release_transaction import (
    GateError, GitHubApi, _get_protected_ruleset, _require_sha, make_asset_manifest,
    read_draft_verification, releases_for_tag, verify_tag_ref,
)

NONCE_RE = re.compile(r"[0-9a-f]{32}\Z")
SHA256_RE = re.compile(r"[0-9a-f]{64}\Z")


class OwnerAssertionError(GateError):
    """An owner approval is missing, stale, replayed, or unauthenticated."""


def _timestamp(value, label):
    if not isinstance(value, str):
        raise OwnerAssertionError(f"Owner assertion {label} is missing")
    try:
        result = datetime.datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError as error:
        raise OwnerAssertionError(f"Owner assertion {label} is malformed") from error
    if result.tzinfo is None:
        raise OwnerAssertionError(f"Owner assertion {label} must include a timezone")
    return result.astimezone(datetime.timezone.utc)


def validate_owner_assertion(assertion, expected, now=None, max_ttl=datetime.timedelta(minutes=10)):
    """Check the claims against GitHub-authenticated workflow context and freshness."""
    if not isinstance(assertion, dict):
        raise OwnerAssertionError("Owner assertion must be a JSON object")
    required = {
        "schema", "repository", "owner", "ruleset_id", "ruleset_updated_at",
        "run_id", "run_attempt", "build_sha", "tag", "stage", "no_bypass",
        "no_update", "no_delete", "issued_at", "expires_at", "nonce",
        "preflight_release_absent", "preflight_tag_state",
        "draft_release_id", "asset_manifest_sha256",
    }
    if set(assertion) != required:
        raise OwnerAssertionError("Owner assertion fields are incomplete or unexpected")
    if assertion.get("schema") != "gnome-calendar-release-owner/v2":
        raise OwnerAssertionError("Unsupported owner assertion schema")
    for field, expected_value in expected.items():
        if assertion.get(field) != expected_value:
            raise OwnerAssertionError(f"Owner assertion does not match {field}")
    if assertion.get("stage") not in {"pre-tag", "final-publish"}:
        raise OwnerAssertionError("Owner assertion stage is invalid")
    if any(assertion.get(field) is not True for field in ("no_bypass", "no_update", "no_delete")):
        raise OwnerAssertionError("Owner must explicitly assert no bypass, update, or delete")
    if not isinstance(assertion.get("run_id"), int) or isinstance(assertion.get("run_id"), bool) or assertion["run_id"] <= 0:
        raise OwnerAssertionError("Owner assertion run_id is invalid")
    if isinstance(assertion.get("run_attempt"), bool) or assertion.get("run_attempt") != 1:
        raise OwnerAssertionError("Release reruns are not accepted")
    if not isinstance(assertion.get("ruleset_id"), int) or isinstance(assertion.get("ruleset_id"), bool) or assertion["ruleset_id"] <= 0:
        raise OwnerAssertionError("Owner assertion ruleset_id is invalid")
    if not NONCE_RE.fullmatch(assertion.get("nonce", "")):
        raise OwnerAssertionError("Owner assertion nonce must be 128-bit lowercase hex")

    if assertion["stage"] == "pre-tag":
        if assertion.get("preflight_release_absent") is not True:
            raise OwnerAssertionError("Pre-tag assertion must confirm no existing release")
        if assertion.get("preflight_tag_state") not in {"absent", "matching"}:
            raise OwnerAssertionError("Pre-tag assertion has an invalid tag preflight state")
        if assertion.get("draft_release_id") is not None or assertion.get("asset_manifest_sha256") is not None:
            raise OwnerAssertionError("Pre-tag assertion cannot name a release draft")
    else:
        if assertion.get("preflight_release_absent") is not None or assertion.get("preflight_tag_state") is not None:
            raise OwnerAssertionError("Final assertion cannot redefine the pre-tag preflight")
        draft_id = assertion.get("draft_release_id")
        if not isinstance(draft_id, int) or isinstance(draft_id, bool) or draft_id <= 0:
            raise OwnerAssertionError("Final assertion must name the staged draft release ID")
        if not SHA256_RE.fullmatch(assertion.get("asset_manifest_sha256", "")):
            raise OwnerAssertionError("Final assertion must bind a full asset-manifest SHA-256")

    now = now or datetime.datetime.now(datetime.timezone.utc)
    if now.tzinfo is None:
        raise OwnerAssertionError("Verification time must be timezone-aware")
    now = now.astimezone(datetime.timezone.utc)
    issued_at = _timestamp(assertion.get("issued_at"), "issued_at")
    expires_at = _timestamp(assertion.get("expires_at"), "expires_at")
    if issued_at > now + datetime.timedelta(seconds=30):
        raise OwnerAssertionError("Owner assertion is dated in the future")
    if expires_at <= now or expires_at <= issued_at:
        raise OwnerAssertionError("Owner assertion has expired or has an invalid time window")
    if expires_at - issued_at > max_ttl or now - issued_at > max_ttl:
        raise OwnerAssertionError("Owner assertion exceeds the permitted freshness window")
    return assertion


def verify_ssh_signature(signature, payload, public_keys, principal):
    """Verify an SSH-signed Git payload against public keys registered to the owner."""
    if not isinstance(signature, str) or "BEGIN SSH SIGNATURE" not in signature:
        raise OwnerAssertionError("Owner assertion commit has no SSH signature")
    if not isinstance(payload, (str, bytes)):
        raise OwnerAssertionError("Owner assertion signed payload is missing")
    if isinstance(payload, str):
        payload = payload.encode("utf-8")
    if not isinstance(principal, str) or not principal or any(
        ch.isspace() or ord(ch) < 0x20 or ord(ch) == 0x7F for ch in principal
    ):
        raise OwnerAssertionError("Owner assertion signing principal is invalid")
    allowed_prefixes = (
        "ssh-rsa ",
        "ssh-ed25519 ",
        "ecdsa-sha2-",
        "sk-ssh-ed25519@openssh.com ",
        "sk-ecdsa-sha2-nistp256@openssh.com ",
    )
    keys = []
    for key in public_keys:
        if not isinstance(key, str):
            continue
        if any(ch in key for ch in ("\r", "\n", "\x00")):
            raise OwnerAssertionError("Owner SSH signing key contains invalid control characters")
        stripped = key.strip()
        if stripped.startswith(allowed_prefixes):
            keys.append(stripped)
    if not keys:
        raise OwnerAssertionError("No registered SSH signing key is available for the owner")
    with tempfile.TemporaryDirectory(prefix="calendar-owner-assertion-") as tmp:
        root = pathlib.Path(tmp)
        allowed = root / "allowed_signers"
        allowed.write_text("".join(f"{principal} {key}\n" for key in keys), encoding="utf-8")
        signature_file = root / "signature"
        signature_file.write_text(signature, encoding="utf-8")
        result = subprocess.run(
            ["ssh-keygen", "-Y", "verify", "-f", str(allowed), "-I", principal,
             "-n", "git", "-s", str(signature_file)],
            input=payload,
            capture_output=True,
        )
        if result.returncode != 0:
            raise OwnerAssertionError("Owner assertion SSH signature did not verify against a registered key")
    return True


def verify_owner_commit(commit, public_keys, expected, now=None):
    """Verify the owner's signed assertion commit and its exact run/stage claims."""
    if not isinstance(commit, dict) or not isinstance(commit.get("commit"), dict):
        raise OwnerAssertionError("Owner assertion commit response is malformed")
    owner = expected.get("owner")
    owner_email = expected.get("owner_email")
    author = commit.get("author")
    if not isinstance(author, dict) or author.get("login") != owner:
        raise OwnerAssertionError("Owner assertion commit is not authored by the repository owner")
    nested = commit["commit"]
    commit_author = nested.get("author")
    commit_committer = nested.get("committer")
    if (not isinstance(commit_author, dict) or commit_author.get("email") != owner_email
            or not isinstance(commit_committer, dict) or commit_committer.get("email") != owner_email):
        raise OwnerAssertionError("Owner assertion commit email does not match the owner")
    commit_sha = commit.get("sha")
    if not isinstance(commit_sha, str) or not re.fullmatch(r"[0-9a-f]{40}", commit_sha):
        raise OwnerAssertionError("Owner assertion commit SHA is malformed")
    parents = commit.get("parents")
    if (not isinstance(parents, list) or len(parents) != 1
            or not isinstance(parents[0], dict) or parents[0].get("sha") != expected.get("build_sha")):
        raise OwnerAssertionError("Owner assertion commit must be a single child of the build SHA")
    expected_tree = expected.get("build_tree_sha")
    tree = nested.get("tree")
    if expected_tree and (not isinstance(tree, dict) or tree.get("sha") != expected_tree):
        raise OwnerAssertionError("Owner assertion commit must not change the build tree")
    verification = nested.get("verification")
    if not isinstance(verification, dict) or verification.get("verified") is not True or verification.get("reason") != "valid":
        raise OwnerAssertionError("GitHub did not verify the owner assertion commit signature")
    payload = verification.get("payload")
    message = nested.get("message")
    if not isinstance(payload, str) or not isinstance(message, str):
        raise OwnerAssertionError("Owner assertion commit is missing its signed payload or message")
    try:
        signed_message = payload.split("\n\n", 1)[1].rstrip("\n")
    except IndexError as error:
        raise OwnerAssertionError("Owner assertion commit payload is malformed") from error
    if signed_message != message:
        raise OwnerAssertionError("Owner assertion message is not bound to the signed payload")
    try:
        assertion = json.loads(message)
    except json.JSONDecodeError as error:
        raise OwnerAssertionError("Owner assertion commit message is not JSON") from error
    verify_ssh_signature(verification.get("signature"), payload, public_keys, owner_email)
    assertion_context = {
        key: value for key, value in expected.items()
        if key not in {"owner_email", "build_tree_sha"}
    }
    return validate_owner_assertion(assertion, assertion_context, now)


def owner_assertion_ref(run_id, run_attempt, stage, nonce):
    if not isinstance(run_id, int) or isinstance(run_id, bool) or run_id <= 0:
        raise OwnerAssertionError("Owner approval run ID is invalid")
    if isinstance(run_attempt, bool) or run_attempt != 1:
        raise OwnerAssertionError("Release reruns are not accepted")
    if stage not in {"pre-tag", "final-publish"}:
        raise OwnerAssertionError("Owner approval stage is invalid")
    if not NONCE_RE.fullmatch(nonce or ""):
        raise OwnerAssertionError("Owner approval nonce is invalid")
    return f"release-approvals/{run_id}-{run_attempt}-{stage}-{nonce}"


def _read_owner_assertion_ref(api, *, owner, owner_email, run_id, run_attempt,
                              stage, nonce, expected, now=None):
    """Read the one challenge ref; return None only while that ref is absent."""
    name = owner_assertion_ref(run_id, run_attempt, stage, nonce)
    ref_name = f"refs/heads/{name}"
    ref = api.get_ref(f"heads/{name}")
    if ref is None:
        return None
    if not isinstance(ref, dict) or ref.get("ref") != ref_name:
        raise OwnerAssertionError(f"Owner assertion ref {ref_name} is malformed")
    obj = ref.get("object")
    if not isinstance(obj, dict) or obj.get("type") != "commit" or not re.fullmatch(r"[0-9a-f]{40}", obj.get("sha", "")):
        raise OwnerAssertionError("Owner assertion ref must point directly at a full commit SHA")
    commit = api.get_commit(obj["sha"])
    if not isinstance(commit, dict) or commit.get("sha") != obj["sha"]:
        raise OwnerAssertionError("Owner assertion commit response did not match the referenced SHA")
    signing_keys = api.get_owner_ssh_signing_keys(owner)
    claim = verify_owner_commit(commit, signing_keys, {**expected, "owner_email": owner_email}, now)
    claim_sha256 = hashlib.sha256(
        json.dumps(claim, sort_keys=True, separators=(",", ":")).encode("utf-8")
    ).hexdigest()
    return {"ref": ref_name, "commit_sha": obj["sha"], "claim": claim,
            "claim_sha256": claim_sha256}


def verify_owner_assertion_ref(api, *, owner, owner_email, run_id, run_attempt,
                               stage, nonce, expected, now=None):
    """Fetch and authenticate the one challenge ref without polling."""
    approval = _read_owner_assertion_ref(
        api, owner=owner, owner_email=owner_email, run_id=run_id,
        run_attempt=run_attempt, stage=stage, nonce=nonce, expected=expected, now=now,
    )
    if approval is None:
        ref_name = f"refs/heads/{owner_assertion_ref(run_id, run_attempt, stage, nonce)}"
        raise OwnerAssertionError(f"Owner assertion ref {ref_name} is absent")
    return approval


def wait_for_owner_assertion_ref(api, *, expires_at, poll_interval=15,
                                 now_fn=None, sleep_fn=None, **verify_args):
    """Wait at most until the signed claim expires; only an absent ref is retryable."""
    expires = _timestamp(expires_at, "expires_at")
    if not isinstance(poll_interval, (int, float)) or isinstance(poll_interval, bool) or poll_interval <= 0:
        raise OwnerAssertionError("Owner assertion poll interval must be positive")
    now_fn = now_fn or (lambda: datetime.datetime.now(datetime.timezone.utc))
    sleep_fn = sleep_fn or time.sleep
    while True:
        now = now_fn()
        if now.tzinfo is None:
            raise OwnerAssertionError("Polling clock must be timezone-aware")
        now = now.astimezone(datetime.timezone.utc)
        remaining = (expires - now).total_seconds()
        if remaining <= 0:
            raise OwnerAssertionError("Owner assertion wait expired before the exact ref appeared")
        approval = _read_owner_assertion_ref(api, now=now, **verify_args)
        if approval is not None:
            return approval
        sleep_fn(min(poll_interval, remaining))


def _workflow_context():
    repo = os.environ.get("GH_REPO", "")
    owner = os.environ.get("GITHUB_REPOSITORY_OWNER", "")
    stage = os.environ.get("STAGE", "")
    tag = os.environ.get("TAG", "")
    build_sha = os.environ.get("SHA", "")
    ruleset_id = os.environ.get("RELEASE_TAG_RULESET_ID", "")
    try:
        run_id = int(os.environ.get("GITHUB_RUN_ID", ""))
        run_attempt = int(os.environ.get("GITHUB_RUN_ATTEMPT", ""))
        ruleset_id = int(ruleset_id)
    except ValueError as error:
        raise OwnerAssertionError("Workflow run and ruleset IDs must be integers") from error
    if (not repo or not owner or not tag or not build_sha or stage not in {"pre-tag", "final-publish"}
            or ruleset_id <= 0):
        raise OwnerAssertionError("Repository, owner, tag, SHA, ruleset ID and valid stage are required")
    if repo != os.environ.get("GITHUB_REPOSITORY") or owner != repo.split("/", 1)[0]:
        raise OwnerAssertionError("Repository and owner do not match authenticated workflow context")
    _require_sha(build_sha, "build SHA")
    if (os.environ.get("GITHUB_EVENT_NAME") != "workflow_dispatch"
            or os.environ.get("GITHUB_REF") != "refs/heads/main"):
        raise OwnerAssertionError("Release approvals are supported only by workflow_dispatch from main")
    if run_attempt != 1:
        raise OwnerAssertionError("Release workflow reruns are rejected; start a new dispatch")
    return {
        "repo": repo, "owner": owner, "stage": stage, "tag": tag,
        "build_sha": build_sha, "ruleset_id": ruleset_id,
        "run_id": run_id, "run_attempt": run_attempt,
    }


def _preflight_tag(api, tag, build_sha):
    # The release list, not GET releases/tags/{tag}, which never shows drafts (#85).
    # These read-only jobs see a draft only if their token can; the create-tag phase
    # repeats the check with the write token before any write.
    existing = releases_for_tag(api, tag)
    if existing:
        raise OwnerAssertionError(
            f"A release already exists for this tag ({len(existing)}, drafts included)"
        )
    ref = api.get_tag_ref(tag)
    if ref is None:
        return "absent"
    verify_tag_ref(tag, build_sha, api.get_tag_ref, api.get_annotated_tag)
    return "matching"


def _challenge_summary(claim, ref, build_sha):
    lines = [
        f"## Owner assertion required: {claim['stage']}",
        "",
        "Save this exact JSON as `assertion.json`. Push an empty SSH-signed commit with the build SHA as its sole parent and the same tree to the printed branch.",
        "The read-only approval job is polling that branch. No write-capable job starts before it accepts the owner signature.",
        "",
        f"Branch: `refs/heads/{ref}`",
        "",
        "```json",
        json.dumps(claim, indent=2, sort_keys=True),
        "```",
        "",
        "Example using the owner’s configured SSH signing key:",
        "```sh",
        f'COMMIT=$(git -c user.name="Michael Tharpe" -c user.email="{claim["owner"]}@users.noreply.github.com" -c gpg.format=ssh commit-tree "{build_sha}^{{tree}}" -p "{build_sha}" -S -F assertion.json)',
        f'git push origin "$COMMIT:refs/heads/{ref}"',
        "```",
        "The workflow requires the owner’s GitHub-verified signature and local SSH signature verification against registered owner signing keys. The claim expires in ten minutes. If it expires or any context changes, start a new dispatch; reruns are rejected.",
    ]
    return "\n".join(lines) + "\n"


def _write_outputs(values):
    output = os.environ.get("GITHUB_OUTPUT")
    if not output:
        return
    with open(output, "a", encoding="utf-8") as stream:
        for key, value in values.items():
            stream.write(f"{key}={value}\n")


def _write_summary(rendered):
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as stream:
            stream.write(rendered)
    print(rendered)


def _prepare():
    """Emit an exact owner challenge; final stage trusts only the stager artifact."""
    context = _workflow_context()
    api = GitHubApi(context["repo"])
    ruleset = _get_protected_ruleset(
        api, context["repo"], context["ruleset_id"], context["tag"],
        defer_bypass_attestation=True,
    )
    now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
    expires = now + datetime.timedelta(minutes=10)
    draft_id = None
    asset_manifest_sha256 = None
    draft_verification_sha256 = None
    preflight_release_absent = None
    preflight_tag_state = None
    if context["stage"] == "pre-tag":
        preflight_tag_state = _preflight_tag(api, context["tag"], context["build_sha"])
        preflight_release_absent = True
    else:
        verification_path = pathlib.Path(os.environ.get("DRAFT_VERIFICATION_PATH", "draft-verification.json"))
        expected_file_sha = os.environ.get("DRAFT_VERIFICATION_SHA256", "")
        manifest = make_asset_manifest(os.environ.get("RELEASE_ASSET_DIR", "assets"))
        try:
            draft_id = int(os.environ.get("DRAFT_RELEASE_ID", ""))
        except ValueError as error:
            raise OwnerAssertionError("Final approval requires a draft release ID") from error
        verification = read_draft_verification(
            verification_path, expected_file_sha, repository=context["repo"],
            tag=context["tag"], expected_sha=context["build_sha"],
            release_id=draft_id, asset_manifest=manifest,
            ruleset_id=context["ruleset_id"], ruleset_updated_at=ruleset["updated_at"],
        )
        draft_verification_sha256 = expected_file_sha
        asset_manifest_sha256 = verification["asset_manifest_sha256"]

    nonce = secrets.token_hex(16)
    claim = {
        "schema": "gnome-calendar-release-owner/v2",
        "repository": context["repo"],
        "owner": context["owner"],
        "ruleset_id": context["ruleset_id"],
        "ruleset_updated_at": ruleset["updated_at"],
        "run_id": context["run_id"],
        "run_attempt": context["run_attempt"],
        "build_sha": context["build_sha"],
        "tag": context["tag"],
        "stage": context["stage"],
        "no_bypass": True,
        "no_update": True,
        "no_delete": True,
        "issued_at": now.isoformat().replace("+00:00", "Z"),
        "expires_at": expires.isoformat().replace("+00:00", "Z"),
        "nonce": nonce,
        "preflight_release_absent": preflight_release_absent,
        "preflight_tag_state": preflight_tag_state,
        "draft_release_id": draft_id,
        "asset_manifest_sha256": asset_manifest_sha256,
    }
    ref = owner_assertion_ref(context["run_id"], context["run_attempt"], context["stage"], nonce)
    _write_outputs({
        "nonce": nonce,
        "ruleset_updated_at": ruleset["updated_at"],
        "issued_at": claim["issued_at"],
        "expires_at": claim["expires_at"],
        "assertion_ref": ref,
        "preflight_release_absent": str(preflight_release_absent).lower(),
        "preflight_tag_state": preflight_tag_state or "",
        "draft_release_id": draft_id if draft_id is not None else "",
        "asset_manifest_sha256": asset_manifest_sha256 or "",
        "draft_verification_sha256": draft_verification_sha256 or "",
    })
    _write_summary(_challenge_summary(claim, ref, context["build_sha"]))


def _wait():
    """Poll the exact assertion ref for at most its ten-minute lifetime."""
    context = _workflow_context()
    api = GitHubApi(context["repo"])
    nonce = os.environ.get("APPROVAL_NONCE", "")
    issued_at = os.environ.get("APPROVAL_ISSUED_AT", "")
    expires_at = os.environ.get("APPROVAL_EXPIRES_AT", "")
    ruleset_updated_at = os.environ.get("APPROVAL_RULESET_UPDATED_AT", "")
    try:
        ruleset_id = int(context["ruleset_id"])
    except (TypeError, ValueError) as error:
        raise OwnerAssertionError("Ruleset ID is invalid") from error
    ruleset = _get_protected_ruleset(
        api, context["repo"], ruleset_id, context["tag"],
        defer_bypass_attestation=True,
    )
    if not ruleset_updated_at or ruleset["updated_at"] != ruleset_updated_at:
        raise OwnerAssertionError("Release-tag ruleset changed after the challenge")

    preflight_release_absent = None
    preflight_tag_state = None
    draft_release_id = None
    asset_manifest_sha256 = None
    if context["stage"] == "pre-tag":
        preflight_release_absent = os.environ.get("PREFLIGHT_RELEASE_ABSENT", "").lower() == "true"
        preflight_tag_state = os.environ.get("PREFLIGHT_TAG_STATE", "")
        if preflight_release_absent is not True or preflight_tag_state not in {"absent", "matching"}:
            raise OwnerAssertionError("Pre-tag challenge preflight outputs are invalid")
        current_state = _preflight_tag(api, context["tag"], context["build_sha"])
        if current_state != preflight_tag_state:
            raise OwnerAssertionError("Tag or release preflight changed after the challenge")
    else:
        try:
            draft_release_id = int(os.environ.get("DRAFT_RELEASE_ID", ""))
        except ValueError as error:
            raise OwnerAssertionError("Final challenge draft ID is invalid") from error
        asset_manifest_sha256 = os.environ.get("ASSET_MANIFEST_SHA256", "")
        if not SHA256_RE.fullmatch(asset_manifest_sha256):
            raise OwnerAssertionError("Final challenge asset manifest digest is invalid")

    build = api.get_commit(context["build_sha"])
    build_commit = build.get("commit") if isinstance(build, dict) else None
    build_tree_obj = build_commit.get("tree") if isinstance(build_commit, dict) else None
    build_tree = build_tree_obj.get("sha") if isinstance(build_tree_obj, dict) else None
    if not isinstance(build_tree, str) or not re.fullmatch(r"[0-9a-f]{40}", build_tree):
        raise OwnerAssertionError("Build commit has no full tree SHA to bind the owner assertion")
    expected = {
        "repository": context["repo"],
        "owner": context["owner"],
        "ruleset_id": ruleset_id,
        "ruleset_updated_at": ruleset_updated_at,
        "run_id": context["run_id"],
        "run_attempt": context["run_attempt"],
        "nonce": nonce,
        "build_sha": context["build_sha"],
        "build_tree_sha": build_tree,
        "tag": context["tag"],
        "stage": context["stage"],
        "issued_at": issued_at,
        "expires_at": expires_at,
        "preflight_release_absent": preflight_release_absent,
        "preflight_tag_state": preflight_tag_state,
        "draft_release_id": draft_release_id,
        "asset_manifest_sha256": asset_manifest_sha256,
    }
    approval = wait_for_owner_assertion_ref(
        api, expires_at=expires_at,
        owner=context["owner"], owner_email=f"{context['owner']}@users.noreply.github.com",
        run_id=context["run_id"], run_attempt=context["run_attempt"],
        stage=context["stage"], nonce=nonce, expected=expected,
    )
    _write_outputs({
        "accepted_commit_sha": approval["commit_sha"],
        "claim_sha256": approval["claim_sha256"],
    })
    _write_summary(
        f"## Owner assertion accepted: {context['stage']}\n\n"
        f"Commit: `{approval['commit_sha']}`\n\n"
        f"Claim SHA-256: `{approval['claim_sha256']}`\n\n"
        "The downstream writer must re-fetch this exact ref and verify both values before its write.\n"
    )


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", choices=("prepare", "wait"), required=True)
    args = parser.parse_args(argv)
    try:
        if args.phase == "prepare":
            _prepare()
        else:
            _wait()
        return 0
    except Exception as error:
        print(f"owner approval {args.phase} failed closed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
