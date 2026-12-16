# Production-readiness fixes Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Fix the reviewed correctness, performance and hardening issues, each guarded by a regression test, verified on CircleCI before landing.

**Architecture:** Small, independent C changes in `src/core` and `src/conferencing`, plus CI and docs. Each task adds its test and fix in one commit. New pure helpers are extracted where the code under test cannot run in CI (WebKit flows, HTTPS).

**Tech Stack:** C/GObject, GLib test framework (`g_test_*`), Meson, SQLite, libsoup 3, Python `unittest`, CircleCI.

**Spec:** `docs/development/2026-12-13-production-readiness-design.md`

## Global Constraints

- Worktree `$HOME/src/github/mtharpe/gnome-calendar-solid`, branch `ci/production-readiness`. Never touch the main checkout.
- No local builds or tests: no meson, ninja, `./build.sh`, python test runs. CircleCI is the only check.
- Push over SSH without changing config: `git push git@github.com:mtharpe/gnome-calendar.git ci/production-readiness`. Never force-push.
- Commits signed (`git commit -S`), no `Co-Authored-By` or "Generated with" trailers.
- Style per `HACKING.md`: copy the surrounding code; header columns 22/66/86.
- Placeholders only in tests (`user@example.com`, `example.org`).
- Every new meson test raises `tools/ci/min-tests.txt` in the same commit (72 → 75 across this plan).
- Each fix gets a row in `docs/development/fix-test-map.md` in its commit.

## Review Focus

1. **Range tree after deletes:** events vanishing from a view after another event in the same week is deleted or moved. Task 2 pins this with a randomized insert/remove-versus-brute-force test.
2. **Existing calendars with a pre-existing store:** the SQLite defensive settings must not break opening a schema-v1..v5 database. Task 5 opens one from each schema version.
3. **Writable calendars must stay writable:** real EDS calendars must not be reported read-only by Task 3. Task 3 tests a writable client-backed path.
4. **Legitimate headers:** normal provider responses (around 20–40 headers, a few KiB) must still pass Task 7's limits. Task 7 tests a realistic response.
5. **Zoom arguments with hostile text:** a meeting title holding `</script>`, quotes, U+2028 or backslashes must arrive as the same string. Task 8 tests that round trip.

---

### Task 1: Run the full test suite on `ci/*` branches

**Files:**
- Modify: `.circleci/config.yml:267-284`
- Test: `tools/ci/test-circleci-config.py` (create)

**Interfaces:**
- Produces: on any `ci/*` branch, `build-flatpaks` runs (and with it `tools/run-build-sdk-tests.sh`, judged against `min-tests.txt`). `publish-github-release` and `publish-flatpak-repo` stay `main`-only.

- [ ] **Step 1: Write the failing test** `tools/ci/test-circleci-config.py` (PyYAML, as `ci-self-tests` already installs it):
  - `test_sdk_suite_runs_on_ci_branches`: `build-flatpaks` filter `branches.only` contains `main` and the regex `/^ci\/.*/`.
  - `test_publishing_stays_on_main`: both publish jobs have `branches.only == "main"` (or `["main"]`).
- [ ] **Step 2: Add the test to the `ci-self-tests` job** list in `.circleci/config.yml:23-35` as `python3 -I tools/ci/test-circleci-config.py`.
- [ ] **Step 3: Change the `build-flatpaks` filter** to `only: [main, /^ci\/.*/]`. Leave both publish jobs unchanged.
- [ ] **Step 4: Commit** `ci: run the SDK test suite on ci/* branches`.
- [ ] **Step 5: Push and verify.** The pipeline for `ci/production-readiness` shows `ci-self-tests`, `wayland-tests` and `build-flatpaks` green, and no publish job. Do this before Task 2: every later task depends on this run for verification.

### Task 2: Range tree keeps `max` correct and prunes queries

**Files:**
- Modify: `src/core/gcal-range-tree.c:74-77,126-160,236-262,326-460,730-800`
- Modify: `src/core/gcal-range-tree.h`
- Test: `tests/test-range-tree.c`

