# Release workflow gates

`release.yml` accepts `workflow_dispatch` from `main` only. A workflow rerun is
rejected; start a new dispatch to get new run IDs, nonces, and approvals. With an
empty tag input it only runs Tests and both builds. For a tagged release, the
same run must pass Tests and both builds before the workflow asks for a
pre-tag approval.

## Required repository configuration

These settings are prerequisites and are intentionally not changed by this
branch:

- Set the repository Actions variable `RELEASE_TAG_RULESET_ID` to the ID of an
  active repository ruleset targeting `refs/tags/v*`. Require update and
  deletion rules, leave tag creation allowed, and configure no bypass actors.
- Do not configure Actions environments for these gates. The current private
  repository plan does not support required reviewers on environments.
- Keep the existing `GITHUB_TOKEN` permissions: repository default `contents:
  read`; only tag/draft/publish jobs get `contents: write`. The workflow does not
  request an admin or ruleset-write permission. No secrets are needed.

The owner self-approves at both stages using SSH-signed assertions; this is not
independent review. Each read-only approval-wait job polls its one exact
assertion branch every 15 seconds for at most ten minutes. Only HTTP 404 means
“not present yet”; every other API error or invalid response fails closed.
There is no environment deployment to approve. After each challenge prints its
claim JSON and exact assertion branch, create an empty SSH-signed commit whose
message is that exact JSON, with the build commit as its sole parent and the
same tree. Set author and committer to `mtharpe@users.noreply.github.com`, then
push to the exact branch. The owner's public SSH signing key must be registered
with GitHub. The workflow requires GitHub's verified-signature result and local
`ssh-keygen` verification against the owner's registered signing keys. The
writer re-fetches the assertion branch and requires the exact accepted commit
SHA and claim digest before writing.

The summary includes the claim JSON and the exact assertion branch. With the
owner's SSH signing key configured in Git, the signed child commit can be made
and pushed with:

```sh
COMMIT=$(git -c user.name="Michael Tharpe" \
  -c user.email="mtharpe@users.noreply.github.com" \
  -c gpg.format=ssh commit-tree "$BUILD_SHA^{tree}" -p "$BUILD_SHA" \
  -S -F assertion.json)
git push origin "$COMMIT:refs/heads/$ASSERTION_REF"
```

The pre-tag claim binds repository, owner, ruleset ID and `updated_at`, run ID,
attempt 1, build SHA, tag, stage, a random 128-bit nonce, and explicit
no-bypass/no-update/no-delete claims. It expires ten minutes after issuance.
The final-publish claim binds the same context plus the exact draft release ID
and SHA-256 of the canonical asset name/size/digest manifest. A mismatch,
expired claim, missing assertion ref, rerun, unverified signature, or changed
ruleset fails closed. Assertion refs are unique to run, attempt, stage, and
nonce, so a claim from another run or gate cannot be replayed.

The API token can omit `bypass_actors` when it lacks ruleset visibility. The
workflow keeps its current token scopes: if bypass actors are visible, the API
must show an empty list; if they are omitted, the signed owner's no-bypass claim
is mandatory before a write. A visible bypass actor always fails. Update and
deletion rules are checked from the API and are also explicitly attested.

## Transaction and operating assumptions

- Tests and both builds complete before the pre-tag assertion wait. That gate
  validates the owner claim, rechecks the active ruleset and release preflight,
  then creates an absent tag exactly once with a POST to the exact build SHA.
  An existing matching tag is preserved and strictly re-read; a mismatch or
  create conflict fails.
- The workflow stages one draft, verifies its release ID and all six assets,
  and emits a verified draft manifest artifact. The final approval challenge
  consumes that artifact without draft API access. The writer rechecks the exact
  draft by ID and actual tag ref immediately before publishing that draft by ID.
- No uncertain write is automatically retried or deleted. If an API response is
  uncertain, reconcile the tag or draft manually by exact ref/release ID before
  starting a new dispatch.
- This design assumes the single repository owner is the authorized reviewer,
  dispatcher, and stable administrator; that no administrator changes ruleset
  policy while the transaction runs; and that only this workflow writes the
  draft. The workflow compares `updated_at` around writes but GitHub provides no
  lock against an administrator changing policy during a run.
- The branch fixtures mock GitHub responses. They prove fail-closed decision
  paths, not the live API transaction, real ruleset behavior, asset upload,
  owner signing flow, or publication. Those remain subject to a separately
  approved controlled trial.
