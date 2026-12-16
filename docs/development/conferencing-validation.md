# Conferencing development validation

> Historical record. The current state is in `current-state.md`; passages marked
> "Superseded" below no longer hold.

## Daily-driver work in progress — 2026-11-09

The audit below describes the installed preview. New container source now has
participant composition, verified invitation routing, recurring conferencing,
shutdown-safe write tracking and explicit recorded-Zoom cleanup. These additions
have not been deployed or live verified. The integrated native checkpoint passed
35 targets, with six package tests and four Zoom diagnostic safety tests passing;
subsequent master-staging tests also pass. Final integration and SDK checks must
be repeated after remaining fixes. Teams stays disabled.

The user confirmed that Testing disappeared from Calendar while its recorded
Zoom meeting remained. No removal operation was recorded, so the original bypass
is not explained. Regression fixes cover queued Undo notices, explicit Quit
during writes and reporting pending remote cleanup. Recovery of an orphaned owned
Zoom meeting requires explicit confirmation; EDS ObjectNotFound can also indicate
a failed remote load and never justifies automatic remote deletion by itself.

Release acceptance includes actual received invitation formatting, update and
cancellation in a controlled test mailbox: calendar MIME/iTIP method, stable UID,
revision, organizer/attendees, time zone, recurrence and clickable conference URL.
Sender API success does not prove delivery or recipient rendering. Live fixtures
still need explicit approval and must use exact disposable event identities.

### Current candidate and live acceptance progress

Source checkpoint: `7a170e26`. Native 35/35 targets pass; SDK 33 pass with two
explicit nested browser-portal skips. All 247 available compiled C/header/
Blueprint source files in the SDK debug snapshot match current source. Combined
candidate package digests and all four embedded reminder assets match source.
Candidate app commit: `6c0343606bc691ca6f745132d6bdfa383079c24ceb21302d359593502bc72883`.
Candidate archive SHA-256:
`b0a96706008f3be4106fee94382afc144723a3f1aea764f7a25992c19855c328`.
Package: `dist/calendar-conferencing-2026-11-09-daily-driver-candidate/`.
The combined candidate is installed on the desktop as `org.gnome.Calendar.Devel`;
installed commit matches in full and the running Flatpak commit prefix matches.
Main `org.gnome.Calendar` remains separate. Reminder files are version 2, while
the running Shell reports version 1; normal logout/login is still required.

The user explicitly approved one staged recurring Meet invitation fixture. Normal
organizer identity and calendar eligibility passed in a fresh private container
session. Creation succeeded and its actual message arrived in the test
recipient mailbox. Received MIME contains `text/calendar; method=REQUEST`,
SEQUENCE 0, the correct organizer/sole attendee, UTC start/end, weekly COUNT=2,
and a public Meet link. Unicode/multiline notes and HTML RSVP controls survived.
The user confirmed the invitation displays correctly. The mail service's
unfamiliar-sender notice prevents automatic calendar insertion; no sender-trust
setting was changed.

The authorized title/time update succeeded on the exact same event. Its actual
received calendar attachment retains the UID, raises SEQUENCE to 1, moves the
meeting to the requested new time, retains both weekly occurrences and the
Meet link. The user confirmed the update displays correctly. Exact-series
deletion was confirmed and the cancellation arrived in the test mailbox with
METHOD CANCEL, STATUS CANCELLED, the same UID, SEQUENCE 2 and no instance
RECURRENCE-ID. The user confirmed cancellation displays correctly. The approved fixture is cleaned up.
The separately approved recurring Zoom CLASSIC fixture also passed live creation,
title-update save, exact ownership/scope inspections and confirmed exact-meeting
deletion through the normal isolated SSO session. No Calendar event or attendees
were created by that fixture. Its returned public resource confirms scope and
ownership; the remote title was not independently rendered in a browser.
Ordinary EDS invitation delivery, the complete installed-app Zoom delete path,
and loaded reminder checks remain outstanding. This does not establish every
client/account combination.

Final installed-app fixture requested: a weekly Zoom invitation from a test
organizer calendar to the same test recipient mailbox. The user creates it
through the normal editor, then update/cancellation and exact remote cleanup
will be checked. It has not yet been confirmed saved.

## Readiness audit — 2026-11-09

**Decision: not ready as a complete daily-use meeting/invitation scheduler.**
The optional conferencing flow works, but passing automated targets and a saved
Zoom event do not establish end-to-end invitation delivery or every calendar's
compatibility. Older checkpoints below are historical; the development app has
since been explicitly authorized for installation and updated on the desktop.
All development and test execution remain inside the container.

| Area | Evidence | Remaining limit |
| --- | --- | --- |
| Zoom | Earlier normal SSO and real zero-attendee create/inspect/update/delete; user now confirmed a saved Calendar event, link and Join display | Invitation delivery and each other calendar account have not been live tested; adapter depends on Zoom's website scheduler contract |
| Google Meet | Earlier real Google-calendar zero-attendee create/inspect/update/delete; current identity is connected | Full installed-app UI lifecycle and attendee invitation delivery have not been live verified |
| Microsoft Teams | Calendar API and immutable identity fixtures pass; hosting flag remains false | No eligible Microsoft 365 account; no live verification |
| Calendar backends | Installed registry reports ten CalDAV sources, one local source and one contacts source across six roots; account selection/binding/write/recovery fixtures pass | No complete live create/edit/delete/invitation matrix for all connected accounts or servers |
| Event UI | User confirmed saved Zoom preview; account labels, opt-in Add/default/Remove, selection changes and saved preview regressions pass | New events cannot compose invitees; attendee UI only displays existing organizer/participant data |
| Reminder extension | Bundle assets match source; installed version 2 files verified | Shell reports version 1 ACTIVE, so the installed update is not loaded; actual version 2 snooze/session behavior remains unverified |

