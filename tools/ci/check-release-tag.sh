#!/bin/bash
# Refuses a release whose tag does not point at the commit being built.
# Standalone form of the release-tag check. The CircleCI publisher applies the
# same rule in tools/ci/publish-circleci-release.py, which refuses a tag that
# already points at another commit. The checks a tag move or a concurrent release
# needs are in tools/ci/owner_assertion.py (_preflight_tag, re-run when the
# pre-tag approval is verified) and tools/ci/release_transaction.py (the
# create-tag and publish phases).
#
# Environment: TAG (tag to release), SHA (built commit), GH_REPO (owner/name),
# GH_TOKEN (for gh).
#   - The tag must look like v<chars>; this also keeps "/" and ".." out of API paths.
#   - Absent tag: fine, the create-tag phase (tools/ci/release_transaction.py)
#     creates it on $SHA.
#   - Existing tag (lightweight, annotated or nested annotated): it is peeled to its
#     commit, which must be $SHA. A dispatch naming a tag already on $SHA with no
#     release yet is allowed: that is the retry path.
#   - No release for the tag may exist yet, draft or published (#85). The check lists
#     the releases (tools/ci/release_transaction.py --check-release-absent): GET
#     releases/tags/{tag} never shows drafts. This job's read-only token sees a draft
#     only with push access, so the create-tag phase checks again with the write token.
#   - Any API error other than 404 fails closed.
# Accepted leftover risk: someone else creating the tag between this check and the
# create. The repository is private with a single maintainer.
set -euo pipefail

: "${TAG:?TAG is required}" "${SHA:?SHA is required}" "${GH_REPO:?GH_REPO is required}"

if [[ ! "$TAG" =~ ^v[0-9A-Za-z._-]+$ ]]; then
  echo "Tag must match ^v[0-9A-Za-z._-]+\$: $TAG" >&2; exit 1
fi

# Prints the API response on stdout; returns 0 (found), 44 (404) or 1 (any other error).
api() {
  local out err rc=0
  err=$(mktemp)
  out=$(gh api "$1" 2>"$err") || rc=$?
  if [[ $rc -ne 0 ]]; then
    if grep -q 'HTTP 404' "$err"; then rm -f "$err"; return 44; fi
    cat "$err" >&2; rm -f "$err"; return 1
  fi
  rm -f "$err"
  printf '%s' "$out"
}

rc=0
ref=$(api "repos/$GH_REPO/git/ref/tags/$TAG") || rc=$?
case "$rc" in
  0)
    type=$(jq -r .object.type <<<"$ref"); obj=$(jq -r .object.sha <<<"$ref")
    hops=0
    while [[ "$type" == tag ]]; do
      hops=$((hops + 1))
      if [[ $hops -gt 5 ]]; then echo "Tag $TAG is nested more than 5 tag objects deep." >&2; exit 1; fi
      next=$(api "repos/$GH_REPO/git/tags/$obj") || { echo "Cannot read tag object $obj of $TAG." >&2; exit 1; }
      type=$(jq -r .object.type <<<"$next"); obj=$(jq -r .object.sha <<<"$next")
    done
    if [[ "$type" != commit || "$obj" != "$SHA" ]]; then
      echo "Tag $TAG points at $obj ($type), not at the built commit $SHA." >&2; exit 1
    fi
    echo "Tag $TAG already points at the built commit $SHA."
    ;;
  44) echo "Tag $TAG does not exist yet; it will be created on $SHA." ;;
  *) echo "Cannot look up tag $TAG; refusing to release." >&2; exit 1 ;;
esac

# Any API error, a malformed list or any release named $TAG fails closed.
python3 -I "$(dirname "$0")/release_transaction.py" --check-release-absent