**Interfaces:**
- Produces: `gboolean gcal_range_tree_check_invariants (GcalRangeTree *self);` (header comment: "Internal: for tests"). Returns TRUE when every node's `max` equals the greatest range end in its subtree, and heights and AVL balance hold.

- [ ] **Step 1: Write the failing tests** in `tests/test-range-tree.c`, registered after `/range-tree/deep-remove`:
  - `/range-tree/invariants-after-churn`: fixed seed `g_test_rand_int_range` with `g_test_rand` seeded; 2000 operations, 60% insert / 40% remove of previously inserted ranges, durations from 30 minutes to 10 days, with some identical ranges (hits > 1). Assert `gcal_range_tree_check_invariants (tree)` after every operation.
  - `/range-tree/query-matches-brute-force`: same churn; after every 50 operations, for 20 random query ranges, assert `gcal_range_tree_get_data_at_range`, `count_entries_at_range` and `has_entries_at_range` equal a brute-force overlap scan of a shadow `GPtrArray` (compare as sorted sets of data pointers).
- [ ] **Step 2: Add `update_node (Node *n)`** replacing `update_height`: recompute height and set `max` to the greatest of `gcal_range_get_end (n->range)`, `n->left->max` and `n->right->max`. Call it wherever `update_height` was called (rotations, `rebalance`), and on `min` in `delete_node` before `rebalance`. Drop the insert-only `max` update at `:219-223`.
- [ ] **Step 3: Add `traverse_overlapping (Node *n, GcalRange *query, GcalRangeTraverseFunc func, gpointer user_data)`.** In order. Skip a subtree whose `max <= start (query)` (ends are exclusive). Stop once a node's start is `>= end (query)`. Use it in the three query functions. `gcal_range_tree_traverse` keeps the full walk.
- [ ] **Step 4: Implement `gcal_range_tree_check_invariants`.**
- [ ] **Step 5: Commit** `fix(range-tree): keep subtree max correct and prune range queries`, with a `fix-test-map.md` row.

### Task 3: `is_read_only` fails closed; the stub overrides it

**Files:**
- Modify: `src/core/gcal-calendar.h:45-48`, `src/core/gcal-calendar.c:790-801`
- Modify: `tests/gcal-stub-calendar.c`
- Test: `tests/test-calendar-read-only.c` (create), `tests/meson.build` (add `'calendar-read-only'` to `tests`), `tools/ci/min-tests.txt` (73)

**Interfaces:**
- Produces: `GcalCalendarClass` gains `gboolean (*is_read_only) (GcalCalendar *self);` and `gpointer padding[8];`. `gcal_calendar_is_read_only` calls the vfunc. The default returns `e_client_is_readonly` when a client exists, otherwise `!e_source_get_writable (priv->source)`.
- The stub's override returns `GPOINTER_TO_INT (g_object_get_data (self, "test-read-only"))`, matching its existing `read-only` property.

- [ ] **Step 1: Write the failing tests** in `tests/test-calendar-read-only.c`:
  - `/calendar/read-only/clientless-base-fails-closed`: a bare `GcalCalendar` subclass with no override and no client, built on `e_source_new_with_uid ("test", NULL, NULL)` (not writable), reports TRUE.
  - `/calendar/read-only/stub-default-writable`: `gcal_stub_calendar_new` reports FALSE.
  - `/calendar/read-only/stub-honours-test-flag`: with `g_object_set_data (stub, "test-read-only", GINT_TO_POINTER (TRUE))`, it reports TRUE, and `g_object_get "read-only"` agrees.
- [ ] **Step 2: Add the vfunc and the default.** Revert `ff07afd5`'s `return FALSE`.
- [ ] **Step 3: Override `is_read_only` in the stub.**
- [ ] **Step 4: Commit** `fix(calendar): fail closed in is_read_only without a client`, with a `fix-test-map.md` row and `min-tests.txt` raised to 73.

### Task 4: One parser for journal split actions

