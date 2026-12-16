# Fix to regression test map

Every fix ships with a regression test that fails without it (`AGENTS.md`).
This maps the `fix(...)` commits since #38 (`git log --no-merges`, 2026-12-06)
to the test that guards each. Test paths are under `tests/` unless they start
with `tools/`. "Same commit" means the fix and its test landed together; a test
named from another commit of the same ticket was added just before or after.

How this was judged: by reading each fix's diff and the tests of its ticket, not
by reverting the fix and running the test. Nobody runs the host's suites (no local
builds), so "fails without the fix" is the reviewer's reading until a revert run
on a `ci/*` branch confirms it. Rows marked **GAP** have no test of their own.

Where a test runs: all of them run in the `sdk-tests` job, except
the `wayland` suite (`event-popover`, `week-view-scroll`,
`attendee-summary-row`), which needs a real GTK backend and runs in the
`wayland-tests` job (see `tools/ci/wayland-tests.txt`).

| Fix | Ticket | Guarding test |
| --- | --- | --- |
| clear `date-time-chooser` from `known-failures.txt` by synchronizing its Wayland map/paint/popdown lifecycle and running the `wayland` suite sequentially | backlog 2026-12-16 (main job 164: Weston 15 segfaulted at case 14 when non-blocking loop drain let `gtk_popover_popup` run before toplevel configure) | `tests/test-date-time-chooser.c` (`wait_for_mapped` + `wait_for_paints`) and `tools/ci/run-wayland-tests.sh` (`--num-processes=1`) under headless weston and mutter in `wayland-tests`; `tools/ci/known-failures.txt` empty; sdk `min-tests.txt` 77 → 76 (wayland suite 4 → 5) |
| port `fedora-digest.py` to `.circleci/config.yml` and wire `test-fedora-digest.py` + `test-release-transaction.py` into `ci-self-tests` | backlog 2026-12-16 | `tools/ci/test-fedora-digest.py` (`test_repository_pins_agree`, `test_mismatch_is_detected`) and `tools/ci/test-release-transaction.py` in `.circleci/config.yml` `ci-self-tests` |
| a9dd4c41 range tree keeps subtree max correct and prunes queries | review 2026-12-13 | `test-range-tree.c` `/range-tree/invariants-after-churn`, `/range-tree/query-matches-brute-force` (same commit) |
| bbe7007f range-tree pruning never skips a range the overlap check counts | review 2026-12-13 | `test-range-tree.c` `/range-tree/zero-length-overlap`, `/range-tree/date-only-matches-brute-force` (same commit) |
| 0c5a734a stub vfunc through the parent class; private-parent check moved to gio-only code | review 2026-12-13 | build fixes: `test-calendar-read-only.c` and `test-conference-split-store.c` fail to compile without them |
| 9eda6bfb is_read_only fails closed without a client | review 2026-12-13 | `test-calendar-read-only.c` (same commit) |
| b00ce546 parse journal split actions in one checked place | #76 | `test-conference-operation.c` `/conference-operation/split-action/parse-*` (same commit; closes the be476180 gap) |
| f0789431 SQLite defensive mode and private storage parent | review 2026-12-13 | `test-conference-accounts.c` `/conference-accounts/store/*`, `test-conference-web-sessions.c` `/conference-web-sessions/rejects-shared-parent` (same commit) |
| 0cb74fd6 bound response header count and size | review 2026-12-13 | `test-conference-http.c` (same commit) |
| e37fb3b9 pass Zoom page arguments through JSON.parse | review 2026-12-13 | `test-conference-zoom-script.c` (same commit) |
| e1a3bab9 detect CircleCI tokens in the secrets scan | review 2026-12-13 | `tools/ci/test-scan-secrets.py` `test_detects_circleci_token`, `test_badge_exception_is_narrow` (same commit) |
| range tree: an unpruned walk skips, never counts, a range after the query | CI 2026-12-14 | `test-range-tree.c` `/range-tree/date-only-matches-brute-force` (failed in CircleCI on 208ca224: counted 2, expected 1) |
| notes row measures the largest of its stacked children | CI 2026-12-14 | `conference-meet-chain` and `conference-editor` (aborted in CircleCI on 208ca224: edit icon allocated below its 16 px minimum) |
| notes row measures unconstrained at a zero height for width | CI 2026-12-14 | `conference-editor` (aborted in CircleCI on 5aa4410b: a title label measured for width of 0 needs 9 px of height) |
| sign every published Flatpak ref, refuse to publish an unsigned one | owner report 2026-12-14 (`appstream2/x86_64`: no signatures found) | `tools/ci/test-flatpak-pages.py` `test_signed_build_signs_and_verifies_every_ref` (same commit) |
| until row commits on Save; NULL-source read-only guard; notes-row leaks and NULL text | review 2026-12-14 | `/schedule-section/commits-until-without-focus-change`; the rest correct by inspection, recorded in the plan ledger |
| a series-wide reply with no stored master answers the stored occurrences | owner report 2026-12-14 (inbox decline of a single-occurrence invitation: "reply couldn't be saved") | `test-event-reply.c` `/event-reply/series-all-without-master` (same commit) |
| stack label measures its inner label at no less than its minimum height | CI 2026-12-14 (conference-editor aborted on 0dc90fe6 and 3a6c7a57: the repeat row's label measured for width of 0 needs 9 px of height) | `test-stack-label.c` `/stack-label/allocate-at-zero-height` (same commit); the editor flow is guarded by `conference-editor` `/conference-editor/detached-to-none-scope` |
| conference-editor runs under a real compositor, not Broadway | CI 2026-12-14 (aborted at a different subtest on separate runs of 0dc90fe6 and 9db73eee, passed on others; a wrapped `gtk_widget_measure` saw no zero-height call from the binary) | `tests/meson.build` `suite: 'wayland'` and `tools/ci/wayland-tests.txt`; sdk `min-tests.txt` 77 → 76 (wayland suite 3 → 4) |
| conference-editor tolerates GTK's zero-height label width probe | CI 2026-12-14 (the same abort under weston and mutter; no measure of ours asks a label for its width at a height of 0) | the test's log handler reports `Trying to measure GtkLabel … for width of 0` and keeps every other warning fatal; follow-up: name the widget inside libadwaita that probes this way |
| b49483e7 find release drafts in the release list | #85 | `tools/ci/test-release-transaction.py` (same commit) |
| d185e3a9 one-off conflict sentence, caller errors, calendar sentence | #77 | `test-conference-calendar-payload.c`, `test-conference-editor.c`, `test-conference-series-manager.c` (same commit) |
| 5df072c4 a Meet occurrence update names the payload check it refused | #77 | `test-conference-meet-chain.c` (same commit) |
| 103d4069 typographic apostrophes in reply failure, whole organizer sentences | #77 | `test-conference-editor.c`, `test-event-popover.c` (same commit; popover case runs in the Wayland job) |
| dc72bef8 Meet, Teams and Zoom split refusals end refused and named | #77 | `test-conference-refusal.c`, `test-conference-fused-save.c`, `test-conference-meet-chain.c`, `test-conference-series-manager.c` (same commit) |
| 41878609 carry an edit made elsewhere into Google's future series | #79 | `test-conference-meet-chain.c` `/meet-chain/split/carry` and `/meet-chain/retry/split-carry` (0cc6cb03, the next commit of the ticket) |
| 9a4bbdde journal a refused split as one cancelled before its plan | #67 | `test-conference-meet-chain.c` `/meet-chain/split/refused` (same commit) |
| f18e1bf0 a split the Meet adapter refuses is not saved, not unconfirmed | #67 | `test-conference-meet-chain.c` `/meet-chain/split/insert-refused`, `/meet-chain/split/insert-unknown` (cbb937bd, 7f1d1fb5) |
| 31bf97c7 change a moved meeting of the future series through the Calendar API | #76 | `test-conference-meet-chain.c`, `test-conference-series-manager.c` (same commit) |
| 4be974fe refuse a floating occurrence, check a day around a missing one | #76 | `test-conference-meet-chain.c` `/meet-chain/occurrence/floating`, `/meet-chain/occurrence/near`, `/meet-chain/occurrence/gone` (same commit) |
| be476180 read split action fields through one checked helper | #76 | **GAP**: a refactor with no test of its own. Its behaviour (a damaged action refuses the split) is covered by `test-conference-split-store.c` `/split-store/invalid-plan/*` and, since this map, `/split-store/malformed-sets/*`, but no case reads a bad field through the manager helper itself. |
| fdae9572 find the scheduler module after Zoom renames it | #71 | `test-conference-zoom-web-protocol.js` and `test-conference-zoom-web.c` (same commit) |
| df33a097, 7def59d0 word / point a refused Meet series scope | #66 | `test-conference-meet-chain.c` `/meet-chain/scope/this-or-all-events` (same commits; b3492bb1 follows) |
| c9b04f19 announce the save banner, say "not saved" once, clear on retry | #66 | `test-conference-editor.c` (same commit; `gtk_accessible_announce` is wrapped in that test only, d2bb8bda) |
| 81de507e Meet series follow-ups from the #68 review | #69 | `test-conference-series-manager.c` fused split cancels its old override (cdeff426) and `test-conference-meet-chain.c` renamed/missing occurrences (5a359dc8) |
| 3ef28d39, 3881d286, 7b5b60cf place the event detail inside the window | #62 | `test-event-popover.c` `/event-popover/edge-*` and `/event-popover/full-popover-bounded` (790d1a0a, 9eef99ac, 081ccf67); Wayland job, under weston and mutter |
| c0819f66 tell Meet guests when one meeting, or the rest, is removed | #68 | `test-conference-meet-chain.c` `/meet-chain/remove/*` (f0392b8e) |
| 4a88fbd0 shorten and delete an owned Meet series through the Calendar API | #68 | `test-conference-meet-chain.c` `/meet-chain/count/*`, `/meet-chain/until/*`, `/meet-chain/retry/*` and `test-conference-series-manager.c` (924609e5) |
| 45cfbbb1 re-pin Zoom's scheduler module | #59 | `test-conference-zoom-web-protocol.js` (same commit) |
| adb05607, 93190811, 776e1325, 7c9a6d76 Meet room property and invitation route | #65 | `test-conference-meet-chain.c` `/meet-chain/insert/properties`, `/meet-chain/scope/own-room` (93c1f9b0, 38f922cc) |
| f4b43607 say up front that an all-day event cannot have a service | #64 | `test-conference-editor.c` `/conference-editor/all-day-service-hint` (same commit) |
| ffdbcb9d say when a save did not happen | #64 | `test-conference-editor.c` (same commit) |
| 21006c8b say only that Zoom's scheduling component failed | none | `test-conference-editor.c`, `test-conference-refusal.c`, `test-conference-zoom-web.c` (same commit) |
| 67102468 require online save and honor pending RSVP | #60 | `test-event-reply.c` `/event-reply/offline-reply-not-saved`, `/event-reply/pending-rsvp-is-answered` (a7099d32, 36d9f621); `test-event-popover.c` pending case (Wayland job) |
| 7f1ad895 probe the Zoom profile before the full page load | none | `test-conference-web-flow.c` (same commit) |
| 1e7aea56 correct release workflow YAML | none | **GAP**: a workflow syntax fix. Guarded only by the Release workflow itself parsing; `tools/ci/test-release-transaction.py` covers the gates, not the YAML. |
| 98d144b8 review follow-ups after #57 | #57 | `test-conference-editor.c`, `test-conference-operation.c`, `test-conference-series-manager.c`, `test-conference-settings.c` (same commit) |
| 6ed67ea9 Sprite argument-file option validation | #56 | `tools/ci/test-bwrap-wrap.py` (same commit) |
| bc3c1539 occurrence removal recovery | #38 | `test-conference-calendar-write.c`, `test-conference-operation.c`, `test-conference-settings.c` (same commit) |
| c0ebc698 today styling after midnight | #55 | `test-week-grid.c`, `test-week-header.c` `/week-header/day-change-moves-today` (same commit; week-grid and week-header run in the SDK job) |
| 60c3091b wait for a reconnect before refusing an online-only write | #49 | `test-conference-calendar-write.c` `/calendar-write/online/*` (493e96be) |
| efd3c65a escape the search text in the EDS query | none | `test-search-button.c` `/search-button/query-escapes-text` |
| 753fe313 escape search terms in the EDS query (shell search) | none | `test-shell-search-provider.c` `/shell-search-provider/search-escapes-quotes` |
| 6827a4d9 answer a superseded shell search | none | `test-shell-search-provider.c` `/shell-search-provider/superseded-search-is-answered` |
| a8a7b7e9 re-zone a split's new UTC series only by proof | #47 | `test-conference-calendar-write.c` `/calendar-write/reconnect/rezone-by-uid-written`, `test-event-save.c` `/event-save/rezone-left/*` (1909e9e0) |
| 74b9ccff end a server-calendar split Undo instead of sticking | #45 | `test-conference-series-manager.c` `/series-manager/choice/undo-*` (the `split_future_removed` assertions) |
| edf8fc15, 5cd7a991, 0572aa3c split confirmation in Settings | none | `test-conference-settings.c` (same commits) |
| c446e1cd a recurrence question answers when its window goes | none | `test-utils.c` `/utils/recurrence-dialog/answers-when-*` (same commit) |

## Gaps

- **be476180** (#76): refactor with no dedicated test; a damaged split action
  field is covered through the journal store, not through the manager helper.
- **1e7aea56**: workflow YAML fix; nothing but the workflow run guards it.

Small tests added with this map (all in existing binaries, so `min-tests.txt`
stays 76):

- `test-conference-event.c`: managed-block byte offsets across multibyte and CRLF
  notes and a megabyte either side (`/conferencing/event/offsets/*`), refusal of
  damaged, ambiguous, 20,000-heading and 100,000-character-link descriptions
  (`/conferencing/event/damaged/*`), and lookalike headings that stay ordinary
  notes (`/conferencing/event/lookalike/*`).
- `test-conference-split-store.c`: the journal refuses garbage, an oversized
  garbage set, a missing UID, duplicate meetings, two UIDs, an EXRULE, an override
  without master, a foreign past UID and 4097 actions
  (`/split-store/malformed-sets/*`).
- `test-conference-series-split.c`: a split across the New York fall-back with an
  EXDATE, a move to another zone, an all-day series with EXDATE and RDATE, and UTC
  RDATE/EXDATE on a zoned series (`/series-split/fall-back-with-exdate` and
  siblings).
- `test-event-reply.c`: replies on each half of a split series, one meeting then
  all, a 3000-attendee list, and damaged attendee lines
  (`/event-reply/split-series-*`, `/event-reply/oversized-attendee-list`,
  `/event-reply/damaged-attendee-lines`).

Not covered by a test, by design: the ICS parsing helpers in
`src/conferencing/gcal-conference-manager.c` (`split_parse_set`, `split_fields`)
are `static` and run only on a restored journal. The journal store validates every
set before it is saved and when it is loaded
(`gcal_conference_operation_validate_split`), so the negative inputs are tested at
that gate (`/split-store/malformed-sets/*`) instead of through the manager.
