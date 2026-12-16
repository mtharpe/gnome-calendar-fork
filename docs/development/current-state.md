# Conferencing: current state

This is the authoritative summary of how conferencing works in this fork today.
`implementation-decisions.md` and `conferencing-validation.md` are the dated
history it was distilled from: they are kept for evidence, but where they
disagree with this page, this page (and `AGENTS.md`) wins. Superseded rulings are
marked "Superseded" in those files and listed at the end of this page.

User-facing behaviour and limits: `custom-calendar.md`. Build profiles and
application IDs: `app-ids.md`. Release process: `release-gating.md`.

## Providers

| Provider | Sign-in | Created by | Status |
| --- | --- | --- | --- |
| Zoom | isolated website session (SSO supported), `zoom-web` | standalone meeting created before the calendar save | enabled; create, inspect, update, delete verified live 2026-11-08 |
| Google Meet | the calendar's GNOME Online Accounts sign-in | part of the real calendar event save (no auxiliary event) | enabled; verified live 2026-11-08 |
| Microsoft Teams | GNOME Online Accounts | part of the calendar event save | implemented, **disabled by default** until a live account check passes |

The build selects `conference_auth_mode=local`. Developer OAuth registrations
and administrator credentials are not prerequisites; the OAuth adapters exist
only behind `conference_auth_mode=oauth`.

## Identity and ownership

- A connection is identified by an immutable UUID, provider, issuer and
  subject. Email and display name are labels, never ownership evidence.
- Assignment to a calendar account is always explicit; signing in assigns
  nothing. Reconnect must present the original host/organization.
- Ownership records name the exact remote meeting (provider, subject, issuer,
  remote ID) and survive disconnect. Existing meetings are never taken over by
  URL.

## Crash-safe operations

Every write is a journaled operation (`gcal-conference-operation.c`,
`gcal-conference-store.c`). States: `PREPARED`, `CREATING`, `CREATE_UNKNOWN`,
`REMOTE_READY`, `SAVING`, `SAVE_UNKNOWN`, `COMMITTED`, `CLEANUP_PENDING`,
`DONE`, `NEEDS_ATTENTION`. Rules:

- The exact remote ID is journaled before EDS or cleanup is touched.
- A confirmed rejection (`AUTH_REQUIRED`, `INELIGIBLE`, `UNSUPPORTED`,
  `REMOTE_FAILURE`) ends the operation `DONE`. Anything possibly applied is an
  unknown outcome (`CREATE_UNKNOWN`, `SAVE_UNKNOWN`) and is reconciled by the
  original operation UUID, never retried as a fresh create.
- A cancelled unknown create is reconciled first when the provider can; a found
  meeting is deleted, a failed lookup keeps the operation pending. See
  `create-reconciliation.md`.
- Providers without create reconciliation need manual review; unknown schedule
  updates are never silently repeated.
- Explicit cleanup of an orphaned owned meeting needs user confirmation. An EDS
  `ObjectNotFound` can mean a failed remote load and never justifies automatic
  remote deletion.
- "This and future" edits are a split with frozen plans and their own journal;
  they are a requirement of this fork (see `AGENTS.md`/`CLAUDE.md`).

## Credentials and browser data

- OAuth-style tokens live in libsecret under the five attributes application,
  connection, provider, issuer, subject. Removal is idempotent and a failed
  purge leaves the identity disabled so Disconnect can be retried.
- Zoom's website session lives in `<root>/<connection uuid>/{data,cache}`,
  private directories (0700), one lease per UUID. Disconnect first persists the
  revocation, then clears website data **and removes the cookie database and the
  whole profile directory**; a failed removal is an error and leaves the
  identity disabled.
- Calendar does not save typed passwords, extend cookie lifetimes, spoof the user
  agent or relax TLS or the browser sandbox.
- Logging and error strings never carry tokens, cookies, join or calendar URLs,
  or backend message text. The web flow logs only HTTP status, error domain and
  code, and process-termination reason. Errors from a calendar backend are
  reduced to a fixed sentence.
- GVariant, libsoup and libsecret keep their own copies of tokens, which cannot
  be zeroed; Calendar zeroes only the buffers it owns.

## Verification

The CircleCI pipeline on a pushed `ci/*` branch is the official check (see
`AGENTS.md`). No local builds or tests on the development host. Live checks that
write to a real calendar need the account owner's approval each time and use
placeholders in anything committed. The nested-WebKit browser tests are skipped
in the SDK harness (exit 77, `expected-skips.txt`) where no portal exists.

## Superseded rulings

| Where | Ruling | Superseded by |
| --- | --- | --- |
| implementation-decisions.md, "Local website-session checkpoint" | No Zoom, Meet or Teams website adapter is implemented or enabled; hosting stays unavailable | Zoom (website) and Meet are implemented and enabled; Teams is implemented and disabled. See Providers. |
| conferencing-validation.md, "Local website-session infrastructure checkpoint" | "No provider website adapters are implemented or enabled" | Same. |
| conferencing-validation.md, "Zoom SSO and account-binding checkpoint" | Meeting creation, update and deletion remain unavailable | Verified live 2026-11-08; see Providers. |
| implementation-decisions.md rulings 1, 2 and conferencing-validation.md "Environment boundary" | Development only inside the Debian container, private GLib/GTK prefix | `AGENTS.md`: CI is the official check, the Sprite is for debugging, no local builds. |
| implementation-decisions.md ruling 41 | No GitHub CI workflow is enabled | `.circleci/config.yml` runs the tests; its `main`-only jobs publish the releases. |
| implementation-decisions.md ruling 19 | Zoom stays disabled unless a compiled public registration and a live-verification flag are present | Local-session mode needs neither. |
| implementation-decisions.md rulings 12, 17, 22-24 (OAuth-first design) | Provider OAuth registrations drive identity | Only under `conference_auth_mode=oauth`; default is local. |
| conferencing-validation.md checkpoints naming `org.gnome.Calendar.Devel` | Development app ID | `app-ids.md`: `io.github.mtharpe.gnome_calendar.Devel`. |
| conferencing-validation.md, "Removal and recovery checkpoint" | Disconnect clears website data | Also removes the cookie database and profile directory (this page). |
