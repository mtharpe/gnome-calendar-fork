#!/usr/bin/env python3
"""Fixture tests for the strict tag and draft-release transaction.

Run by the Tests workflow before any build or release work:
    python3 -I tools/ci/test-release-transaction.py
"""
import hashlib
import io
import json
import os
import pathlib
import subprocess
import sys
import tarfile
import tempfile
import unittest
import yaml
from datetime import datetime, timedelta, timezone
from contextlib import redirect_stdout
from unittest.mock import patch

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import owner_assertion  # noqa: E402
from release_transaction import (  # noqa: E402
    ApiError,
    GateError,
    ensure_tag_ref,
    main,
    make_asset_manifest,
    run_release_transaction,
    verify_release_record,
    verify_tag_protection,
    verify_tag_ref,
)
from owner_assertion import (  # noqa: E402
    OwnerAssertionError,
    owner_assertion_ref,
    validate_owner_assertion,
    verify_owner_commit,
    verify_owner_assertion_ref,
    verify_ssh_signature,
)


def sha(char):
    return char * 40


def obj(kind, digest):
    return {"type": kind, "sha": digest}


def ref(kind, digest):
    return {"ref": "refs/tags/v0.2.0", "object": obj(kind, digest)}


def protected_ruleset(**changes):
    value = {
        "id": 42,
        "name": "Release tags",
        "source_type": "Repository",
        "source": "mtharpe/gnome-calendar-fork",
        "target": "tag",
        "enforcement": "active",
        "updated_at": "2026-12-02T03:00:00Z",
        "bypass_actors": [],
        "conditions": {"ref_name": {"include": ["refs/tags/v*"], "exclude": []}},
        "rules": [{"type": "update"}, {"type": "deletion"}],
    }
    value.update(changes)
    return value


class StrictTagRefTests(unittest.TestCase):
    def test_accepts_exact_lightweight_tag(self):
        expected = sha("a")
        self.assertEqual(
            verify_tag_ref("v0.2.0", expected, lambda _tag: ref("commit", expected), lambda _sha: None),
            expected,
        )

    def test_peels_annotated_and_nested_tags(self):
        expected, first, second = sha("a"), sha("b"), sha("c")
        objects = {
            first: {"object": obj("tag", second)},
            second: {"object": obj("commit", expected)},
        }
        actual = verify_tag_ref(
            "v0.2.0", expected, lambda _tag: ref("tag", first), objects.__getitem__
        )
        self.assertEqual(actual, expected)

    def test_rejects_absent_tag(self):
        with self.assertRaises(GateError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: None, lambda _sha: None)

    def test_rejects_mismatched_commit(self):
        with self.assertRaises(GateError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: ref("commit", sha("b")), lambda _sha: None)

    def test_rejects_short_or_malformed_sha(self):
        for response in ({"object": {"type": "commit", "sha": "abc123"}}, {"object": {"type": "commit"}}):
            with self.subTest(response=response), self.assertRaises(GateError):
                verify_tag_ref("v0.2.0", sha("a"), lambda _tag: response, lambda _sha: None)

    def test_rejects_wrong_ref_name(self):
        response = {"ref": "refs/tags/v0.2.1", "object": obj("commit", sha("a"))}
        with self.assertRaises(GateError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: response, lambda _sha: None)

    def test_rejects_noncommit_target(self):
        with self.assertRaises(GateError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: ref("tree", sha("a")), lambda _sha: None)

    def test_rejects_cycle(self):
        cycle = sha("b")
        with self.assertRaises(GateError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: ref("tag", cycle), lambda _sha: {"object": obj("tag", cycle)})

    def test_rejects_depth_overflow(self):
        tags = {sha(ch): {"object": obj("tag", sha(chr(ord(ch) + 1)))} for ch in "bcdefg"}
        tags[sha("h")] = {"object": obj("commit", sha("a"))}
        with self.assertRaises(GateError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: ref("tag", sha("b")), tags.__getitem__, max_depth=5)

    def test_api_errors_are_not_treated_as_absence(self):
        def fail(_tag):
            raise ApiError("rate limited")

        with self.assertRaises(ApiError):
            verify_tag_ref("v0.2.0", sha("a"), fail, lambda _sha: None)

    def test_annotated_tag_api_error_fails_closed(self):
        def fail(_sha):
            raise ApiError("network failure")

        with self.assertRaises(ApiError):
            verify_tag_ref("v0.2.0", sha("a"), lambda _tag: ref("tag", sha("b")), fail)