Independent review found the invitation-composition gap important: ordinary new
events have no organizer, which hides the attendees section; that section has no
email-entry/add-participant control anyway. Conference creation alone therefore
does not constitute a complete meeting invitation workflow. The reviewer ran the
editor, Settings and utility targets independently: **3/3 passed**. This was a
focused working-tree review, not a fresh security audit of every provider module.

Fresh audit verification:

- Native **35/35 targets passed**, zero skips/failures/timeouts. The browser
  timeout multiplier was 2 to accommodate sandboxed WebKit startup under load.
- Latest matching SDK build: **33 passed, zero failures, two explicit nested
  browser-portal skips**. Both browser targets pass in the native suite.
- Combined package/installer tests **6/6**; Zoom lifecycle-tool safety tests
  **4/4**; Calendar lifecycle diagnostic snapshot/resource self-test passed
  without network writes.
- Actual release manifest digests, safe archive paths and all four extension
  assets embedded in the Flatpak match the release ZIP and source.
- Installed conference database quick-check: `ok`, schema 4, permissions `0600`;
  Zoom and Meet each have one active identity. The sole journal record is DONE;
  no unfinished conference operations were found. No identity values, tokens,
  cookies or event contents were logged.
- Installed development app commit matches the tested bundle:
  `0ebcc0dae22068e827cfebf8f8b1e8c66081166f81c6762c170e594bdc35858c`.
  Release: `dist/calendar-conferencing-2026-11-09-conference-preview/`.
  Combined archive SHA-256:
  `f83681df8ba5db5ba88b645c4eed973afcdb235a2499be16a98d97430634ac41`.

No real meeting or calendar event was created, edited or deleted in this audit.
The main Calendar app and installed application settings were not changed.
Before claiming full readiness, implement invitee composition and verify actual
delivery/update/cancellation with approved participants, exercise the supported
calendar/provider combinations, and verify the loaded version 2 reminder
extension. Teams remains excluded until an eligible account can be tested.
Recurring/all-day conferencing, shared/delegated hosting and in-place transfer
of calendar-bound conferences remain explicitly unsupported.

## Installed settings initialization fix — 2026-11-09

The first desktop installation exposed a path assumption absent from the initial
fixtures: `/home` is a symlink to `/var/home`. SQLite's `SQLITE_OPEN_NOFOLLOW`
rejects symlinks in parent components too, leaving an empty database and making
the entire conference manager unavailable. Resolve the parent directory before
opening SQLite, retaining both no-follow checks on the database file itself.

A container regression reproduced the failure, then verified database creation,
reopening and identity persistence through a parent alias, while a symlinked
database leaf remains rejected. All 35 native targets pass. The corrected SDK
build passes 33 targets with the same two explicit browser-portal skips.
Updated app commit: `4e0f6c87003b1c5c9598b3df089e34f688ca454d5765e1609618f0b08b726470`.
Package: `dist/calendar-conferencing-2026-11-08-home-path-fix/`.
The fix preserves existing application data and requires reopening Calendar,
not a desktop logout. Development and tests remained inside the container.

## Current verification — 2026-11-08

The normal local strategy now supports verified Zoom website sessions and Google
Meet through the selected Google calendar's GNOME Online Accounts grant. No
developer registration or administrator credential is requested. Microsoft
Calendar/Teams implementation is covered by fixtures but remains disabled: the
user does not currently have a Microsoft 365 account for its live check.

- **Zoom live:** normal SSO, immutable host/organization, no-copy preflight, one
  explicitly authorized 15-minute zero-attendee meeting, exact-ID inspection,
  title update and confirmed deletion. No Calendar event or invitation was sent.
  The separately approved personal bidirectional-sync setting was turned off and
  verified; the application never changes that setting automatically.
- **Meet live:** normal workstation sign-in, immutable Google ID, selected primary
  owner calendar advertising Meet, one explicitly authorized 15-minute event with
  no attendees, canonical Meet link, exact-event inspection, title update and
  confirmed deletion. No invitations were sent.
- **Native:** all **35/35 targets pass**, zero skips. Coverage includes real
  sandboxed WebKit fixtures, private GOA D-Bus/HTTP fixtures, account binding,
  conditional mutations, one-event saves with zero fallback EDS writes,
  provider-normalized edits and durable receipt/local-database recovery.
- **Review:** a fresh independent static review found four important issues:
  workstation reconnect/disconnect serialization, Google attendee metadata during
  PATCH, server-side recurrence changes and Zoom diagnostic recovery parsing.
  All four were reproduced with failing regressions and fixed. The complete
  native suite passes after that fix pass. No minor findings were deferred.
- **Packaging:** six combined app/extension tests and four exclusive-journal/tool
  tests pass. The native Calendar lifecycle diagnostic also verifies Google/Graph
  snapshot normalization and typed resource round trips without network writes.

The final SDK rebuild passed **33 targets, zero failures, two explicit skips**:
`conference-web-flow` and `conference-zoom-web` require a nested Flatpak portal
deliberately absent from the isolated SDK harness. Both pass natively. The app
export is `eafabfd6e4900f77339ba0b0e6e3081c694cd18dac5794f604829177b3abaac1`.
The fresh combined package is under `dist/calendar-conferencing-2026-11-08-final/`.
Historical archives and test results below describe their original checkpoints.

Limitations remain explicit: owned one-off timed calendars, conservative handling
of unsupported ICS fields, no Teams notes-body replacement, no calendar/service
transfer for calendar-bound conferences, and no verified GNOME Shell 50 desktop
session inside this container. An ambiguous remote result stays pending and is
never converted into a new create. See [the preview guide](custom-calendar.md).

All builds, services, browsers and credentials used for development stay inside
the container. The host application has not been installed, replaced or restarted.

## Environment boundary

(Superseded by `AGENTS.md`: CI is the official check; no local builds.)

