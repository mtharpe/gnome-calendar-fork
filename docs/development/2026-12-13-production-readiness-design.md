# Production-readiness fixes and upstream sync (design)

Status: approved 2026-12-13. Scope: two independent tickets, each in its own
worktree and `ci/*` branch, verified by CircleCI.

## Intent and why

The owner runs this fork daily and wants it solid. The 2026-12-13 review found
a small set of correctness, performance and hardening issues, and upstream has
19 new commits since the last sync (`0737273f`). This design fixes the issues
and brings upstream in, without a Rust port.

## Goals

- Fix the reviewed issues, smallest first, each with a regression test that
  fails without the fix (AGENTS.md).
- Preserve fork behavior: conferencing, RSVP, reminder snooze, and the
  "this and future" recurrence edits.
- Merge upstream through `9ba859ec`, keeping fork logic over upstream widgets.

## Non-goals

- No Rust migration.
- No rewrites of upstream-owned `src/core` or `src/gui` architecture.
- No host installs, no local builds. CircleCI is the only check.

## Constraints

- Work in a linked worktree; push to a `ci/*` branch; land fast-forward only.
- Push over SSH, without changing the `origin` HTTPS config.
- Commits are signed and carry no AI co-author/generated trailers.
- Private-data rules: placeholders only; the badge token is an accepted,
  status-scoped exception.

## Approaches considered

- **Fix in place on main.** Rejected: violates the worktree/`ci/*` rule and
  cannot be verified before landing.
- **One combined branch (fixes + upstream).** Rejected: upstream's recurrence
  widget changes conflict with fork logic; sequencing them separately keeps
  each diff reviewable and each failure attributable.
- **Two parallel branches (chosen).** One for the fixes, one for the upstream
  merge. Both branch from current `main`; whichever lands second is rebased
  before the fast-forward.

## The fix set (chosen order)

1. Range tree: first repair the subtree-`max` invariant, which is updated
   only on insert and goes stale through AVL rotations and deletions
   (`src/core/gcal-range-tree.c:126-160,236-262`); then prune queries with it
   (`:326-460`) for O(log n + k) instead of O(n).
2. `is_read_only` fails closed again when the client is NULL
   (`src/core/gcal-calendar.c:797`, changed by `ff07afd5`); the test stub gets
   its own override through a new class vfunc instead.
3. One parser for journal split actions, used by validation and by all 25
   unchecked `g_variant_lookup` sites in `gcal-conference-manager.c`.
4. SQLite `SQLITE_DBCONFIG_DEFENSIVE` and `trusted_schema=OFF`
   (`gcal-conference-store.c:250-262`).
5. The store and the WebKit session root verify their physical parent
   directory is owned by this user and not group/other-writable.
6. Bound response header count and size (`gcal-conference-http.c:202-235`).
7. Build the Zoom page-world script with `JSON.parse` on a string literal
   instead of embedding JSON as JavaScript (`providers/gcal-conference-zoom-web.c:673`).
8. Secret scanner learns `CCIPRJ_` tokens, with one commented exception for
   the status-scoped badge line (`tools/ci/scan-secrets.py`).
9. Docs and tool comments name CircleCI instead of the removed
   `.github/workflows` files.

### Changed from the review list during planning (2026-12-13)

- **Dropped: timeline UID index and cached sort key.** The UID lookup has one
  caller (`gcal-window.c:1317`, a user action) and the pending-reply check runs
  only while a reply is pending; the sort allocations happen only on full ties.
  Neither is hot, and an index kept in step with a flatten model's
  `items-changed` is a new consistency risk in daily use.
- **Rescoped: path re-checks.** SQLite and WebKit accept only paths, so a full
  dirfd/`openat` rewrite is not possible; the files are already opened
  `O_NOFOLLOW` and owner-checked. The real gap is the unverified parent
  directory (item 5).
- **Rescoped: secret zeroing.** Token structs and bearer headers are already
  zeroed (`gcal-conference-credentials.c:23-61`, `gcal-conference-http.c:86-90`).
  The remaining copies live inside GVariant, libsoup and libsecret, which
  cannot be zeroed reliably; `current-state.md` documents that instead.

### Task 2: range tree decisions (2026-12-13)

- The cached subtree `max` is the greatest range end, compared as an instant.
  `update_node` recomputes it together with the height in every structural
  change (insert, delete, rotations), so rotations and deletions can no longer
  leave it stale.
- Ranges stay half-open: a subtree whose `max` is at or before the query start
  is skipped, and in-order traversal stops at the first node whose start is at
  or after the query end. Only the three range queries use the pruned walk;
  `gcal_range_tree_traverse` keeps the full walk because its callers (for
  example `gcal_range_tree_remove_data`) expect every node.
- `gcal_range_tree_check_invariants` is a test-only API; it walks the tree and
  verifies height, AVL balance and the cached `max` of every subtree. The
  randomized churn tests rely on GLib's fixed default `g_test_rand` seed, so a
  failure is reproducible.

## Upstream sync

Merge `upstream/main` (`9ba859ec`) into a `ci/*` branch. Resolve the two
content conflicts in `gcal-date-chooser-row.c` and `gcal-schedule-section.c`
by taking upstream's widget port and re-applying the fork's custom-frequency
and save logic. Re-run the full suite; keep `min-tests.txt` honest.

## Left to the builder

- Function bodies; the plans fix names, signatures, values and tests.