class TagCreationAndProtectionTests(unittest.TestCase):
    def test_preserves_an_existing_matching_tag_without_post(self):
        expected = sha("a")
        calls = []
        state = ref("commit", expected)
        result = ensure_tag_ref(
            "v0.2.0", expected, "workflow_dispatch", lambda _tag: state,
            lambda _sha: None, lambda *_args: calls.append("POST"),
        )
        self.assertEqual(result, "preserved")
        self.assertEqual(calls, [])

    def test_dispatch_creates_an_absent_tag_once_then_reads_it_back(self):
        expected = sha("a")
        state = {"value": None}
        posts = []

        def create(tag_name, commit_sha):
            posts.append((tag_name, commit_sha))
            state["value"] = ref("commit", commit_sha)
            return state["value"]

        result = ensure_tag_ref(
            "v0.2.0", expected, "workflow_dispatch", lambda _tag: state["value"],
            lambda _sha: None, create,
        )
        self.assertEqual(result, "created")
        self.assertEqual(posts, [("v0.2.0", expected)])

    def test_tag_push_never_recreates_a_missing_ref(self):
        posts = []
        with self.assertRaises(GateError):
            ensure_tag_ref(
                "v0.2.0", sha("a"), "push", lambda _tag: None,
                lambda _sha: None, lambda *_args: posts.append("POST"),
            )
        self.assertEqual(posts, [])

    def test_create_conflict_fails_without_retry(self):
        posts = []

        def conflict(*_args):
            posts.append("POST")
            raise ApiError("HTTP 422 create conflict")

        with self.assertRaises(ApiError):
            ensure_tag_ref(
                "v0.2.0", sha("a"), "workflow_dispatch", lambda _tag: None,
                lambda _sha: None, conflict,
            )
        self.assertEqual(posts, ["POST"])

    def test_rejects_a_created_ref_that_does_not_resolve_to_build_sha(self):
        with self.assertRaises(GateError):
            ensure_tag_ref(
                "v0.2.0", sha("a"), "workflow_dispatch",
                lambda _tag: ref("commit", sha("b")), lambda _sha: None,
                lambda *_args: ref("commit", sha("b")),
            )

    def test_rejects_create_response_for_another_ref_or_sha(self):
        for response in (
            {"ref": "refs/tags/v0.2.1", "object": obj("commit", sha("a"))},
            {"ref": "refs/tags/v0.2.0", "object": obj("commit", sha("b"))},
        ):
            state = {"value": None}
            with self.subTest(response=response), self.assertRaises(GateError):
                ensure_tag_ref(
                    "v0.2.0", sha("a"), "workflow_dispatch", lambda _tag: state["value"],
                    lambda _sha: None, lambda *_args: response,
                )

    def test_requires_active_scoped_ruleset_with_no_bypass(self):
        verified = verify_tag_protection(
            protected_ruleset(), 42, "mtharpe/gnome-calendar-fork", "v0.2.0"
        )
        self.assertEqual(verified["id"], 42)

    def test_hidden_bypass_requires_authenticated_owner_attestation(self):
        hidden = protected_ruleset()
        del hidden["bypass_actors"]
        with self.assertRaises(GateError):
            verify_tag_protection(hidden, 42, "mtharpe/gnome-calendar-fork", "v0.2.0")
        verified = verify_tag_protection(
            hidden, 42, "mtharpe/gnome-calendar-fork", "v0.2.0",
            owner_attested_no_bypass=True,
        )
        self.assertEqual(verified["bypass_evidence"], "owner-attested")
        challenge = verify_tag_protection(
            hidden, 42, "mtharpe/gnome-calendar-fork", "v0.2.0",
            defer_bypass_attestation=True,
        )
        self.assertEqual(challenge["bypass_evidence"], "awaiting-owner-attestation")

    def test_ruleset_must_match_tag_have_update_delete_and_no_bypass(self):
        bad = [
            protected_ruleset(enforcement="evaluate"),
            protected_ruleset(target="branch"),
            protected_ruleset(bypass_actors=[{"actor_type": "RepositoryRole", "actor_id": 5}]),
            protected_ruleset(rules=[{"type": "update"}]),
            protected_ruleset(rules=[{"type": "update"}, {"type": "deletion"}, {"type": "creation"}]),
            protected_ruleset(conditions={"ref_name": {"include": ["refs/tags/rc*"], "exclude": []}}),
            protected_ruleset(conditions={"ref_name": {"include": ["refs/tags/v*"], "exclude": ["refs/tags/v0.2.*"]}}),
        ]
        for ruleset in bad:
            with self.subTest(ruleset=ruleset), self.assertRaises(GateError):
                verify_tag_protection(ruleset, 42, "mtharpe/gnome-calendar-fork", "v0.2.0")

    def test_ruleset_id_and_repository_must_match(self):
        with self.assertRaises(GateError):
            verify_tag_protection(protected_ruleset(), 7, "mtharpe/gnome-calendar-fork", "v0.2.0")
        with self.assertRaises(GateError):
            verify_tag_protection(protected_ruleset(), 42, "other/project", "v0.2.0")