**Files:**
- Modify: `src/conferencing/gcal-conference-operation.h`, `src/conferencing/gcal-conference-operation.c:490-504`
- Modify: `src/conferencing/gcal-conference-manager.c` (lines 1765, 1766, 1815, 1816, 1829, 1859, 2035–2037, 2130, 2139, 2140, 2365, 2668, 3147, 3184, 3185, 3209, 3243, 3326, 3327, 3351–3353, 3356)
- Test: `tests/test-conference-operation.c`

**Interfaces:**
- Produces:
  ```c
  typedef struct {
    const char *branch, *uid, *rid, *before_ics, *desired_ics; /* borrowed from the action */
    guint kind, mod;
    gboolean calendar_bound;
  } GcalConferenceSplitAction;
  gboolean gcal_conference_split_action_parse (GVariant *action, GcalConferenceSplitAction *out, GError **error);
  ```
  It returns FALSE with `split_invalid`'s error when the action is not `a{sv}`, has not exactly 8 children, lacks any key, has a mistyped key, or has `kind > GCAL_CALENDAR_WRITE_REMOVE`. `*out` is zero-filled first in every case. The rid/mod rule stays in validation.

- [ ] **Step 1: Write the failing tests** in `tests/test-conference-operation.c`:
  - `/conference-operation/split-action/parse-valid`: a complete 8-key action parses, and every field equals its input.
  - `/conference-operation/split-action/parse-missing-key`: one action per key with that key removed (7 keys). Each fails with `GCAL_CONFERENCE_ERROR`, and `out.rid == NULL`.
  - `/conference-operation/split-action/parse-wrong-type`: `"kind"` as `s` fails.
- [ ] **Step 2: Implement the parser.** Make the validation loop at `:497-504` call it.
- [ ] **Step 3: Replace every listed manager site** with the parser. Where the manager can't proceed after a parse failure, mark the operation `NEEDS_ATTENTION` the way neighbouring code does for invalid journal state. Never use the out-fields after a FALSE return.
- [ ] **Step 4: Verify no raw lookups remain.** `grep -n 'g_variant_lookup (action' src/conferencing/gcal-conference-manager.c` prints nothing.
- [ ] **Step 5: Commit** `fix(conference): parse split actions in one checked place`, with a `fix-test-map.md` row.

### Task 5: SQLite defensive mode for the conference store

