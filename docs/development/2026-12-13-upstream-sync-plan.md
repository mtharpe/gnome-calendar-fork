# Upstream sync through 9ba859ec Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Merge GNOME upstream `main` through `9ba859ec` (19 commits since `0737273f`) without losing fork behavior.

**Architecture:** One merge commit on a `ci/*` branch. Resolve the two content conflicts by taking upstream's widget ports and re-applying the fork's recurrence logic. Same pattern as `7edffba5` ("Merge upstream main through 0737273f").

**Tech Stack:** git, C/GObject, Blueprint, libadwaita.

**Spec:** `docs/development/2026-12-13-production-readiness-design.md` ("Upstream sync")

## Global Constraints

- New worktree `$HOME/src/github/mtharpe/gnome-calendar-upstream`, branch `ci/upstream-sync-9ba859ec` from current `main`. Never touch the main checkout.
- Fetch upstream into `refs/remotes/upstream/main` from `https://gitlab.gnome.org/GNOME/gnome-calendar.git`. Never add or push to an upstream remote.
- No local builds. CircleCI with production-readiness Task 1 (SDK suite on `ci/*`) is the check. Land that task first, or cherry-pick it onto this branch.
- Signed merge commit, no AI trailers. Push over SSH.
- "This and future" recurrence edits are a fork requirement (`CLAUDE.md`). Never drop them to resolve a conflict.

## Review Focus

1. **Custom recurrences (`GCAL_RECURRENCE_OTHER`)** must still hide the duration, count and until rows after the port to `AdwSpinRow` and `GcalDateChooserRow`.
2. **The until date and occurrence count of an existing series** must survive opening and saving an event unchanged (fork fix `b4c949b8`).
3. **The date-chooser `day-selected` signal is removed upstream** (`14c02f78`). No fork code may still connect to it.
4. **Month view touchpad change** (`c15c3189`) against the fork's 4 commits on `gcal-month-view.c`: month scrolling and event drag-and-drop keep working.
5. **New `GcalNotesRow`**: the event notes and description still round-trip for conference events (the fork writes join details into the description).

---

### Task 1: Merge and resolve

**Files:**
- Conflict: `src/gui/event-editor/gcal-schedule-section.c`, `src/gui/event-editor/gcal-date-chooser-row.c`
- Auto-merged, review: `src/gui/gcal-window.c`, `src/gui/gcal-window.blp`, `src/gui/views/gcal-month-view.c`, `src/gui/common/gcal-date-chooser.c`, `src/theme/style.css`, `src/gui/event-editor/meson.build`, `event-editor.gresource.xml`, `gcal-date-chooser-row.blp`
- Test: `tests/test-schedule-section.c` (or whichever existing test covers `GcalScheduleSection`; find it with `git grep -l schedule_section tests/`)

- [ ] **Step 1: Create the worktree.** Fetch upstream and run `git merge --no-ff -S upstream/main -m "Merge upstream main through 9ba859ec"`.
- [ ] **Step 2: Resolve `gcal-schedule-section.c`.** Keep upstream's `AdwSpinRow` (`dc5a9efc`) and `GcalDateChooserRow` (`9ba859ec`) widget handling. Re-apply the fork's `GCAL_RECURRENCE_OTHER` branch in `widget_state_from_values`, the `on_repeat_type_changed_cb` / `on_repeat_duration_changed_cb` handlers, and the `widget_state_free` lifecycle fixes from `0d98bbf1` and `c26e8237`, on top of the new widgets.
- [ ] **Step 3: Resolve `gcal-date-chooser-row.c`.** Take upstream's `notify::active-date` (`3c9aeb8d`), and keep the fork's lifecycle and SEQUENCE fixes (`0d98bbf1`, `1db9a631`).
- [ ] **Step 4: Check for removed signals.** `git grep -n 'day-selected' src tests` prints nothing.
- [ ] **Step 5: Add a regression test for Review Focus 1 and 2** in the schedule-section test, if one is missing:
  - `/schedule-section/custom-frequency-hides-limits`: an event with an RRULE the editor can't express (e.g. `FREQ=MONTHLY;BYDAY=2TU,4TU`) shows no duration, count or until rows after loading.
  - `/schedule-section/keeps-count-and-until`: loading and saving an event with `COUNT=5`, and another with `UNTIL`, leaves the RRULE byte-identical.
  If either needs a new meson test, raise `tools/ci/min-tests.txt`.
- [ ] **Step 6: Commit the merge** (amend only the uncommitted merge, before any push).
- [ ] **Step 7: Push and verify.** The CircleCI pipeline is green, including the Wayland suite (`event-popover`, `week-view-scroll`, `attendee-summary-row`) on weston and mutter.
- [ ] **Step 8: Review and hand back.** A ui-designer review of the event-editor diff, then hand back to the owner. Whichever of the two branches lands second is rebased onto `main` and re-verified before its fast-forward.