class DraftReleaseTests(unittest.TestCase):
    APP_IDS = {"development": "io.github.mtharpe.gnome_calendar.Devel", "public": "io.github.mtharpe.gnome_calendar"}

    @staticmethod
    def flatpak_bytes(app_id):
        # Shaped like a bundle superblock: the ref is a NUL-terminated string.
        return b"\x00GVariant-ish header\x00app/" + app_id.encode() + b"/x86_64/master\x00compressed payload"

    @staticmethod
    def write_bundle(path, app_id, flatpak):
        with tarfile.open(path, "w:xz") as archive:
            for name, data in (("bundle.json", json.dumps({"schema_version": 1, "app_id": app_id}).encode()),
                               ("gnome-calendar.flatpak", flatpak)):
                info = tarfile.TarInfo(f"gnome-calendar-custom/{name}")
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))

    @classmethod
    def write_checksums(cls, root):
        for profile in cls.APP_IDS:
            names = [f"calendar-{profile}.flatpak", f"gnome-calendar-custom-{profile}.tar.xz"]
            lines = [f"{hashlib.sha256((root / name).read_bytes()).hexdigest()}  {name}" for name in names]
            (root / f"SHA256SUMS-{profile}.txt").write_text("\n".join(lines) + "\n")

    @classmethod
    def make_assets(cls, root, flatpak_ids=None, bundle_ids=None):
        for profile, app_id in cls.APP_IDS.items():
            flatpak = cls.flatpak_bytes((flatpak_ids or {}).get(profile, app_id))
            (root / f"calendar-{profile}.flatpak").write_bytes(flatpak)
            cls.write_bundle(root / f"gnome-calendar-custom-{profile}.tar.xz",
                             (bundle_ids or {}).get(profile, app_id), flatpak)
        cls.write_checksums(root)

    def test_bundles_must_carry_their_profile_app_id_by_content(self):
        cases = [
            # The private drop-in built under the public name.
            {"flatpak_ids": {"public": "org.gnome.Calendar"}, "bundle_ids": {"public": "org.gnome.Calendar"}},
            # Assets swapped between profiles, consistently renamed and re-summed.
            {"flatpak_ids": {"public": "io.github.mtharpe.gnome_calendar.Devel"},
             "bundle_ids": {"public": "io.github.mtharpe.gnome_calendar.Devel"}},
            # The tarball's manifest disagrees with its Flatpak.
            {"bundle_ids": {"development": "io.github.mtharpe.gnome_calendar"}},
        ]
        for case in cases:
            with self.subTest(case=case), tempfile.TemporaryDirectory() as tmp:
                root = pathlib.Path(tmp)
                self.make_assets(root, **case)
                with self.assertRaises(GateError):
                    make_asset_manifest(root)

    def test_bundle_must_contain_its_standalone_flatpak(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self.make_assets(root)
            other = self.flatpak_bytes(self.APP_IDS["public"]) + b" rebuilt"
            self.write_bundle(root / "gnome-calendar-custom-public.tar.xz", self.APP_IDS["public"], other)
            self.write_checksums(root)
            with self.assertRaises(GateError):
                make_asset_manifest(root)

    def test_unreadable_bundle_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self.make_assets(root)
            (root / "gnome-calendar-custom-development.tar.xz").write_bytes(b"not an archive")
            self.write_checksums(root)
            with self.assertRaises(GateError):
                make_asset_manifest(root)

    def test_local_asset_manifest_checks_all_profiles_and_manifests(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self.make_assets(root)
            manifest = make_asset_manifest(root)
            self.assertEqual(len(manifest), 6)
            (root / "calendar-public.flatpak").write_bytes(b"tampered")
            with self.assertRaises(GateError):
                make_asset_manifest(root)

    def test_draft_release_must_bind_id_tag_sha_assets_and_digests(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self.make_assets(root)
            manifest = make_asset_manifest(root)
            record = {
                "id": 77, "tag_name": "v0.2.0", "target_commitish": sha("a"), "draft": True,
                "assets": [
                    {"name": name, "state": "uploaded", "digest": "sha256:" + item["sha256"], "size": item["size"]}
                    for name, item in manifest.items()
                ],
            }
            self.assertTrue(verify_release_record(record, 77, "v0.2.0", sha("a"), manifest, draft=True))
            record["assets"][0]["digest"] = "sha256:" + sha("f")[:64]
            with self.assertRaises(GateError):
                verify_release_record(record, 77, "v0.2.0", sha("a"), manifest, draft=True)
            record["assets"][0]["digest"] = "sha256:" + manifest[record["assets"][0]["name"]]["sha256"]
            record["target_commitish"] = sha("b")
            with self.assertRaises(GateError):
                verify_release_record(record, 77, "v0.2.0", sha("a"), manifest, draft=True)

    def test_end_to_end_mock_publishes_only_after_draft_checks(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self.make_assets(root)
            manifest = make_asset_manifest(root)
            api = FakeGitHub(manifest)
            evidence = run_release_transaction(
                api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"),
                event="workflow_dispatch", ruleset_id=42, assets=manifest,
            )
            self.assertEqual(evidence["release_id"], 77)
            self.assertEqual(evidence["tag_sha"], sha("a"))
            self.assertTrue(evidence["published"])
            self.assertEqual(api.publish_ids, [77])
            publish_index = api.calls.index("publish:77")
            last_pre_publish_tag_read = max(i for i, call in enumerate(api.calls) if call == "get-tag" and i < publish_index)
            self.assertLess(last_pre_publish_tag_read, publish_index)
            self.assertEqual(api.create_refs, [("v0.2.0", sha("a"))])

    def test_existing_matching_tag_is_preserved_and_release_id_is_published(self):
        api = FakeGitHub(make_dummy_manifest())
        api.tag_ref = ref("commit", sha("a"))
        run_release_transaction(
            api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"),
            event="push", ruleset_id=42, assets=make_dummy_manifest(),
        )
        self.assertEqual(api.create_refs, [])
        self.assertEqual(api.publish_ids, [77])

    def test_missing_protection_or_existing_release_stops_before_tag_create(self):
        api = FakeGitHub(make_dummy_manifest())
        api.ruleset = None
        with self.assertRaises(GateError):
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(api.create_refs, [])

        api = FakeGitHub(make_dummy_manifest())
        api.release_exists = True
        with self.assertRaises(GateError):
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(api.create_refs, [])

    def test_bad_draft_assets_stop_before_publish_and_are_not_deleted(self):
        api = FakeGitHub(make_dummy_manifest())
        api.bad_draft_digest = True
        with self.assertRaises(GateError):
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(api.publish_ids, [])
        self.assertEqual(api.deleted_releases, [])

    def test_draft_is_rechecked_by_id_immediately_before_publish(self):
        api = FakeGitHub(make_dummy_manifest())
        api.mutate_draft_on_read = 2
        with self.assertRaises(GateError):
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(api.publish_ids, [])

    def test_tag_moved_after_draft_verification_stops_before_publish(self):
        api = FakeGitHub(make_dummy_manifest())
        api.mutate_tag_on_read = 4
        with self.assertRaises(GateError):
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(api.publish_ids, [])
        self.assertEqual(api.deleted_releases, [])


    def test_uncertain_publish_is_reconciled_by_id_without_retry(self):
        api = FakeGitHub(make_dummy_manifest())
        api.publish_uncertain_after_success = True
        evidence = run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertTrue(evidence["published"])
        self.assertEqual(api.publish_ids, [77])
        self.assertIn("reconciled_by_id", evidence)

    def test_uncertain_publish_still_draft_fails_without_retry_or_delete(self):
        api = FakeGitHub(make_dummy_manifest())
        api.publish_uncertain_before_success = True
        with self.assertRaises(GateError):
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(api.publish_ids, [77])
        self.assertEqual(api.deleted_releases, [])

    def test_uncertain_draft_creation_is_reconciled_by_id_but_not_published(self):
        api = FakeGitHub(make_dummy_manifest())
        api.draft_create_uncertain = True
        with self.assertRaises(GateError) as error:
            run_release_transaction(api, repo="mtharpe/gnome-calendar-fork", tag="v0.2.0", sha=sha("a"), event="workflow_dispatch", ruleset_id=42, assets=make_dummy_manifest())
        self.assertEqual(error.exception.evidence["release_id"], 77)
        self.assertEqual(error.exception.evidence["create_reconciled_by_id"]["draft"], True)
        self.assertEqual(api.publish_ids, [])
        self.assertEqual(api.deleted_releases, [])


class ProtectionSummaryTests(unittest.TestCase):
    def test_protection_only_success_does_not_claim_release_published(self):
        with tempfile.TemporaryDirectory() as tmp:
            summary = pathlib.Path(tmp) / "step-summary.md"
            env = {
                "GH_REPO": "mtharpe/gnome-calendar-fork",
                "TAG": "v0.2.0",
                "RELEASE_TAG_RULESET_ID": "42",
                "GITHUB_STEP_SUMMARY": str(summary),
            }
            with patch.dict(os.environ, env), patch("release_transaction.GitHubApi", return_value=FakeGitHub({})), redirect_stdout(io.StringIO()):
                result = main(["--check-protection-only"])
            text = summary.read_text()
            self.assertEqual(result, 0)
            self.assertIn("PROTECTION VERIFIED", text)
            self.assertNotIn("PUBLISHED", text)


class WorkflowPolicyTests(unittest.TestCase):
    def test_release_is_main_dispatch_only_with_two_approval_gates(self):
        workflow = (HERE.parents[1] / ".github/workflows/release.yml").read_text()
        parsed = yaml.safe_load(workflow)
        triggers = parsed.get("on", parsed.get(True))
        self.assertIsInstance(triggers, dict)
        self.assertIn("workflow_dispatch", triggers)
        self.assertNotIn("push", triggers)
        self.assertIn('"$REF" == refs/heads/main', workflow)
        self.assertIn('"$ATTEMPT" == 1', workflow)
        write_jobs = [name for name, job in parsed["jobs"].items()
                      if job.get("permissions", {}).get("contents") == "write"]
        self.assertEqual(write_jobs, ["create-tag-and-stage-draft", "publish"])
        self.assertTrue(all("environment" not in job for job in parsed["jobs"].values()))

    def test_owner_poll_jobs_are_read_only_and_writers_reject_reruns(self):
        parsed = yaml.safe_load(
            (HERE.parents[1] / ".github/workflows/release.yml").read_text()
        )
        jobs = parsed["jobs"]
        for name in ("pre-tag-approval-wait", "final-publish-approval-wait"):
            with self.subTest(job=name):
                self.assertEqual(jobs[name]["permissions"]["contents"], "read")
                self.assertEqual(jobs[name]["timeout-minutes"], 12)
        for name in ("create-tag-and-stage-draft", "publish"):
            with self.subTest(job=name):
                self.assertEqual(jobs[name]["permissions"]["contents"], "write")
                self.assertNotIn("environment", jobs[name])
                self.assertIn("github.run_attempt == 1", jobs[name]["if"])
        self.assertIn("pre-tag-approval-wait", jobs["create-tag-and-stage-draft"]["needs"])
        self.assertIn("final-publish-approval-wait", jobs["publish"]["needs"])
        self.assertIn("draft-verification", (HERE.parents[1] / ".github/workflows/release.yml").read_text())
        self.assertIn("accepted_commit_sha", jobs["pre-tag-approval-wait"]["outputs"])
        self.assertIn("claim_sha256", jobs["pre-tag-approval-wait"]["outputs"])


class OwnerAssertionTests(unittest.TestCase):
    def test_assertion_ref_is_bound_to_first_attempt_stage_and_nonce(self):
        self.assertEqual(
            owner_assertion_ref(123, 1, "pre-tag", "a" * 32),
            "release-approvals/123-1-pre-tag-" + "a" * 32,
        )
        with self.assertRaises(OwnerAssertionError):
            owner_assertion_ref(123, 2, "pre-tag", "a" * 32)
        with self.assertRaises(OwnerAssertionError):
            owner_assertion_ref(123, 1, "pre-tag", "reused")

    def test_read_only_poll_waits_for_404_then_hands_off_accepted_commit_and_claim(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        clock = [now]
        sleeps = []
        accepted = {
            "ref": "refs/heads/release-approvals/123-1-pre-tag-" + "a" * 32,
            "commit_sha": sha("d"),
            "claim": self.assertion(now),
            "claim_sha256": "e" * 64,
        }

        def fake_sleep(seconds):
            sleeps.append(seconds)
            clock[0] += timedelta(seconds=seconds)

        with patch.object(owner_assertion, "_read_owner_assertion_ref", side_effect=[None, accepted]) as read:
            result = owner_assertion.wait_for_owner_assertion_ref(
                object(), expires_at=(now + timedelta(seconds=30)).isoformat().replace("+00:00", "Z"), poll_interval=15,
                now_fn=lambda: clock[0], sleep_fn=fake_sleep,
            )
        self.assertEqual(result["commit_sha"], sha("d"))
        self.assertEqual(result["claim_sha256"], "e" * 64)
        self.assertEqual(sleeps, [15])
        self.assertEqual(read.call_count, 2)

    def test_read_only_poll_fails_closed_on_non_404_api_error(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        sleeps = []
        with patch.object(owner_assertion, "_read_owner_assertion_ref", side_effect=ApiError("HTTP 403")) as read:
            with self.assertRaises(ApiError):
                owner_assertion.wait_for_owner_assertion_ref(
                    object(), expires_at=(now + timedelta(minutes=10)).isoformat().replace("+00:00", "Z"),
                    now_fn=lambda: now, sleep_fn=sleeps.append,
                )
        self.assertEqual(read.call_count, 1)
        self.assertEqual(sleeps, [])

    def test_read_only_poll_expires_without_approval(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        clock = [now]
        sleeps = []

        def fake_sleep(seconds):
            sleeps.append(seconds)
            clock[0] += timedelta(seconds=seconds)

        with patch.object(owner_assertion, "_read_owner_assertion_ref", return_value=None) as read:
            with self.assertRaises(OwnerAssertionError):
                owner_assertion.wait_for_owner_assertion_ref(
                    object(), expires_at=(now + timedelta(seconds=10)).isoformat().replace("+00:00", "Z"), poll_interval=15,
                    now_fn=lambda: clock[0], sleep_fn=fake_sleep,
                )
        self.assertEqual(read.call_count, 1)
        self.assertEqual(sleeps, [10])

    def assertion(self, now, **changes):
        value = {
            "schema": "gnome-calendar-release-owner/v2",
            "repository": "mtharpe/gnome-calendar-fork",
            "owner": "mtharpe",
            "ruleset_id": 42,
            "ruleset_updated_at": "2026-12-02T03:00:00Z",
            "run_id": 123456,
            "run_attempt": 1,
            "build_sha": sha("a"),
            "tag": "v0.2.0",
            "stage": "pre-tag",
            "no_bypass": True,
            "no_update": True,
            "no_delete": True,
            "issued_at": (now - timedelta(minutes=1)).isoformat().replace("+00:00", "Z"),
            "expires_at": (now + timedelta(minutes=5)).isoformat().replace("+00:00", "Z"),
            "nonce": "a" * 32,
            "preflight_release_absent": True,
            "preflight_tag_state": "absent",
            "draft_release_id": None,
            "asset_manifest_sha256": None,
        }
        value.update(changes)
        if value["stage"] == "final-publish":
            if "preflight_release_absent" not in changes:
                value["preflight_release_absent"] = None
            if "preflight_tag_state" not in changes:
                value["preflight_tag_state"] = None
        return value

    def expected(self, stage="pre-tag"):
        return {
            "repository": "mtharpe/gnome-calendar-fork",
            "owner": "mtharpe",
            "ruleset_id": 42,
            "ruleset_updated_at": "2026-12-02T03:00:00Z",
            "run_id": 123456,
            "run_attempt": 1,
            "nonce": "a" * 32,
            "preflight_release_absent": True if stage == "pre-tag" else None,
            "preflight_tag_state": "absent" if stage == "pre-tag" else None,
            "build_sha": sha("a"),
            "tag": "v0.2.0",
            "stage": stage,
            "draft_release_id": None if stage == "pre-tag" else 77,
            "asset_manifest_sha256": None if stage == "pre-tag" else "b" * 64,
        }

    def test_accepts_fresh_context_bound_owner_assertion(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        assertion = self.assertion(now)
        self.assertEqual(validate_owner_assertion(assertion, self.expected(), now), assertion)

    def test_rejects_missing_confirmation_mismatch_expiry_and_replay(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        invalid = [
            self.assertion(now, no_bypass=False),
            self.assertion(now, no_update=False),
            self.assertion(now, no_delete=False),
            self.assertion(now, run_id=123457),
            self.assertion(now, run_attempt=2),
            self.assertion(now, stage="final-publish"),
            self.assertion(now, repository="other/repo"),
            self.assertion(now, expires_at=(now - timedelta(seconds=1)).isoformat()),
            self.assertion(now, expires_at=(now + timedelta(hours=1)).isoformat()),
            self.assertion(now, issued_at=(now + timedelta(minutes=1)).isoformat()),
            self.assertion(now, nonce="short"),
            self.assertion(now, nonce="b" * 32),
            self.assertion(now, preflight_release_absent=False),
            self.assertion(now, preflight_tag_state="mismatched"),
        ]
        for assertion in invalid:
            with self.subTest(assertion=assertion), self.assertRaises(OwnerAssertionError):
                validate_owner_assertion(assertion, self.expected(), now)

    def test_final_assertion_binds_draft_and_asset_manifest(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        assertion = self.assertion(
            now, stage="final-publish", draft_release_id=77, asset_manifest_sha256="b" * 64
        )
        self.assertEqual(validate_owner_assertion(assertion, self.expected("final-publish"), now), assertion)
        with self.assertRaises(OwnerAssertionError):
            validate_owner_assertion(
                {**assertion, "draft_release_id": 78}, self.expected("final-publish"), now
            )

    def test_ssh_signature_verifies_only_against_allowed_owner_key(self):
        with tempfile.TemporaryDirectory() as tmp:
            key = pathlib.Path(tmp) / "owner"
            payload = pathlib.Path(tmp) / "payload"
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)], check=True)
            payload.write_text("release assertion fixture\n")
            subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(key), "-n", "git", str(payload)], check=True, capture_output=True)
            signature = pathlib.Path(str(payload) + ".sig").read_text()
            public_key = pathlib.Path(str(key) + ".pub").read_text().strip()
            self.assertTrue(verify_ssh_signature(signature, payload.read_bytes(), [public_key], "mtharpe@users.noreply.github.com"))
            unrelated = pathlib.Path(tmp) / "other"
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(unrelated)], check=True)
            with self.assertRaises(OwnerAssertionError):
                verify_ssh_signature(signature, payload.read_bytes(), [pathlib.Path(str(unrelated) + ".pub").read_text().strip()], "mtharpe@users.noreply.github.com")

    def test_owner_commit_authenticates_claim_and_exact_build_parent_and_tree(self):
        now = datetime(2026, 12, 2, 3, 30, tzinfo=timezone.utc)
        claim = self.assertion(now)
        message = json.dumps(claim, sort_keys=True, separators=(",", ":"))
        email = "mtharpe@users.noreply.github.com"
        payload_text = (
            f"tree {sha('c')}\nparent {sha('a')}\n"
            f"author Michael Tharpe <{email}> 0 +0000\n"
            f"committer Michael Tharpe <{email}> 0 +0000\n\n{message}\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            key = pathlib.Path(tmp) / "owner"
            payload = pathlib.Path(tmp) / "payload"
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)], check=True)
            payload.write_text(payload_text)
            subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(key), "-n", "git", str(payload)], check=True, capture_output=True)
            signature = pathlib.Path(str(payload) + ".sig").read_text()
            public_key = pathlib.Path(str(key) + ".pub").read_text().strip()
            expected = {**self.expected(), "build_tree_sha": sha("c"), "owner_email": email}
            commit = {
                "sha": sha("d"),
                "author": {"login": "mtharpe"},
                "parents": [{"sha": sha("a")}],
                "commit": {
                    "author": {"email": email}, "committer": {"email": email},
                    "tree": {"sha": sha("c")}, "message": message,
                    "verification": {"verified": True, "reason": "valid",
                                     "payload": payload_text, "signature": signature},
                },
            }
            accepted = verify_owner_commit(commit, [public_key], expected, now)
            self.assertEqual(accepted, claim)
            class FakeApprovalApi:
                def get_ref(self, ref_name):
                    return {"ref": f"refs/{ref_name}", "object": {"type": "commit", "sha": sha("d")}}

                def get_commit(self, _commit_sha):
                    return commit

                def get_owner_ssh_signing_keys(self, _owner):
                    return [public_key]

            approval = verify_owner_assertion_ref(
                FakeApprovalApi(), owner="mtharpe", owner_email=email,
                run_id=123456, run_attempt=1, stage="pre-tag", nonce="a" * 32,
                expected={**self.expected(), "nonce": "a" * 32, "build_tree_sha": sha("c")}, now=now,
            )
            self.assertEqual(approval["ref"], "refs/heads/release-approvals/123456-1-pre-tag-" + "a" * 32)
            commit["parents"] = [{"sha": sha("b")}]
            with self.assertRaises(OwnerAssertionError):
                verify_owner_assertion_ref(
                    FakeApprovalApi(), owner="mtharpe", owner_email=email,
                    run_id=123456, run_attempt=1, stage="pre-tag", nonce="a" * 32,
                    expected={**self.expected(), "nonce": "a" * 32, "build_tree_sha": sha("c")}, now=now,
                )