**Files:**
- Modify: `src/conferencing/gcal-conference-store.c:250-262` (and the backup handle at `:186`)
- Test: `tests/test-conference-accounts.c`, `tests/meson.build` (add `-Wl,--wrap=sqlite3_open_v2` to that test's link args)

**Interfaces:**
- Produces: every handle the store opens has `SQLITE_DBCONFIG_DEFENSIVE` on and `PRAGMA trusted_schema` at 0, set right after `sqlite3_open_v2` and before any schema read.

- [ ] **Step 1: Write the failing tests.** In `test-conference-accounts.c`, add `__wrap_sqlite3_open_v2`, which calls `__real_sqlite3_open_v2` and records the last `sqlite3 *`.
  - `/conference-accounts/store/defensive`: after `gcal_conference_store_new`, `sqlite3_db_config (db, SQLITE_DBCONFIG_DEFENSIVE, -1, &on)` gives `on == 1`, and `PRAGMA trusted_schema` returns 0.
  - `/conference-accounts/store/opens-every-schema-version`: open a database stamped with `PRAGMA user_version` 1, 2, 3, 4 and 5, created with that version's tables (copy the DDL from `gcal-conference-store.c:268-302`). `gcal_conference_store_new` succeeds and the final `user_version` is 5.
- [ ] **Step 2: Add `harden_handle (sqlite3 *db)`.** It returns FALSE on failure, which goes to `invalid`. Call it after both opens.
- [ ] **Step 3: Commit** `fix(conference-store): enable SQLite defensive mode and untrusted schema`, with a `fix-test-map.md` row.

### Task 6: Verify the physical parent of conference storage

**Files:**
- Modify: `src/conferencing/gcal-conference-store.c:227-240`, `src/conferencing/gcal-conference-web-sessions.c:84-107`
- Create: helper in `src/utils/gcal-utils.c` / `.h`
- Test: `tests/test-conference-accounts.c`, `tests/test-conference-web-sessions.c`

**Interfaces:**
- Produces: `gboolean gcal_util_check_private_parent (const char *physical_dir, GError **error);`. It `lstat`s the resolved directory and fails with `GCAL_CONFERENCE_ERROR_STORAGE` unless the directory is owned by `geteuid ()` and `(st_mode & 022) == 0`.

- [ ] **Step 1: Write the failing tests:**
  - `/conference-accounts/store/rejects-shared-parent`: the database parent is a temp dir `chmod 0777`, so `gcal_conference_store_new` returns NULL with `GCAL_CONFERENCE_ERROR_STORAGE`.
  - `/conference-accounts/store/accepts-private-parent`: the same with `0700` succeeds.
  - `/conference-web-sessions/rejects-shared-parent`: a root under a `0777` parent fails `gcal_conference_web_sessions_new`.
- [ ] **Step 2: Implement the helper.** Call it on `physical_parent` in the store and on the `realpath` result's parent in web sessions.
- [ ] **Step 3: Commit** `fix(conference): refuse storage under a shared parent directory`, with a `fix-test-map.md` row.

### Task 7: Bound response header count and size

**Files:**
- Modify: `src/conferencing/gcal-conference-http.c:6,202-235`, `src/conferencing/gcal-conference-http.h`
- Test: `tests/test-conference-http.c` (create), `tests/meson.build` (add `'conference-http'`), `tools/ci/min-tests.txt` (74)

**Interfaces:**
- Produces: `#define GCAL_CONFERENCE_HTTP_MAX_HEADERS 128` and `#define GCAL_CONFERENCE_HTTP_MAX_HEADER_BYTES (64 * 1024)` in the header, and `GHashTable *gcal_conference_http_collect_headers (SoupMessageHeaders *headers, GError **error);`. It returns lowercase-name → value, or NULL with `G_IO_ERROR_INVALID_DATA` when either limit is exceeded. Bytes count `strlen (name) + strlen (value)`. `on_read` uses it and fails the task on NULL.

- [ ] **Step 1: Write the failing tests** in `tests/test-conference-http.c`, using `soup_message_headers_new (SOUP_MESSAGE_HEADERS_RESPONSE)`:
  - `/conference-http/headers/realistic`: 30 headers of about 100 bytes collect to 30 entries, with names lowercased.
  - `/conference-http/headers/too-many`: 129 headers fail.
  - `/conference-http/headers/too-large`: one 65537-byte value fails.
- [ ] **Step 2: Implement the helper** and use it in `on_read`.
- [ ] **Step 3: Commit** `fix(conference-http): bound response header count and size`, with a `fix-test-map.md` row and `min-tests.txt` raised to 74.

### Task 8: Pass Zoom arguments through `JSON.parse`

**Files:**
- Modify: `src/conferencing/providers/gcal-conference-zoom-web.c:673`, `src/conferencing/providers/gcal-conference-zoom-web.h`
- Test: `tests/test-conference-zoom-script.c` (create), `tests/meson.build` (add `'conference-zoom-script'`; it must not need WebKit at runtime), `tools/ci/min-tests.txt` (75)

**Interfaces:**
- Produces: `char *gcal_conference_zoom_web_build_script (const char *protocol, gsize protocol_len, const char *operation, gsize operation_len, const char *parameters_json);`. The output is `const protocol=(\n…\n); const args=JSON.parse(<literal>);\n…`, where `<literal>` is a double-quoted JS string of `parameters_json` with `\`, `"`, control characters, `<`, `>`, `&`, U+2028 and U+2029 escaped as `\uXXXX`.

- [ ] **Step 1: Write the failing tests** in `tests/test-conference-zoom-script.c`:
  - `/conference-zoom-script/uses-json-parse`: the output contains `const args=JSON.parse("`.
  - `/conference-zoom-script/escapes-hostile-text`: for parameters `{"topic":"a</script>\"\\ b"}`, the output contains no raw `</script>`, no raw U+2028, and no unescaped `"` inside the literal. Un-escaping the literal with `json_from_string` on `"[" literal "]"` returns the original parameters exactly.
- [ ] **Step 2: Implement the builder.** Use it at `:673`.
- [ ] **Step 3: Commit** `fix(zoom-web): pass page arguments through JSON.parse`, with a `fix-test-map.md` row and `min-tests.txt` raised to 75.

### Task 9: Secret scanner detects CircleCI tokens

**Files:**
- Modify: `tools/ci/scan-secrets.py:8-18`
- Test: `tools/ci/test-scan-secrets.py`

**Interfaces:**
- Produces: rule `("CircleCI token", re.compile(r"\bCCIPRJ_[A-Za-z0-9_]{20,}\b"))`, and `ALLOWED = {("README.md", "CircleCI status badge")}`. A hit is allowed only when the path is `README.md`, the line contains `dl.circleci.com/status-badge/img/`, and the rule is the CircleCI one. Commented: status-scoped badge token, owner-accepted 2026-12-13.

- [ ] **Step 1: Write the failing tests:**
  - `test_detects_circleci_token`: a line `circle-token=CCIPRJ_` + 30 placeholder characters in `docs/x.md` is a hit.
  - `test_badge_exception_is_narrow`: the same token on a `dl.circleci.com/status-badge/img/` line in `README.md` passes. In `README.md` without the badge URL it is a hit, and in `tools/x.md` with the badge URL it is a hit.
  - The existing `test_tracked_files_are_clean` still passes (the real badge line is allowed).
- [ ] **Step 2: Implement the rule and exception.**
- [ ] **Step 3: Commit** `fix(ci): detect CircleCI tokens in the secrets scan`, with a `fix-test-map.md` row.

### Task 10: Docs and tool comments name CircleCI

**Files:**
- Modify: `AGENTS.md:10-14,34`, `CLAUDE.md:4`, `README.md:182`, `docs/development/current-state.md:76`, `docs/development/custom-calendar.md:140,182-207`, `.claude/agents/*.md`, comments in `tools/ci/check-release-tag.sh:3`, `check-tap-cases.py:22`, `check-test-results.py:7`, `run-wayland-tests.sh:4`, `test-check-tap-cases.py:4`, `test-check-test-results.py:4`
- Modify: `docs/development/current-state.md` "Credentials and browser data": add that GVariant, libsoup and libsecret keep token copies that can't be zeroed, and Calendar zeroes only the buffers it owns.

- [ ] **Step 1: Replace references.** "GitHub Actions Tests run" becomes "the CircleCI pipeline on the pushed `ci/*` branch". `.github/workflows/tests.yml` becomes `.circleci/config.yml`. Keep historical rows in `implementation-decisions.md` and `conferencing-validation.md` unchanged (dated evidence).
- [ ] **Step 2: List the dead self-tests.** `tools/ci/test-fedora-digest.py` and `test-release-transaction.py:515,530` read missing `.github/workflows/*` files and are not run by CircleCI. List them under a "Follow-ups" heading in `current-state.md` instead of deleting them.
- [ ] **Step 3: Verify.** `git grep -n '\.github/workflows'` matches only historical docs, `dependabot.yml`, the two listed self-tests and the follow-up note.
- [ ] **Step 4: Commit** `docs: name CircleCI as the official check`.

### Task 11: Verify and hand off

- [ ] **Step 1: Push** the branch over SSH.
- [ ] **Step 2: Wait for CircleCI.** The pipeline is green: `ci-self-tests`, `wayland-tests`, and `build-flatpaks` with 75 SDK tests under `--exact`.
- [ ] **Step 3: Optional revert check** (the fix-test-map's "fails without the fix" proof): on a throwaway `ci/production-readiness-revert` branch, revert only the `src/` hunks of Tasks 2, 3, 6 and 7 and push. CircleCI shows exactly those tests failing. Delete the branch only with the owner's go-ahead.
- [ ] **Step 4: Whole-branch review** (qa-engineer and security-reviewer agents). Then hand back to the owner to land fast-forward on `main`.
