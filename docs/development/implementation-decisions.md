# Implementation decisions and review record

> Historical record. The current state is in `current-state.md`; passages marked
> "Superseded" below no longer hold.

These decisions are recorded in execution order. The current user-facing limits
are summarized in `custom-calendar.md`.

## Rulings I made

1. Ruling (Superseded by AGENTS.md: work happens in ci/* worktrees): use the already separate upstream clone as the isolated checkout, without another linked worktree — approved plan explicitly specifies this — cost if wrong: no further isolation within the new fork.

2. Ruling (Superseded by AGENTS.md: CI is the official check, no local builds): user requires all development to stay inside the Debian container — host Flatpak build stopped with SIGINT; no app installed — host SDK route abandoned; build newer GTK/libadwaita in container-private prefix instead.

3. Task 2: Ruling: expose a pure ESource snapshot resolver alongside the registry wrapper — tests use real ESource objects without accessing user D-Bus accounts; same production resolution path — cost if wrong: additional small internal interface.

4. Task 1: Ruling: upstream uses g_set_date_time (introduced in GLib 2.90) despite declaring >=2.80 — private GLib2.90.1 built from verified official source, without altering system GLib — cost if wrong: baseline requires newer private runtime.

5. Task 1: Ruling: add tools/container-env.sh alongside validation documentation — reproducible environment and container guard cannot be conveyed by an ignored scratch file alone — cost if wrong: small additional developer helper to maintain.

6. Task 3: Ruling: public credential APIs take the immutable connection object (UUID/provider/subject/issuer) rather than independent key strings — prevents mismatched attribute construction — cost if wrong: callers depend on the existing connection type.

7. Task 3: Ruling: full disconnect/event ownership workflow checks belong to Task12, where that workflow is implemented; credential removal itself cannot access event/ownership storage — avoids testing an absent UI workflow; cost if wrong: integration issues remain gated on Task12 tests.

8. Task 4: Ruling: small ICS fixtures are inline in the test rather than separate data files — keeps three compact cases readable — no runtime behavior difference. Ownership authorization checks remain in Task7, not URI discovery.

9. Task 5: Ruling: separate GcalCalendarWriteBackend in src/core/gcal-calendar-write.[ch] from manager delegation — gives EDS completion/move/reconciliation one focused owner and an injectable boundary for later operation tests — cost if wrong: one internal GObject abstraction. Async APIs do not mutate UI default-calendar preferences; legacy wrappers preserve current behavior, and editor can update default after confirmed create.

10. Task 6: Ruling: add explicit store_list_all_connections for settings/reconnect instead of passing NULL to the account-filtered API — the existing API correctly rejects missing account keys, and reconnect must find unassigned identities — cost if wrong: one additional metadata model; event editor continues to use only filtered models. Reconnect test exposed the missing interface before commit.

11. Task 6: Ruling: transport retries zero requests automatically; parse and cap Retry-After at300 seconds for operation-layer scheduling — auth-code/refresh and meeting mutations may have side effects despite a lost response — cost if wrong: transient failures require explicit manager retry rather than transparent transport retry.

12. Task 6: Ruling: provider-specific identity metadata/registration is supplied by adapter registry in Tasks8–10; shared OAuth verifies the configured authenticated identity endpoint and immutable issuer/subject without parsing JWT claims — native protocol can be tested before registrations exist — cost if wrong: adapters remain disabled until identity and registration checks are implemented and live verified.

13. Task 7: Ruling: normalize complete libical snapshots for revision checks, retaining all revision fields — false conflicts are safer than overwriting a server edit; uncertain EDS saves that normalize differently remain visible and never authorize deletion — cost if wrong: some backends may need additional reconciliation-specific normalization after interoperability tests.

14. Task 7: Ruling: ordinary same-calendar occurrence edits preserve series ownership and skip remote provider updates; conference mutations remain series-only — preserves existing recurrence editing without requiring conference sign-in — cost if wrong: occurrence time changes intentionally do not alter the shared remote series schedule.

15. Task 7: Ruling: Undo integration is verified in Task13 when window deletion paths are connected; manager currently cannot delete anything until explicitly invoked and EDS confirms — avoids a test of an unconnected UI — cost if wrong: UI wiring remains a later required gate.

16. Task 7: Ruling: operation internals retain original intent separately from provider-enriched desired ICS and reject changed intents while an earlier outcome is pending — prevents claiming a changed edit was saved merely because an older operation committed — cost if wrong: users must resolve the pending operation before changing the same event.

17. Task 8: Ruling: add shared auth-http helper and an explicit new_full registration constructor accepting the OAuth coordinator — adapters must load only the immutable identity secret and refresh through the already verified OAuth path, not create their own credential store — cost if wrong: small internal constructor/helper API beyond the original two-argument convenience constructor.

18. Task 8: Ruling: expose Task4 URI validation as a shared pure function rather than duplicate domain/host-token checks in provider adapters — prevents invitations and provider resource validation diverging — cost if wrong: one additional internal event API.

19. Task 8: Ruling (Superseded: local-session mode needs no registration): Zoom capability stays disabled unless compiled public registration and explicit live-verification flag are present; transport fixtures supply their own registration metadata — no real registrations/accounts have been supplied — cost if wrong: live support remains gated despite passing protocol fixtures.

20. Task 8: Ruling: Zoom recurring series use documented type3 unscheduled meetings, while EDS alone schedules occurrences; support remains live gated — avoids inventing a fixed-recurrence mapping or duplicate provider invitations — cost if wrong: type3 availability/link lifetime may restrict recurring support after live validation.

21. Task 8: Ruling: provider error contract explicitly distinguishes confirmed rejection from possibly applied mutation; manager releases only confirmed-rejection operations for a safe later Save — otherwise a revoked login would be trapped as an unknown create forever — cost if wrong: all adapters must classify uncertain transport/5xx/malformed-success responses as UNKNOWN_OUTCOME. Regression covers known auth rejection vs unknown create.

22. Task 10: Ruling: verify Microsoft user via authenticated Graph /me and tenant via /organization using existing User.Read permission, then bind both immutable IDs; empty tenant option allows organizations with optional UUID restriction — documented Graph User.Read exposes organization id even to ordinary User role, and personal accounts are unsupported — cost if wrong: tenant policy may block identity verification and must remain an explicit eligibility error, never fall back to unsigned claims.

23. Task 10: Ruling: use documented Graph /me/onlineMeetings/createOrGet with original operation UUID as externalId and original persisted timed intent for reconciliation — Graph defines identity by tenant+user+externalId, enabling safe original-operation retry rather than new UUID creation — cost if wrong: a lost first request can be created once during reconciliation and then cancelled/cleaned under that same operation; live behavior remains gated.

24. Task 10: Ruling: Teams recurring creation stays unsupported until link-expiration policy and recurrence mapping are verified; no SERIES_LINK capability advertised — request contract only carries one interval, and extending a series by assumption would misrepresent validity — cost if wrong: initial Teams support covers timed non-recurring meetings; ordinary calendar recurrence editing remains available.

25. Task 11: Ruling: hosted UI-design workflows stopped after CLI preflight found missing sign-in and inaccessible auth/config; continue the authorized native GTK/Adwaita implementation using existing Calendar controls, with local GTK/render verification — third-party hosted sign-in is not required for the requested first-party application and host browser use is forbidden — cost if wrong: no hosted-canvas visual review; document actual native review evidence instead. Required design skill files were read; tools were installed/run only inside container.

26. Task 11: Ruling: declare concrete event-editor Blueprint outputs instead of a directory output — GTK test exposed stale generated resources after a Blueprint edit — cost if wrong: Meson must retain the per-file output list when new templates are added (derived automatically from inputs).

27. Task 11: Ruling: use an Adwaita window in real-dialog fixtures and disable cursor blink/animations for deterministic headless lifecycle checks — upstream standalone fallback dialog reuse crashed with a plain GtkWindow, while the application uses Adwaita windows; no host window/session is used — cost if wrong: plain GtkWindow fallback reuse is outside the app fixture's coverage.

28. Task 11: Ruling: preflight explicit imported-link replacement before remote creation, preserving ordinary pasted notes and rejecting modified generated blocks — prevents a newly created remote resource from being stranded by a predictable ICS conflict — cost if wrong: ambiguous imported CONFERENCE properties need manual review.

29. Task 12: Ruling: schema3 retains disconnected identities in a dedicated table while atomically clearing assignments/defaults, before secure credential purge — ownership must survive disconnect and a failed purge must remain disabled across restart — cost if wrong: reconnect explicitly requires account re-assignment; no metadata or host identity is silently deleted.

30. Task 12: Ruling: serialize disconnect with OAuth reconnect/refresh using the same connection lock, and finish an initiated keyring purge despite widget cancellation — avoids delayed token rotation resurrecting credentials after disconnect — cost if wrong: busy identity must finish/cancel sign-in before retrying disconnect.

31. Task 12: Ruling: emit store changes after all cached models refresh; coalesce Settings row rebuilds on the next main-loop idle — real GTK switch test reproduced destruction of its notifying switch during synchronous model rebuild; fixed by deferred refresh — cost if wrong: visible assignments update on the next main-loop iteration, while database state updates immediately.

32. Task 13: Ruling: add a small GcalEventRemoval object for the actual toast/Undo dispatch boundary — provides a testable staged/undone/committed lifecycle and retains asynchronous work independently of the window — cost if wrong: one small core helper; ordinary events use the same confirmed-write path. No writes occur before commit.

33. Task 13: Ruling: persist an optional resume_state on attention records; older attention records without this checkpoint require manual review — inferring a previous side-effect boundary could duplicate a remote or calendar create — cost if wrong: older development journals cannot automatically retry ambiguous work.

34. Task 13: Ruling: explicit retry targets one original operation and can resume only its saved snapshot/resource/request; unknown create/save outcomes are reconciled, never retried as fresh creates — cost if wrong: services without safe reconciliation remain visibly pending for manual review. Unknown remote schedule updates remain conservative rather than silently repeated.

35. Task 13: Ruling: resolving whole-series deletion from an occurrence first loads the exact master; occurrence-only deletion keeps shared ownership — failing test exposed skipped series ownership cleanup when a recurrence ID was passed with ALL — cost if wrong: an extra asynchronous master lookup before series deletion.

36. Task 14: Ruling: reject cross-calendar moves of recurring events until full master/exception transfer is implemented — a single-component move cannot guarantee preservation of detached exceptions — cost if wrong: recurring moves are unavailable in this development build; ordinary recurrence editing and occurrence/series deletion remain supported.

37. Task 14: Ruling: join through the system URI launcher rather than port old Chrome-profile routing — conference identity authorization stays with explicit OAuth connections, browser profiles are not inferred from calendar email — cost if wrong: users choose their browser session/profile when joining.

38. Task 14: Ruling: private mount namespace supplies an ordinary resolver copy when the container manager exposes /etc/resolv.conf as an unlinked inode — native nested Flatpak failed to bind the original; syscall tracing also identified inaccessible /dev nodes, fixed with private /dev — cost if wrong: this helper depends on unprivileged user/mount namespaces; neither host nor container /etc is modified. Native SDK CLI now runs with no desktop bus/display and private workspace state.

39. Task 14: Ruling: use SDK Broadway for headless GTK tests because the pinned GNOME51 SDK lacks Xvfb — native container verification continues to use Xvfb, SDK verification uses a private GTK Broadway daemon with no browser — cost if wrong: the display backends differ and must both pass their actual test suites.

40. Task 14: Ruling: retain only narrow declined-reminder lookup/identity helpers from the old invitations framework; use the native conference public-link parser — avoids importing unrelated old mail/RSVP/Zoom-account functionality into upstream — cost if wrong: unrelated old custom features remain only in the preserved older repository, not this conferencing fork.

41. Task 14: Ruling (Superseded: tests.yml and release.yml exist): no GitHub CI workflow is enabled in this change — container-local SDK/native verification is available and remote CI execution/publishing is outside the current container-only development instruction — cost if wrong: automated remote checks must be set up separately.

## Final independent review

- Final: fixed canonical fallback Join selecting a preserved old notes URL — /conferencing/event/external-replacement strips CONFERENCE and verifies event/component extraction RED→GREEN, suite26/26.

- Final: fixed removal bypassing unresolved destination aliases and related series operations — /conference-operation/remove-pending-destination reproduced a partial move with replacement/new server UID RED→GREEN; added master/occurrence overlap cases; suite26/26. Exact original keys were already protected by SQLite's active-operation unique index, but aliases and recurrence relationships required the explicit interlock shared by save/removal.

## Deferred minors

None were reported by the final independent reviewer. Live registration, calendar
backend, Secret Service/browser integration and Shell session validation remain
external prerequisites, not verified minor fixes. No production-readiness claim.

## Local website-session checkpoint (2026-11-06)

This revision follows the local-session design, not the original OAuth default.
The full hosting feature is unfinished: no authenticated provider test accounts
are available, and no Zoom/Meet/Teams website adapter is implemented or enabled.
(Superseded: Zoom and Meet are implemented and enabled, Teams is implemented and
disabled; see `current-state.md`.)

1. Enable website adapters only against observed stable identity, scheduling and
   calendar-sync contracts. The old global Zoom session and meeting-number-only
   ownership cannot satisfy account isolation; synthetic responses cannot prove
   live authorization or no-duplicate-invite behavior. Cost: hosting stays
   unavailable until authenticated discovery and implementation are possible.
2. Continue offline infrastructure after the user reported no test accounts,
   retaining explicit unavailable services rather than inventing identity fields.
   Cost: this checkpoint is not feature completion or production readiness.
3. Execute adapter code in an isolated JavaScript world. Cost: the legacy Zoom
   main-world XHR hook cannot be copied into this runner; any such bridge needs
   its own design and tests against actual website behavior.
4. Disable service activation on test D-Bus sessions. Real WebKit ignored GTK's
   no-portals setting and activated portals on its private bus. Cost: activated
   desktop-service integration remains outside the isolated suite.
5. Treat actual provider identity and calendar-copy suppression as mandatory
   unfinished work, even though the checkpoint review cannot assess absent code.
   Cost: incorrect later activation could affect another account or duplicate
   calendar events, so no local provider may be enabled from these tests alone.
6. Generic native/SDK tests do not establish real sign-in or provider rendering
   compatibility. Cost: authenticated testing may require a different supported
   browser approach for a service.
7. Host desktop integration and deployment remain outside authorization. Cost:
   actual host-session reminder behavior and deployment remain unverified.
8. Independent review inspected code but did not execute tests; author-run logs
   provide execution evidence. Cost: independent inspection is not independent
   test execution.

The independent checkpoint review reported two important findings, both reproduced
with failing regression tests and fixed:

- Timed-out JavaScript could continue after the session lease was released.
  Every flow now has its own WebContext/process group, terminated before releasing
  its lease. A retained async result cannot keep a delayed submission alive.
- Symlink aliases in parent storage paths could create two managers for the same
  physical cookie jar. Resolve the physical root before sharing the manager/lease.

No minor findings were deferred. The execution ledger is retained because provider
implementation and authenticated testing are unfinished.
9. Explicitly skip only the portal-dependent SDK WebFlow target with exit 77.
   The isolated SDK has no Flatpak portal, while native container tests run all
   real sandboxed browser cases. Cost: packaged browser integration is not yet
   verified; do not interpret 27 SDK passes plus one skip as 28 browser-capable
   passes or enable website adapters from it.

## Production-readiness task 4 (2026-12-13)

`gcal_conference_split_action_parse` is the one checked reader of a split
journal action (`a{sv}`, exactly eight keys). Validation and every manager site
use it. Its strings are borrowed from the action variant, so callers keep that
variant alive for as long as they use the result. The rid/mod pairing stays in
`gcal_conference_operation_validate_split`, because it is a cross-key rule, not
a key check. A manager site that cannot parse the action it needs marks the
operation `NEEDS_ATTENTION` with `GCAL_CONFERENCE_ERROR_STORAGE`; helpers
without a task either skip that action or return FALSE to a caller that stops.
Valid journals behave as before.

## Range-tree query pruning (2026-12-13)

The pruned range-tree queries (`get_data_at_range`, `has_entries_at_range`,
`count_entries_at_range`) must return exactly what an unfiltered in-order walk
filtered by `gcal_range_calculate_overlap` returns; pruning is only an
optimization.

- The subtree-max and in-order stop bounds use strict comparisons. A range whose
  end equals `query_start` (a zero-length range at exactly `query_start`) or
  whose start equals `query_end` still overlaps by
  `gcal_range_calculate_overlap`, so the boundary node is visited and left to
  the gather function. This restores the week-view case where a zero-duration
  event and a second event at the same instant need separate columns.
- `gcal_range_compare` and `gcal_range_calculate_overlap` order any pair
  involving a `GCAL_RANGE_DATE_ONLY` range by date stamps, while the cached
  subtree maximum and the in-order stop compare `GDateTime` instants. The two
  only agree for a tree that holds no `GCAL_RANGE_DATE_ONLY` range and is
  queried by a `GCAL_RANGE_DEFAULT` range. `GcalRangeTree` marks a tree
  "has date-only" on the first such insert (sticky, never cleared) and every
  other combination falls back to the full in-order walk. The only mixed tree in
  the code base is the date chooser's, and its queries are one day at a time, so
  the lost pruning is negligible.
- The gather functions stop early on `GCAL_RANGE_AFTER` only when the pruned
  walk is in use; on the full walk a position is not necessarily monotonic, so
  the walk continues. This keeps the fallback identical to a plain filtered
  scan.
- Tests: `/range-tree/zero-length-overlap` is the fails-without-the-fix guard
  for the strict bounds; `/range-tree/date-only-matches-brute-force` includes a
  deterministic cross-zone case (UTC all-day event, +14:00 timed event, +05:00
  query) that the instant-based stop used to skip, plus churn over DATE_ONLY and
  mixed trees in a non-UTC zone. The churn's mixed generator keeps timed ranges
  within one local day so a timed range never shares its date-stamp key with a
  whole-day DATE_ONLY range; ranges that compare equal share a node, which is
  only sound when they are interchangeable.