def make_dummy_manifest():
    return {f"asset-{i}": {"sha256": f"{i:064x}", "size": i + 1} for i in range(6)}


class FakeGitHub:
    def __init__(self, assets):
        self.assets = assets
        self.ruleset = protected_ruleset()
        self.tag_ref = None
        self.release = None
        self.release_exists = False
        self.bad_draft_digest = False
        self.tag_create_uncertain = False
        self.draft_create_uncertain = False
        self.publish_uncertain_after_success = False
        self.publish_uncertain_before_success = False
        self.calls = []
        self.create_refs = []
        self.publish_ids = []
        self.deleted_releases = []
        self.tag_reads = 0
        self.mutate_tag_on_read = None
        self.release_reads = 0
        self.mutate_draft_on_read = None

    def list_tag_rulesets(self):
        self.calls.append("list-rulesets")
        return [] if self.ruleset is None else [{"id": 42, "source_type": "Repository", "source": "mtharpe/gnome-calendar-fork"}]

    def get_tag_ruleset(self, _rule_id):
        if self.ruleset is None:
            raise GateError("ruleset missing")
        return self.ruleset

    def get_commit(self, commit_sha):
        self.calls.append(f"get-commit:{commit_sha}")
        return {"sha": commit_sha, "commit": {"tree": {"sha": sha("c")}}}

    def get_tag_ref(self, _tag):
        self.calls.append("get-tag")
        self.tag_reads += 1
        if self.mutate_tag_on_read == self.tag_reads:
            return ref("commit", sha("b"))
        return self.tag_ref

    def get_annotated_tag(self, _sha):
        return None

    def create_tag_ref(self, tag, expected_sha):
        self.calls.append("create-tag")
        if self.tag_ref is not None:
            raise ApiError("HTTP 422 create conflict")
        self.create_refs.append((tag, expected_sha))
        self.tag_ref = ref("commit", expected_sha)
        if self.tag_create_uncertain:
            raise ApiError("uncertain create-ref response")
        return self.tag_ref

    def get_release_by_tag(self, tag):
        self.calls.append("get-release-by-tag")
        if self.release_exists:
            return {"id": 99, "tag_name": tag, "draft": False}
        return self.release

    def create_draft_release(self, tag, expected_sha, manifest, **_kwargs):
        self.calls.append("create-draft")
        assets = [
            {"name": name, "state": "uploaded", "digest": "sha256:" + data["sha256"], "size": data["size"]}
            for name, data in manifest.items()
        ]
        if self.bad_draft_digest and assets:
            assets[0]["digest"] = "sha256:" + sha("f")
        self.release = {"id": 77, "tag_name": tag, "target_commitish": expected_sha, "draft": True, "assets": assets}
        if self.draft_create_uncertain:
            raise ApiError("uncertain create response")
        return self.release

    def get_release(self, release_id):
        self.calls.append(f"get-release:{release_id}")
        if self.release is None or release_id != self.release["id"]:
            raise ApiError("release missing")
        self.release_reads += 1
        if self.mutate_draft_on_read == self.release_reads and self.release["assets"]:
            self.release["assets"][0]["digest"] = "sha256:" + sha("e")
        return self.release

    def publish_release(self, release_id):
        self.calls.append(f"publish:{release_id}")
        self.publish_ids.append(release_id)
        if self.publish_uncertain_before_success:
            raise ApiError("uncertain response")
        self.release["draft"] = False
        if self.publish_uncertain_after_success:
            raise ApiError("uncertain response")
        return self.release