All development, dependencies, tests, and build commands run inside the Debian 13
container. Do not use host Flatpak, host-spawn, or distrobox-host-exec. The user
requires the host to remain free of development dependencies. `AGENTS.md` records
that requirement; `tools/container-env.sh` refuses to run without a container marker.

The old project remains outside this separate checkout. No new Calendar was
installed or deployed on the host. Explicitly authorized developer checks use
normal accounts in private container browser/GOA profiles. At the time, the
development application ID was `org.gnome.Calendar.Devel`; development builds
now use `io.github.mtharpe.gnome_calendar.Devel` (see
[app-ids.md](app-ids.md)).

## Baseline verified 2026-11-05

Source baseline: upstream `17b370f5794d12da3dc4807a2da9d6981d5a1ffd`, with only
design/plan/container-rule documentation commits added. Conferencing sources and
tests were not yet registered in Meson when this baseline was run.

- GCC 14.2.0; Meson 1.7.0; Ninja 1.12.1.
- Private prefix: `.superpowers/deps/prefix`, excluded from Git.
- GLib 2.90.1, GTK 4.22.5 (X11 and Wayland), libadwaita 1.8.8,
  gsettings-desktop-schemas 51.0, Blueprint compiler 0.22.2, Wayland 1.24.0.
- Container packages: EDS/libecal 3.56.2, libgweather 4.4.4, libsoup 3,
  libsecret 0.21.7, SQLite 3.46.1, JSON-GLib 1.10.6.
- `meson setup build -Dprofile=development`: successful with the private environment.
- `meson compile -C build -j2`: successful, including app and test executables.
- `dbus-run-session -- xvfb-run -a meson test -C build --print-errorlogs`:
  **11/11 targets passed, 0 failed, 0 skipped.** Targets: range, range-tree,
  daylight-saving, discoverer, event-attendee, search, internals, server, event,
  event-list, utils.

Commands are run as follows from this checkout:

```sh
sh tools/container-env.sh meson setup build -Dprofile=development
sh tools/container-env.sh meson compile -C build -j2
sh tools/container-env.sh dbus-run-session -- xvfb-run -a \
  meson test -C build --print-errorlogs
```

Use a private D-Bus session and virtual display inside the container. The command
sandbox needs permission to create their Unix sockets; granting that permission
does not mean executing on the host. Never route these commands through host tools.
Set private XDG configuration/data/cache directories before any interactive app
smoke test; do not reuse user account configuration.

## Preparing the container

The initial container already had GTK/libadwaita development packages, providing
most graphics headers. The remaining packages installed inside the container were:

```sh
sudo apt-get install -y meson ninja-build cmake libecal2.0-dev \
  libedataserverui4-dev libgweather-4-dev libgeoclue-2-dev libsecret-1-dev \
  libjson-glib-dev libsqlite3-dev libfribidi-dev libgirepository1.0-dev \
  gobject-introspection libsass-dev sassc xvfb dbus-x11 blueprint-compiler \
  libdrm-dev libgbm-dev
sudo apt-get install -y --no-install-recommends evolution-data-server
```

The runtime EDS package is required: without it, four upstream tests aborted when
Camel could not find its provider directory. Installing it resolved those failures;
the passing baseline did not suppress those warnings or substitute an empty directory.

Build newer dependencies from official release archives into the private prefix,
not `/usr` or `/usr/local`. Verify each archive's checksum before extraction:

| Archive | SHA-256 |
| --- | --- |
| `glib-2.90.1.tar.xz` | `93c941aa17d5eb1d53fe838365f29a8b4e539c222a256d974ec8f30fc413e396` |
| `gtk-4.22.5.tar.xz` | `7fd725deb2cb3f8dc218ad862c5056ff8548f49d3b0e4081796e444c22d19686` |
| `libadwaita-1.8.8.tar.xz` | `9e64939959a071cb660090c0e1b380c51ca29e3cfb57f3f23ea42a9922eb6f41` |
| `gsettings-desktop-schemas-51.0.tar.xz` | `1e2419a5f21d26c324b28ae1c00e29e9175e8b596fff385a04c2172b36652226` |
| `blueprint-compiler-0.22.2.tar.xz` | `231d72efbac931c235ac3e022fe94982095c20d88721d9a8dcf60152f2017e07` |

Archives and published checksums come from `https://download.gnome.org/sources/`,
under each project's major/minor directory. Wayland source is the official
`https://gitlab.freedesktop.org/wayland/wayland.git` tag `1.24.0`, resolved to
`736d12ac67c20c60dc406dc49bb06be878501f86`.

Build order: GLib, Wayland, desktop schemas, GTK, libadwaita, Blueprint. Use
`--prefix="$PWD/.superpowers/deps/prefix" --libdir=lib` where applicable and
`meson compile -j2` to avoid saturating the machine. Dependency build options:

- GLib: `-Dtests=false -Dintrospection=disabled -Ddocumentation=false -Dman-pages=disabled`.
- Wayland: `-Dtests=false -Ddocumentation=false -Ddtd_validation=false`.
- GTK: `-Dx11-backend=true -Dwayland-backend=true -Dvulkan=disabled -Dmedia-gstreamer=disabled -Dbuild-testsuite=false -Dbuild-examples=false -Dbuild-demos=false -Ddocumentation=false -Dintrospection=enabled`.
- libadwaita: `-Dintrospection=enabled -Dvapi=false -Dtests=false -Dexamples=false`.
- Blueprint: default options, private prefix.

Use `tools/container-env.sh` for dependency builds after installing GLib. If Meson
was configured before a dependency was installed, pass the source path explicitly
when reconfiguring and set
`-Dpkg_config_path="$PWD/.superpowers/deps/prefix/lib/pkgconfig,$PWD/.superpowers/deps/prefix/share/pkgconfig"`
with `--clearcache`; otherwise its saved environment can keep selecting system versions.