class ProductionPhasedEntrypointTests(unittest.TestCase):
    def make_phase_assets(self, root):
        asset_dir = root / "assets"
        asset_dir.mkdir()
        DraftReleaseTests.make_assets(asset_dir)
        return asset_dir

    @staticmethod
    def handoff(api, phase, assets=None, draft_id=None):
        stage = "final-publish" if phase == "publish" else "pre-tag"
        now = datetime.now(timezone.utc).replace(microsecond=0)
        manifest_hash = None
        if stage == "final-publish":
            canonical_manifest = json.dumps(
                make_asset_manifest(assets), sort_keys=True, separators=(",", ":")
            ).encode("utf-8")
            manifest_hash = hashlib.sha256(canonical_manifest).hexdigest()
        claim = {
            "schema": "gnome-calendar-release-owner/v2",
            "repository": "mtharpe/gnome-calendar-fork",
            "owner": "mtharpe",
            "ruleset_id": 42,
            "ruleset_updated_at": api.ruleset["updated_at"],
            "run_id": 123456,
            "run_attempt": 1,
            "build_sha": sha("a"),
            "tag": "v0.2.0",
            "stage": stage,
            "no_bypass": True,
            "no_update": True,
            "no_delete": True,
            "issued_at": now.isoformat().replace("+00:00", "Z"),
            "expires_at": (now + timedelta(minutes=10)).isoformat().replace("+00:00", "Z"),
            "nonce": "a" * 32,
            "preflight_release_absent": True if stage == "pre-tag" else None,
            "preflight_tag_state": "absent" if stage == "pre-tag" else None,
            "draft_release_id": draft_id if stage == "final-publish" else None,
            "asset_manifest_sha256": manifest_hash,
        }
        canonical_claim = json.dumps(claim, sort_keys=True, separators=(",", ":")).encode("utf-8")
        return {
            "claim": claim,
            "claim_sha256": hashlib.sha256(canonical_claim).hexdigest(),
            "commit_sha": sha("d"),
        }

    @staticmethod
    def authorize(_api, *, expected, **_kwargs):
        claim = {key: value for key, value in expected.items() if key != "build_tree_sha"}
        claim.update(
            schema="gnome-calendar-release-owner/v2",
            no_bypass=True,
            no_update=True,
            no_delete=True,
        )
        claim_sha = hashlib.sha256(
            json.dumps(claim, sort_keys=True, separators=(",", ":")).encode("utf-8")
        ).hexdigest()
        return {
            "ref": f"refs/heads/fixture/{claim['stage']}",
            "commit_sha": sha("d"),
            "claim": claim,
            "claim_sha256": claim_sha,
        }

    def call_phase(self, api, root, phase, *, assets=None, auth=None, draft_id=None,
                   handoff=None, accepted_commit_sha=None, accepted_claim_sha256=None,
                   run_attempt="1"):
        summary = root / "step-summary.md"
        output = root / "step-output.txt"
        verification_path = root / "draft-verification.json"
        handoff = handoff or self.handoff(api, phase, assets, draft_id)
        env = {
            "GH_REPO": "mtharpe/gnome-calendar-fork",
            "TAG": "v0.2.0",
            "SHA": sha("a"),
            "EVENT": "workflow_dispatch",
            "RELEASE_TAG_RULESET_ID": "42",
            "GITHUB_EVENT_NAME": "workflow_dispatch",
            "GITHUB_RUN_ID": "123456",
            "GITHUB_RUN_ATTEMPT": run_attempt,
            "GITHUB_REF": "refs/heads/main",
            "APPROVAL_NONCE": "a" * 32,
            "APPROVAL_ISSUED_AT": handoff["claim"]["issued_at"],
            "APPROVAL_EXPIRES_AT": handoff["claim"]["expires_at"],
            "APPROVAL_RULESET_UPDATED_AT": handoff["claim"]["ruleset_updated_at"],
            "PREFLIGHT_RELEASE_ABSENT": (
                str(handoff["claim"]["preflight_release_absent"]).lower()
                if handoff["claim"]["preflight_release_absent"] is not None else ""
            ),
            "PREFLIGHT_TAG_STATE": handoff["claim"]["preflight_tag_state"] or "",
            "ACCEPTED_ASSERTION_COMMIT_SHA": accepted_commit_sha or handoff["commit_sha"],
            "ACCEPTED_ASSERTION_CLAIM_SHA256": accepted_claim_sha256 or handoff["claim_sha256"],
            "DRAFT_VERIFICATION_PATH": str(verification_path),
            "GITHUB_STEP_SUMMARY": str(summary),
            "GITHUB_OUTPUT": str(output),
        }
        if assets is not None:
            env["RELEASE_ASSET_DIR"] = str(assets)
        if draft_id is not None:
            env["DRAFT_RELEASE_ID"] = str(draft_id)
        if verification_path.exists():
            env["DRAFT_VERIFICATION_SHA256"] = hashlib.sha256(verification_path.read_bytes()).hexdigest()
        with patch.dict(os.environ, env), \
             patch("release_transaction.GitHubApi", return_value=api), \
             patch("owner_assertion.verify_owner_assertion_ref", side_effect=auth or self.authorize) as verify, \
             redirect_stdout(io.StringIO()):
            result = main(["--phase", phase])
        return result, verify, output, handoff

    def prepare_tag_and_draft(self, api, root, assets):
        result, _, _, handoff = self.call_phase(api, root, "create-tag")
        self.assertEqual(result, 0)
        result, _, output, _ = self.call_phase(api, root, "stage-draft", assets=assets, handoff=handoff)
        self.assertEqual(result, 0)
        self.assertIn("release_id=77\n", output.read_text())

    def test_main_runs_all_approved_phases_with_exact_claims_and_release_id(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            assets = self.make_phase_assets(root)
            manifest = make_asset_manifest(assets)
            api = FakeGitHub(manifest)

            result, auth, _, handoff = self.call_phase(api, root, "create-tag")
            self.assertEqual(result, 0)
            self.assertEqual(api.create_refs, [("v0.2.0", sha("a"))])

            result, stage_auth, output, _ = self.call_phase(api, root, "stage-draft", assets=assets, handoff=handoff)
            self.assertEqual(result, 0)
            self.assertEqual(api.release["id"], 77)
            self.assertIn("draft_verification_sha256=", output.read_text())
            draft_record = json.loads((root / "draft-verification.json").read_text())
            self.assertEqual(draft_record["release_id"], 77)
            self.assertEqual(draft_record["asset_manifest"], manifest)

            result, final_auth, _, _ = self.call_phase(
                api, root, "publish", assets=assets, draft_id=77,
            )
            self.assertEqual(result, 0)
            self.assertEqual(api.publish_ids, [77])
            self.assertFalse(api.release["draft"])
            self.assertEqual(auth.call_args.kwargs["expected"]["stage"], "pre-tag")
            self.assertEqual(stage_auth.call_args.kwargs["expected"]["stage"], "pre-tag")
            final_expected = final_auth.call_args.kwargs["expected"]
            self.assertEqual(final_expected["stage"], "final-publish")
            self.assertEqual(final_expected["draft_release_id"], 77)
            self.assertRegex(final_expected["asset_manifest_sha256"], r"^[0-9a-f]{64}$")

    def test_invalid_owner_authorization_stops_before_tag_write(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            api = FakeGitHub({})

            def reject(_api, **_kwargs):
                raise OwnerAssertionError("bad owner signature")

            result, _, _, _ = self.call_phase(api, root, "create-tag", auth=reject)
            self.assertEqual(result, 1)
            self.assertEqual(api.create_refs, [])

    def test_writer_refuses_a_different_accepted_assertion_commit(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            api = FakeGitHub({})
            result, _, _, _ = self.call_phase(
                api, root, "create-tag", accepted_commit_sha=sha("e"),
            )
            self.assertEqual(result, 1)
            self.assertEqual(api.create_refs, [])

    def test_writer_refuses_a_different_accepted_claim_digest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            api = FakeGitHub({})
            result, _, _, _ = self.call_phase(
                api, root, "create-tag", accepted_claim_sha256="0" * 64,
            )
            self.assertEqual(result, 1)
            self.assertEqual(api.create_refs, [])

    def test_writer_refuses_previously_accepted_sha_if_assertion_ref_moved(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            api = FakeGitHub({})

            def moved(_api, **kwargs):
                accepted = self.authorize(_api, **kwargs)
                return {**accepted, "commit_sha": sha("e")}

            result, _, _, _ = self.call_phase(api, root, "create-tag", auth=moved)
            self.assertEqual(result, 1)
            self.assertEqual(api.create_refs, [])

    def test_pre_tag_writer_refuses_a_ref_state_change_after_challenge(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            api = FakeGitHub({})
            api.tag_ref = ref("commit", sha("a"))
            result, _, _, _ = self.call_phase(api, root, "create-tag")
            self.assertEqual(result, 1)
            self.assertEqual(api.create_refs, [])

    def test_every_writer_refuses_a_partial_rerun_before_writes(self):
        for phase in ("create-tag", "stage-draft", "publish"):
            with self.subTest(phase=phase), tempfile.TemporaryDirectory() as tmp:
                root = pathlib.Path(tmp)
                assets = self.make_phase_assets(root)
                api = FakeGitHub(make_asset_manifest(assets))
                result, _, _, _ = self.call_phase(
                    api, root, phase, assets=assets, draft_id=77, run_attempt="2",
                )
                self.assertEqual(result, 1)
                self.assertEqual(api.create_refs, [])
                self.assertNotIn("create-draft", api.calls)
                self.assertEqual(api.publish_ids, [])

    def test_final_challenge_uses_stager_artifact_without_reading_draft_api(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            assets = self.make_phase_assets(root)
            manifest = make_asset_manifest(assets)
            manifest_hash = hashlib.sha256(
                json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode()
            ).hexdigest()
            verification = {
                "schema": "gnome-calendar-release-draft/v1",
                "repository": "mtharpe/gnome-calendar-fork",
                "tag": "v0.2.0",
                "build_sha": sha("a"),
                "tag_sha": sha("a"),
                "draft": True,
                "release_id": 77,
                "asset_manifest": manifest,
                "asset_manifest_sha256": manifest_hash,
                "ruleset_id": 42,
                "ruleset_updated_at": "2026-12-02T03:00:00Z",
            }
            verification_path = root / "draft-verification.json"
            verification_path.write_text(json.dumps(verification, sort_keys=True))
            verification_hash = hashlib.sha256(verification_path.read_bytes()).hexdigest()
            api = FakeGitHub(manifest)

            env = {
                "GH_REPO": "mtharpe/gnome-calendar-fork",
                "GITHUB_REPOSITORY": "mtharpe/gnome-calendar-fork",
                "GITHUB_REPOSITORY_OWNER": "mtharpe",
                "GITHUB_EVENT_NAME": "workflow_dispatch",
                "GITHUB_RUN_ID": "123456",
                "GITHUB_RUN_ATTEMPT": "1",
                "GITHUB_REF": "refs/heads/main",
                "STAGE": "final-publish",
                "TAG": "v0.2.0",
                "SHA": sha("a"),
                "RELEASE_TAG_RULESET_ID": "42",
                "DRAFT_RELEASE_ID": "77",
                "DRAFT_VERIFICATION_PATH": str(verification_path),
                "DRAFT_VERIFICATION_SHA256": verification_hash,
                "RELEASE_ASSET_DIR": str(assets),
                "GITHUB_OUTPUT": str(root / "outputs.txt"),
            }
            api.get_release = lambda _release_id: self.fail("read-only challenge queried the draft API")
            with patch.dict(os.environ, env), \
                 patch("owner_assertion.GitHubApi", return_value=api), \
                 redirect_stdout(io.StringIO()):
                result = owner_assertion.main(["--phase", "prepare"])
            self.assertEqual(result, 0)
            outputs = (root / "outputs.txt").read_text()
            self.assertIn("draft_release_id=77\n", outputs)
            self.assertIn(f"asset_manifest_sha256={manifest_hash}\n", outputs)

    def test_uncertain_tag_create_is_not_retried_or_followed_by_draft(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            api = FakeGitHub({})
            api.tag_create_uncertain = True
            result, _, _, _ = self.call_phase(api, root, "create-tag")
            self.assertEqual(result, 1)
            self.assertEqual(api.create_refs, [("v0.2.0", sha("a"))])
            self.assertIsNotNone(api.tag_ref)
            self.assertIsNone(api.release)

    def test_uncertain_draft_create_is_not_retried_or_deleted(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            assets = self.make_phase_assets(root)
            api = FakeGitHub(make_asset_manifest(assets))
            result, _, _, handoff = self.call_phase(api, root, "create-tag")
            self.assertEqual(result, 0)
            api.draft_create_uncertain = True
            result, _, _, _ = self.call_phase(api, root, "stage-draft", assets=assets, handoff=handoff)
            self.assertEqual(result, 1)
            self.assertEqual(api.calls.count("create-draft"), 1)
            self.assertEqual(api.deleted_releases, [])
            self.assertTrue(api.release["draft"])

    def test_uncertain_publish_is_reconciled_by_id_without_retry(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            assets = self.make_phase_assets(root)
            api = FakeGitHub(make_asset_manifest(assets))
            self.prepare_tag_and_draft(api, root, assets)
            api.publish_uncertain_after_success = True
            result, _, _, _ = self.call_phase(api, root, "publish", assets=assets, draft_id=77)
            self.assertEqual(result, 0)
            self.assertEqual(api.publish_ids, [77])
            self.assertFalse(api.release["draft"])

    def test_uncertain_publish_remaining_draft_fails_without_retry(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            assets = self.make_phase_assets(root)
            api = FakeGitHub(make_asset_manifest(assets))
            self.prepare_tag_and_draft(api, root, assets)
            api.publish_uncertain_before_success = True
            result, _, _, _ = self.call_phase(api, root, "publish", assets=assets, draft_id=77)
            self.assertEqual(result, 1)
            self.assertEqual(api.publish_ids, [77])
            self.assertTrue(api.release["draft"])

if __name__ == "__main__":
    unittest.main(verbosity=2)