Upstream currently declares GLib >=2.80 but calls `g_set_date_time`, introduced in
2.90. This is why the private prefix uses 2.90.1. GTK must include Wayland even for
Xvfb tests because container EDS links WebKit with Wayland GDK symbols. Do not suppress
these link errors or lower upstream dependency floors to conceal either mismatch.

## Feature verification

Account and credential tests initially ran as focused standalone C binaries while
the toolchain was being built. Their final task results must use Meson and include
the full suite; standalone runs alone are not a release claim. Provider registration,
live OAuth, conference creation, backend event round trips, and interactive native
UI remain unverified until their implementation tasks are completed.

The older project's snooze spacing patch is committed separately as `69e2890`.
Node's module syntax check and Git whitespace check passed. The patch was not
installed or visually verified in GNOME Shell; this container does not run Shell 50.

## Follow-up container toolchain and feature checks

To test the older Calendar reminder implementation, EDS 3.62.0 was built into the
same private prefix from the original manifest's archive (SHA-256
`78be88e9a511f5afe7ff2e363eade84b622dd0282647fc576edb2d4ff2962cba`).
Container packages `libebook1.2-dev`, `libedata-cal2.0-dev`, `libgcr-4-dev`,
`gperf`, and `gjs` were added for those tests. No host dependencies were installed.
Reconfigure with the explicit private pkg-config path after this upgrade: mixing
system EDS 3.56 and private EDS 3.62 loads different Camel libraries and is invalid.

Current upstream-fork feature result: **14/14 Meson targets passing**, including
conference-accounts (8 cases), conference-credentials (2 cases), and conference-event
(3 cases). Public event serialization preserves notes, physical location and encoded
join parameters; private identity metadata is excluded. A regression reproduced a
Zoom `zak` host token being accepted on a join URL; validation now rejects it.

Use the isolated runner for future tests:

```sh
sh tools/container-env.sh sh tools/run-container-tests.sh \
  meson test -C build --print-errorlogs
```

The runner supplies private XDG runtime/config/data/cache directories, private D-Bus,
a virtual display, no system bus and no desktop portals for widget-only tests. This
avoids starting shared-session keyring or portal services. It does not establish
that OAuth/Secret Service/browser integration works in a deployed Flatpak.

The older repository's event-level snooze and one-installer bundle changes are
committed as `1f9ae10`; its full 19-target suite, real GJS action-variant checks and
six packaging tests pass. No rebuilt Flatpak bundle or live Shell installation was
performed. The new fork's final distribution must retain these reminder behaviors
and install the extension together with Calendar, as the user explicitly required.

## Shared native OAuth and transport (Task 6)

The transport uses libsoup asynchronously, limits responses to 1 MiB, accepts
HTTPS or numeric loopback HTTP, and follows no redirects. Errors retain HTTP
status without copying service bodies, URLs, tokens, or OAuth error descriptions.
`Retry-After` is parsed as seconds/date and capped at 300 seconds. There are **zero
automatic retries** at this layer: retrying an authorization code or a mutation
can conceal token rotation or duplicate a meeting. The operation journal owns
explicit, bounded reconciliation/retry decisions.

Native sign-in uses the system browser, 256-bit OS randomness for independent
state/verifier values, PKCE S256, and a temporary listener bound only to
`127.0.0.1`. State, method, host, port and exact callback path must match; accepted
callbacks are one-use. Timeout/cancel closes the listener. Reconnect and refresh
serialize by immutable connection UUID. Identity comes from the registered
provider's authenticated endpoint; the implementation never decodes a JWT as
proof of identity. Required conference scopes are checked when returned.
Credentials must be durably stored before connect/refresh reports success.
Cancellation during that final storage step reports the confirmed storage result.

Public registration options default to empty client IDs:
`conference_zoom_client_id`, `conference_meet_client_id`,
`conference_teams_client_id`; each has a matching `_redirect_uri` option
(default `http://127.0.0.1:0/callback`). No client-secret option exists.
`conference_teams_tenant` reserves a tenant UUID for the initial Teams adapter;
provider-specific registration and eligibility are verified in adapter tasks.
No provider adapter or live account is enabled by these shared contracts alone.

Protocol references checked 2026-11-05:

- [Native OAuth security and numeric loopback callbacks (RFC 8252)](https://www.rfc-editor.org/rfc/rfc8252.html).
- [Zoom public-client PKCE and loopback registration](https://developers.zoom.us/docs/integrations/oauth/).
- [Google desktop OAuth, PKCE and optional client-secret fields](https://developers.google.com/identity/protocols/oauth2/native-app).
- [Microsoft native authorization code flow with PKCE](https://learn.microsoft.com/en-us/entra/identity-platform/v2-oauth2-auth-code-flow).

Local HTTP service/browser doubles exercise callback attacks, replay, secure
storage failure, incomplete consent, refresh revocation/rotation and concurrent
reconnect. They do not verify live provider registration, browser portals inside
Flatpak, real Secret Service availability, or provider licensing restrictions.

## Durable operations (Task 7)

The private SQLite schema migrates transactionally from v1 to v2. Operations carry
source/event/recurrence identities, immutable conference owners, exact remote IDs,
original/desired event snapshots, lifecycle state, and a compare-and-swap version.
An active-event uniqueness constraint prevents independent writers from starting
another operation for the same event. The application separately coalesces duplicate
Save requests with matching intent.

Each external mutation requires a durable preceding journal write. The remote ID
is recorded before EDS dispatch; the returned server UID is recorded before the
atomic ownership/commit transaction. A failed journal write prevents the next side
effect. Cancellation is persisted while a create is pending; a late successful
create is recorded and then cleaned up only under its exact verified owner.

EDS finish results, rather than dispatch, authorize ownership changes and cleanup.
Replacement saves the new link before removing the previous owned resource.
Imported links provide no deletion authority. Occurrence removal and ordinary
occurrence edits preserve the series resource and master ownership record. Services
without DELETE capability produce an explicit retained-space outcome.

Recovery queries recorded event UIDs and provider-supported reconciliation only.
It never searches meetings by title/date or automatically repeats an uncertain
create. If a save is uncertain, no conference is deleted before event reconciliation.
Conflicting revisions, unsupported reconciliation and divergent provider/calendar
updates remain visible for explicit attention. Original and desired snapshots are
retained for partial updates. A temporarily unavailable source retains pending work.
The later UI/recovery integration tasks must supply explicit retry/cancel actions
and connect final event removal after the Undo window; neither is wired yet.

The context opens the conferencing database lazily under APPLICATION_ID, keeping
Devel data isolated. No operation is started just by opening the database/settings.

## Zoom adapter and registration (Task 8)

Required user-level granular scopes: `user:read:user`, `meeting:write:meeting`,
`meeting:read:meeting`, `meeting:update:meeting`, `meeting:delete:meeting`.
No admin/master, ZAK, token-reading, recording or attendee-management scopes.
Identity: authenticated `GET https://api.zoom.us/v2/users/me`; immutable `id`,
issuer `https://zoom.us`. Public-client OAuth uses the Zoom authorization/token
endpoints with PKCE, no client secret and a registered numeric loopback callback.

The adapter creates via `POST /users/me/meetings`, inspects/updates/deletes only
recorded IDs through `/meetings/{encoded-id}`, and checks returned meeting ownership.
It preserves meeting IDs as strings, uses UTC `start_time` and `timezone: UTC`,
and rounds positive duration up to whole minutes. Timed meetings use type2.
Recurring series use one type3 unscheduled link, with calendar occurrences and
invitations managed solely by EDS; the remote meeting has no scheduled occurrence
time. Account policy, lifecycle/expiration and type3 support still require a live
check. Personal meeting IDs, scheduling for another user, host URLs and host-only
keys are never requested or inserted in event data.

Zoom creation is not assumed idempotent. The local operation UUID is not sent as
an unsupported idempotency key or encoded into titles/tracking fields. A lost create
response remains unresolved; the adapter does not list/search meetings to guess
which one to delete. Transport failures/5xx/redirects are unknown outcomes; other
service errors omit raw service text. Exact-ID DELETE404 is idempotent success.

Build options: `conference_zoom_client_id`, `conference_zoom_redirect_uri`, and
`conference_zoom_live_verified` (false by default). The normal registry keeps the
service unavailable until registration and disposable-event verification are
confirmed. Protocol fixtures use explicitly configured isolated instances; these
are not live verification and do not enable the installed application.

Set up a Zoom General app with Public Client OAuth and PKCE enabled. Register the
numeric loopback callback with the same path, enable only the five scopes above,
and satisfy Zoom's consent/marketplace requirements for the intended audience.
Supply the **public** client ID rather than a confidential client ID/secret pair.
Before enabling a normal build, verify sign-in, refresh, create, reschedule, exact
owned deletion, recurrence/link lifetime, and unchanged unrelated meetings with a
disposable account/event. No registration values or test account have been supplied;
these live checks remain **unverified**.

Official references checked 2026-11-05:

- [Zoom user-level meeting endpoints and payloads](https://developers.zoom.us/docs/api/meetings/).
- [Zoom identity endpoint](https://developers.zoom.us/docs/api/users/).
- [Granular least-privilege scopes](https://developers.zoom.us/docs/integrations/oauth-scopes-granular/).
- [Public PKCE and numeric loopback registration](https://developers.zoom.us/docs/integrations/oauth/).

## Google Meet adapter and registration (Task 9)

The only meeting scope is
`https://www.googleapis.com/auth/meetings.space.created`; `openid email profile`
identify the user through authenticated
`https://openidconnect.googleapis.com/v1/userinfo`. The immutable identity is its
`sub` under `https://accounts.google.com`, independent of calendar email.

Create uses `POST https://meet.googleapis.com/v2/spaces` with `{}`. Inspect uses
`GET /v2/spaces/{encoded-opaque-id}` and the same created-space scope. The exact
`name` resource and public `meetingUri` are preserved; meeting codes are never
management authority. Provider default access policy is preserved. No title,
attendees, calendar data, start/end times or recurrence are sent to Meet. EDS
remains the only scheduler and invitation writer.

The supported spaces API has no delete-space method. The adapter reports neither
DELETE nor UPDATE_SCHEDULE, and it never substitutes `endActiveConference` for
removal. Calendar removes its managed link after confirmed EDS save/removal and
reports the residual reusable space. Link/code lifetime follows Google policy and
is not promised indefinite; never derive the stable space name from a meeting code.
Unknown creates remain unresolved without a safe reconciliation mechanism.

Set up a Google Cloud project, enable the Meet REST API, configure the OAuth consent
screen and a Desktop application public client with numeric loopback redirect and
PKCE. Do not add a confidential client secret or reuse GOA tokens. Google's quickstart
specifies a Google Workspace account with Meet enabled; test actual target account
eligibility and domain policy rather than infer it from an email address. Consent
verification, testing-user restrictions and refresh-token lifetime must be verified.

Options are `conference_meet_client_id`, `conference_meet_redirect_uri`, and
`conference_meet_live_verified` (false by default). Normal builds keep Meet disabled
until registration/disposable-space checks pass. No registered app/test account is
available, so live sign-in, account eligibility, residual-space behavior and backend
invitation round trips remain **unverified** despite passing transport fixtures.

Official references checked 2026-11-05:

- [Create a space and required scope](https://developers.google.com/workspace/meet/api/reference/rest/v2/spaces/create).
- [Inspect an app-created space](https://developers.google.com/workspace/meet/api/reference/rest/v2/spaces/get).
- [Supported space methods and resource fields](https://developers.google.com/workspace/meet/api/reference/rest/v2/spaces).
- [Workspace prerequisite in Google's quickstart](https://developers.google.com/workspace/meet/api/guides/quickstart/nodejs).
- [Google desktop public-client registration](https://developers.google.com/identity/protocols/oauth2/native-app).
- [Authenticated userinfo discovery](https://developers.google.com/identity/openid-connect/openid-connect).

## Microsoft Teams adapter and registration (Task 10)

Use delegated `OnlineMeetings.ReadWrite` and `User.Read`, with `openid profile email
offline_access` for native authorization/refresh. Never request application-wide
permissions or create Outlook events. The global Microsoft cloud is supported;
personal accounts and sovereign clouds remain unsupported.

Verify the signed-in user at authenticated Graph `/v1.0/me` and the organization at
`/v1.0/organization`. Microsoft's documentation permits reading organization id with
User.Read, including the ordinary User role; no Directory.Read.All is needed. Require
exactly one valid work/school tenant UUID and combine it with the immutable user id.
The stored issuer is `https://login.microsoftonline.com/{verified-tenant}/v2.0`.
The personal-account tenant is rejected. No unsigned JWT claims or email-domain
inference establish identity. Reconnect/refresh must retain both user and tenant.

An empty `conference_teams_tenant` uses the organizations authorization authority and
supports multiple explicitly connected tenants. A configured UUID restricts the build
to that tenant. Register a public native Microsoft Entra application with the matching
numeric loopback redirect, delegated scopes and intended organization audience.
Tenant consent, conditional access, Teams licensing and policy still require live
validation. `conference_teams_live_verified` defaults false; client ID and redirect
come from `conference_teams_client_id` and `conference_teams_redirect_uri`.

Create/reconcile uses `POST /v1.0/me/onlineMeetings/createOrGet`, with the persisted
operation UUID as externalId and original subject/UTC start/end values. Microsoft
defines the idempotency identity as tenant+user+externalId. Recovery never substitutes
current/default times or a new operation UUID, and rechecks the account assignment.
A response must match the operation's externalId and organizer user/tenant. Exact
opaque meeting IDs are percent-encoded for GET/PATCH/DELETE. The public joinWebUrl
is validated separately; its embedded context is not ownership authority.

No attendees are sent to Graph, no Outlook calendar event is created, and EDS is
the sole invitation sender. Update must return the same owned resource and delete
requires a confirmed204 (or exact-ID404 absence). Policy/license403 responses produce
an eligibility error without copying sensitive service bodies. Unsupported recurring
series remain disabled until standalone-link lifetime and recurrence mapping are
verified; ordinary calendar occurrence edits remain available.

Local tests cover create/reconcile/update/delete, exact-ID escaping, UTC instants
across DST, user/tenant and personal/sovereign boundaries, license failure, and tenant
mismatch on reconnect/refresh. Native build and **21/21 Meson targets** pass. No live
registered app, suitable tenant or disposable meeting has been supplied; sign-in,
licensing, link lifetime and backend invitation round trips remain **unverified**.

Official references checked 2026-11-05/06:

- [Graph user identity and delegated User.Read](https://learn.microsoft.com/en-us/graph/api/user-get?view=graph-rest-1.0).
- [Organization identity with User.Read and ordinary User role](https://learn.microsoft.com/en-us/graph/api/organization-list?view=graph-rest-1.0).
- [Standalone online meetings and work/school permissions](https://learn.microsoft.com/en-us/graph/api/application-post-onlinemeetings?view=graph-rest-1.0).
- [Documented external-ID createOrGet identity](https://learn.microsoft.com/en-us/graph/api/onlinemeeting-createorget?view=graph-rest-1.0).
- [Owned meeting update](https://learn.microsoft.com/en-us/graph/api/onlinemeeting-update?view=graph-rest-1.0).
- [Owned meeting deletion](https://learn.microsoft.com/en-us/graph/api/onlinemeeting-delete?view=graph-rest-1.0).
- [Native authorization code flow with PKCE](https://learn.microsoft.com/en-us/entra/identity-platform/v2-oauth2-auth-code-flow).

### Native editor checkpoint

The account-filtered Adwaita conference section is integrated into the event
editor. Save uses immutable snapshots and waits for the asynchronous calendar
receipt; failures preserve the editor. Repeated Save, recurrence-prompt cancel,
and a late save after closing/reopening another event are covered by GTK tests
in an isolated container D-Bus/Xvfb session. Portal autostart is disabled, and
the fixture uses an Adwaita window like the application. Cursor blinking and
animations are disabled only in these headless tests.

Explicit external-link replacement strips the confirmed native CONFERENCE
property or canonical generated block before making a remote request. User notes
and physical location remain intact; edited/ambiguous blocks fail preflight.
Imported meetings never acquire remote deletion authority. A separate operation
test verifies no remote request before consent and no deletion after replacement.

Blueprint outputs are declared individually so incremental resource compilation
cannot silently reuse an older editor template. The actual editor was rendered
inside the container and inspected; live provider/account interaction remains
unverified. Settings and recovery integration are still subsequent plan tasks.

### Native Settings checkpoint

The application menu Settings item and editor connection button open a native
Adwaita preferences dialog. Services without verified build configuration have
disabled Connect buttons and an explanation. Sign-in uses the shared OAuth client
and secure credential backend; a successful login adds a verified identity only.
Calendar-account assignments are explicit, may use a different email address,
and can share one conference identity across multiple calendar accounts. Default
selection is restricted to assigned available identities and applies to new events.
Same-email identities are kept separate by immutable subject/organization.

Schema3 persists disconnected identities separately. Disconnect atomically clears
assignments/defaults and disables the identity before purging its exact keyring
entry. Failed credential purges stay disabled across restart and may be retried.
Existing event links and ownership records are preserved; Settings warns before
disconnecting an identity that owns meetings. Disconnect shares the OAuth
refresh/reconnect lock so a delayed refresh cannot resurrect purged credentials.

Five Settings tests exercise explicit and duplicate-email assignment, actual GTK
switch/default controls, removed accounts, persistent disabling, ownership/link
retention, and purge failure/retry. The OAuth serialization case also rejects a
disconnect during reconnect. Existing OAuth tests cover subject/tenant mismatch.
The rendered native preferences dialog was inspected in the private container
display. No provider app registrations or live browser/account tests have been
supplied; services remain disabled in the normal development build.

Settings was also rendered and inspected in a400px decorated window. The native
Adwaita dialog requires at least360px of available content width.

### Removal and recovery checkpoint

The toast Undo boundary now owns an immutable staged removal. Staging and Undo
make no calendar or provider calls; closing the Undo window commits once. The
asynchronous removal keeps the application alive until its confirmed result and
restores hidden views on failure. Remote cleanup follows confirmed calendar
removal and uses recorded ownership only. Whole-series removal from an occurrence
loads the exact master first; occurrence-only removal keeps the shared resource.

Startup recovery is triggered after manager startup and batched calendar-model
changes. Temporarily missing accounts leave work visible and untouched. Settings
shows pending events with current status, an existing join link when available,
and per-operation status/retry or staged-save cancellation controls. Retry keeps
the original operation UUID, verified identity, calendar snapshots and remote ID.
An unconfirmed calendar create/removal is reconciled by exact UID and never
reissued as a new create. Providers without safe creation reconciliation require
manual review; unknown schedule-update results are not silently repeated.

Attention records persist their previous safe state for explicit retry. Older
development attention records without that checkpoint require manual review.
Disconnected identities pause cleanup until the same identity reconnects. A
cleanup can still finish for a removed calendar account when calendar commitment
was already confirmed; no calendar client is needed to delete the recorded
owned resource in that case.

The27 operation/journal cases include staged Undo, repeated commit, failed
removal, whole-series/occurrence handling, missing-account recovery, reuse or
cancellation of a recorded resource, and no duplicate create on unknown outcomes.
The sixth Settings case exercises its actual pending Retry button and verifies
that resolved cleanup disappears from the list. Full native suite23/23 passes.
The testable removal object covers the window dispatch boundary; no installed
application, real desktop toast, or live provider was used for these checks.

## Final container verification, 2026-11-06

- Native build, private GLib2.90.1/GTK4.22.5/libadwaita1.8.8/EDS3.62.0:
  **26/26** test targets pass, including appstream, GJS reminder dispatch,
  23 reminder cases,30 operation/journal cases,11 editor cases, six Settings
  cases, and provider/OAuth/credential/write suites.
- Alternate build with three nonempty compile-only public client IDs and all
  live-verification switches false: **26/26** targets pass. Both builds retain
  `org.gnome.Calendar.Devel`; configured IDs alone do not enable a service.
- Native Flatpak tools installed in this container; SDK/runtime state is private
  under `.superpowers/flatpak-state`, with no host-tool fallback.
- GNOME SDK51, GTK4.24.1/libadwaita1.10.0/GLib2.90.1: application builds,
  **26/26** SDK test targets pass on a private Broadway display, and the app plus
  Debug extension export successfully. EDS and other manifest sources are pinned
  to release archive checksums. The source copy excludes development caches.
- SDK commit: `3bb470fac9f1a83c6629c2cdd9472a444688372bbc362416e4a9b2e4386e9fad`.
- Platform commit: `36d7e84ff76b57bc8dd4ccf702bd154e3d15dcad2059d353d69edd10a6f3e3a3`.
- Six Python combined-bundle/installer command-double tests pass. All four
  extension runtime assets are included in the app manifest and release archive.
- Shell scripts pass syntax checks; changed C code uses the repository formatter;
  Blueprint compilation and `git diff --check` pass.
- One fresh independent whole-branch review found two important issues. Tests
  reproduced and fixed canonical-link fallback and unresolved-removal aliases/
  series interlocks. The following full native suite passed26/26. No second
  reviewer was dispatched. See `implementation-decisions.md` for the decision
  and review record.

The SDK also caught upstream's invalid use of a PreferencesRow inside the calendar
picker's GtkBox. A native parent-invariant test reproduced the problem before the
factory switched to ordinary bound widget content. SDK and native editor tests
then passed. Development source snapshots no longer require a `.git` directory.

The development archive is prepared under `dist/calendar-development-2026-11-06/`.
It includes the app, reminder extension, one installer and the user setup/limits
guide. Creating the archive is not installation or deployment.

Still unverified: real OAuth/browser callback and Secret Service operation in the
packaged app; live Zoom/Meet/Teams creation, changes and cleanup; Google/Microsoft/
generic CalDAV server normalization and invitation interoperability; actual GNOME
Shell50 widget/session activation. Provider registrations and disposable accounts
have not been supplied, so normal build services remain disabled. No user calendar
or host desktop was changed, and no feature branch was merged or published.

### Review artifact

Built from source commit `47efaf0b` after the final independent-review fixes and
container SDK verification:

- `dist/calendar-development-2026-11-06/gnome-calendar-custom.tar.xz`
- Archive size:3,954,352 bytes.
- SHA-256:`49cc759774da62375fb8388d332951080c8535f2c7777352c7823f6640e79d06`.
- Parsed the real Flatpak BundleRef and verified app ID, master branch, and GNOME
  Platform51 runtime; all bundle checksums pass.
- Verified the app's four embedded extension assets exactly match their source
  counterparts and the release ZIP is intact. The archive contains the setup guide.
- Adjacent `verification.json` records the source commit, test counts and digest.

This is the completed local review/build checkpoint. Live enablement remains
pending the registration and test-account inputs listed in `custom-calendar.md`.
The working branch and all development state remain available in the container.

## Local website-session infrastructure checkpoint — 2026-11-06

**This is not completed local conferencing. No provider website adapters are
implemented or enabled.** (Superseded: see `current-state.md`.) The user confirmed no disposable sign-ins are available.
No host app, browser profile or desktop bus was used or modified.

- Native container WebKitGTK 6: 2.54.0. SDK WebKitGTK 6: 2.54.1, already provided
  by the pinned GNOME 51 SDK; no separate WebKit module/download is required.
- New session tests use actual separate cookie jars, private-directory rejection,
  website-data clearing and shared leases through ancestor symlink aliases.
- New browser tests use real sandboxed WebKit processes and a private loopback
  HTTP server. They cover exactly one submission, rejected redirect, cancellation
  before load, unknown post-submit cancellation/invalid response/lost reply, and
  termination of a delayed submission while its async result is retained.
- Local manager lifecycle tests cover sign-in without any OAuth object, immutable
  reconnect, explicit assignment, cancelled sign-in, lifecycle races and persistent
  disabling on failed browser-data removal.
- Independent review's two important findings (late JavaScript and storage aliases)
  were each reproduced RED then fixed GREEN. Native suite: **28/28 targets passed,
  no failures/skips** (`review-green.log`). Packaging/installer tests: **6/6 passed**.
- WebKit renderer probing precedes its per-view hardware policy; the Broadway SDK
  runner disables DMA-BUF explicitly because Broadway has no GL display. No generic
  warning suppression, TLS relaxation or browser-sandbox bypass is used.
- The isolated SDK build has no Flatpak portal. WebKit cannot launch its nested
  sandboxed WebProcess there. The browser-flow target explicitly exits 77 (SKIP)
  in that harness; it runs fully in the native container. Do not represent this
  as full SDK browser integration validation.

The normal build selects `conference_auth_mode=local`; old registered API adapters
require explicit `conference_auth_mode=oauth`. All local services remain unavailable.
The combined release continues to contain Calendar plus all four reminder-extension
assets and a single installer. Packaging is not host deployment authorization.

Final actual SDK build/export: **27 targets passed, 0 failed, 1 skipped**
(`sdk-final.log`). The skipped target is exactly `conference-web-flow`, exit 77;
its seven real-browser cases run in the native suite. All three profile-storage
cases run in both environments. The build successfully exported the development
app, locale and debug refs without installing any application.

Reviewed checkpoint artifact (code commit `f107ab9b`):
`dist/calendar-local-session-checkpoint-2026-11-06/gnome-calendar-custom.tar.xz`.
Size: 3,955,280 bytes. SHA-256:
`3d6b0de592079264bf30b198a4ec1f0d5b0202388393e6c4858baf56e2f699e7`.
Adjacent `verification.json` records the exact source commit, runtime and explicit
SDK skip. BundleRef confirms app `org.gnome.Calendar.Devel`, branch `master`, GNOME
Platform 51. Manifest hashes, archive paths, extension ZIP and all four extension
assets embedded in the built Flatpak were verified against source. The earlier
OAuth checkpoint archive is preserved. Neither installer was executed.

## Zoom SSO and account-binding checkpoint — 2026-11-07

Zoom sign-in is now implemented in the local provider and exposed in Settings
without API registration or service administrator privileges. Meeting creation,
update and deletion remain unavailable while scheduling and calendar-sync
contracts are being verified (Superseded: verified live 2026-11-08). Account connection alone does not enable hosting.
Settings states this explicitly and disables event assignment for this service.

- Normal Zoom SSO and a read-only profile inspection succeeded in the container.
  The actual native Zoom provider then verified the saved session without another
  sign-in. Its diagnostic report contains only `connectionVerified: true`.
- Identity comes from Zoom's first-party profile model: `basic.userId` must equal
  `basic.currUserId`, `isAdminView` must be false, and both host and account IDs
  must be present. Reconnect compares the immutable host and organization. Email
  and display name are labels, never ownership evidence.
- New sign-in failure/cancellation clears its browser data. Disconnect clears
  browser data after manager assignment revocation. A cancellation between
  successful sign-in and persistence now also clears the abandoned new profile.
- Interactive sign-in waits for Continue and allows SSO URL fragments. Its
  operation timeout starts after Continue, so MFA is not interrupted by that timer.
- Removed forced WebKit software rendering after an actual Zoom page crash was
  traced to `FrameRenderer::graphicsLayerFactory` during a CSS view transition.
  A minimal view-transition browser regression failed before the fix and passes
  with platform-default compositing. No TLS or browser-sandbox bypass is used.
- Default scripts still use an isolated world. An explicit page-world entry point
  lets compiled provider code read its own first-party runtime model. It retains
  exact top-frame URI checks, dedicated process teardown and per-UUID leases.
- Native verification: **31/31 targets passed**, including real browser account
  binding, changed-organization rejection, admin-view rejection, cookie removal,
  cancelled sign-in, SSO redirects/waiting and the rendering regression.
- A fresh static review found misleading account-readiness copy; a Settings
  regression reproduced it and the assignment controls/messages were corrected.
  The following SDK build/export passed 29 targets with 2 explicit skips:
  `conference-web-flow` and `conference-zoom-web` require the nested WebKit
  portal absent from this isolated SDK harness. Both pass in the native container.
  Six combined app/extension packaging tests also pass. SDK app export commit:
  `0419e488817ac85dfb7c4cea2f9e01caab319ff5e097528372cf015c66947699`.
  Older archives above are preserved and do not contain this checkpoint.

Developer inspection tools are not installed. Their reports whitelist structural
field types, fixed booleans and public static asset URLs; actual identity values,
cookies and tokens are not exported. Profiles and reports stay under ignored
`.superpowers/provider-inspection/`. Read-only scheduling-page discovery does not
submit a meeting or validate creation/update/deletion. No live meetings, calendar
events, host applications or host browser profiles were changed.
