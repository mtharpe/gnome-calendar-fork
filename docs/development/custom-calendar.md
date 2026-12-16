# Custom Calendar development preview

This fork contains native conference settings and account-filtered event controls,
plus per-event reminder snooze and its bundled GNOME Shell extension. The public
app is `io.github.mtharpe.gnome_calendar` and the development preview
`io.github.mtharpe.gnome_calendar.Devel`; both install next to GNOME Calendar
without replacing it (see `docs/development/app-ids.md`). This preview is not
production-ready.

## Local-session revision

The default is `conference_auth_mode=local`. Developer OAuth registrations and
service administrator credentials are not prerequisites. Zoom uses an isolated
normal website sign-in, including SSO. Meet and Teams use the selected calendar's
existing GNOME Online Accounts sign-in and Calendar API permissions.

Zoom and Google Meet passed actual create, inspect, update and delete checks on
2026-11-08. Their temporary, zero-attendee test meetings/events were deleted.
Teams implementation and fixture tests are present, but its live account check
is still pending, so Teams hosting remains disabled by default. Older archives
remain unchanged and do not contain this implementation.

Local profiles are isolated by connection UUID in private application directories.
Calendar does not import installed-app/browser sessions, save typed passwords,
extend the lifetime of provider cookies, spoof the browser user agent, or bypass
normal TLS, browser sandboxing or provider sign-in restrictions. Browser session
cookies/storage are sensitive local browser data; they are not OAuth tokens in
Secret Service. Disconnect clears website data after disabling assignments and
defaults. Remote meeting ownership and public event links remain recorded.
For workstation accounts, tokens stay managed by Online Accounts. Disconnecting
Calendar disables its assignments without deleting the shared workstation account.

## Current behavior

Open **Settings** in Calendar to connect conference identities, select a calendar
account, explicitly assign identities to it, and optionally choose a default.
Calendar and conference email addresses may differ. Signing in never assigns an
identity automatically. New events start without conferencing. Click **Add Video
Conference** to choose the account's default service, or select another assigned
service. **Remove Video Conference** removes the staged conference. Saving the
event creates the remote meeting and adds its join link; adding or removing the
staged choice does not create a meeting. The event editor shows
only identities assigned to its selected calendar account; changing the calendar
clears an ineligible staged choice. Invited/read-only events retain join access.

For Meet, first choose a Google calendar account already connected in Online
Accounts, then connect/verify Meet in Calendar Settings. That identity can only be
assigned to its own workstation account. The equivalent Teams path uses a
Microsoft work/school calendar that advertises Teams support. A tenant may deny
access under its policies; Calendar does not bypass those policies or ask for
administrator credentials.

Meet/Teams conference creation is part of saving the actual selected calendar
event. There is no auxiliary event and no second EDS save or invitation. Zoom
creates its standalone meeting before the normal calendar save. Zoom's personal
bidirectional calendar sync must be off to avoid an extra provider-generated
calendar copy; Calendar checks the setting and does not change it automatically.

Snooze applies to every alarm of one event occurrence. Double-booked events are
independent. Choices include 5/10 minutes, five minutes before start, and at start.
A passed start-relative target reports an error instead of choosing another delay.
The extension fixes the nested notification-button spacing and supports
GNOME Shell **50** and **51**. Shell 51 support was checked against the Shell 51.1 JavaScript
(`messageList.js`, `notificationDaemon.js`, `extensions/extension.js`): every API the extension
uses is present with the same shape. Actual widget/session behavior in either Shell remains
unverified until the extension is enabled in a real session.

### Extension UUID change

The reminder extension's UUID is `calendar-reminder-snooze@mtharpe.github.io`.
Releases before this change shipped the same extension as
`calendar-reminders@mtharpe` (and pre-release builds briefly as
`calendar-reminder-snooze@gnome-calendar-fork`, retired the same way). Running
`install.sh` from a newer release migrates
an existing install on its own: it installs and enables the new UUID first, then
disables and uninstalls the old one (or, without a running Shell, deletes the old
copy from `~/.local/share/gnome-shell/extensions/` when its `metadata.json` names
that UUID), and removes the old UUID from `org.gnome.shell enabled-extensions`.
Other extensions and their settings are untouched. The extension keeps no settings
of its own, so nothing else carries over. Sign out and back in afterwards.

To migrate by hand instead:

```sh
gnome-extensions disable calendar-reminders@mtharpe
gnome-extensions uninstall calendar-reminders@mtharpe
gnome-extensions install --force calendar-reminders.shell-extension.zip
gnome-extensions enable calendar-reminder-snooze@mtharpe.github.io
```

If both UUIDs stay enabled, every reminder shows two sets of snooze buttons.

## Restrictions

- Current local hosting supports one-off timed events. Recurrence, all-day
  conferencing and shared/delegated calendar hosting are not enabled.
- Teams targets commercial work/school organizations, not personal accounts or
  sovereign clouds. Editing a Teams meeting's notes is unsupported because its
  server-generated conference body must be preserved. Unchanged notes and attendee
  responses are retained during schedule/title edits.
- Unknown or unsupported event fields are rejected before mutation rather than
  discarded. Calendar-bound Meet/Teams conferences cannot be moved to another
  calendar or replaced by another service in place; create a new event instead.
- Existing remote meetings are not taken over by URL. Meet/Teams conferences
  share their calendar event's lifetime; deleting that event does not issue a
  second remote deletion.
- Cross-calendar recurring moves are rejected until complete series and detached
  exception transfer is supported. Recurrence editing and occurrence/series
  deletion in the original calendar remain covered by tests.
- An unknown create/save outcome can require manual review. Status checks reuse
  the original operation; they never start a replacement create to guess success.
- Disconnect removes assignments/defaults and secure credentials, retaining event
  join links and immutable ownership records. A failed credential purge remains
  disabled and can be retried. Reconnect must use the original host/organization.

## Provider verification

Native tests use real isolated WebKit browser processes for Zoom and private
GOA/HTTP fixtures for Calendar APIs. These exercise identity changes, selected
calendar ownership, conditional writes, preserved server metadata, lost replies
and restart recovery. They do not establish support for every tenant or policy.

The remaining live provider check is Microsoft work/school sign-in and the Teams
calendar lifecycle; an eligible Microsoft 365 account is not currently available.
No passwords, cookies or tokens should be sent in chat.
Private development profiles and recovery journals are excluded from distribution.

- [Zoom bidirectional calendar sync](https://support.zoom.com/hc/en/article?id=zm_kb&sysparm_article=KB0058782).
- [Google Calendar conferencing](https://developers.google.com/workspace/calendar/api/guides/create-events).
- [Microsoft Calendar online meetings](https://learn.microsoft.com/en-us/graph/outlook-calendar-online-meetings).

The old registered API implementations remain available only through explicit
`-Dconference_auth_mode=oauth`. That optional path still requires public native
client IDs, registered numeric loopback redirects and the corresponding verified
build switches. Those verification flags are independent of the normal local
Zoom and workstation Calendar strategies.

## Build and review (CI and the Sprite)

Nothing builds or tests on the development machine. CircleCI is the official
check (see below), and the Fly.io Sprite `gnome-calendar` is for debugging and quick
rebuilds (`tools/sprite/README.md`). Both run the same `build.sh`:

```sh
./build.sh
```

This downloads pinned GNOME 51 SDK dependencies into workspace-private state,
builds and tests the development Flatpak, and writes a combined archive under
`dist/`. SDK tests use a private Broadway display and D-Bus session, and native
checks use private Xvfb. No real desktop display, user bus, credentials or
calendars are used by the tests. `tools/container-flatpak.sh` (which every SDK build and
test command goes through), `tools/run-release-sdk-tests.sh` and `tools/package-calendar.py`
keep a guard that refuses to run outside a container or CI: `CALENDAR_CI=1` (set by the
CircleCI jobs and `tools/sprite/run.sh`) satisfies it.

The build's test step (`tools/run-build-sdk-tests.sh`) judges the suite the same
way CI does: `tools/ci/check-test-results.py` accepts the failures listed in
`tools/ci/known-failures.txt` and stops the build on any other failure, on a
missing test log, when fewer tests ran than `tools/ci/min-tests.txt` requires, or
when a test skips that is not listed in `tools/ci/expected-skips.txt`.
`CALENDAR_PROFILE=public ./build.sh` builds the public app the same way;
`--disable-tests` skips the test step.

The archive contains the app, all four extension runtime files, integrity metadata,
this guide and one installer. Installation is a separate desktop action. When
explicitly chosen, `install.sh` installs both components and enables the extension;
a new login may be required to load its update. No separate extension download is
needed. Installing is the user's own step: build it with
`CALENDAR_PROFILE=public ./build.sh` (or download it from a GitHub Release) and run
`install.sh` yourself; an agent runs it only on your explicit request.

Future-series split journals use conferencing database schema 5. Before upgrading
an existing database, Calendar creates a coherent SQLite snapshot beside it as
`conferencing.db.schema4-backup` (or a unique suffixed name if that leaf already
exists), owned by the current user with mode 0600. Older schema-4 app versions
must reject schema 5 rather than interpret a split as an ordinary event write.
Do not restore a pre-split backup after remote split work has begun: it omits the
new calendar UID, independently created conference and unfinished action receipts.
Reconcile the current journal and its exact remote objects instead.

## CircleCI

Since #37, and by the user's decision of 2026-11-29, the private GitHub
repository builds and tests in CircleCI (`.circleci/config.yml`), and that is
the official check:

- The pipeline runs on every push and pull request: `ci-self-tests` runs the
  Python CI and packaging self-tests, `sdk-tests` builds the development profile
  with meson in a Fedora container and runs the SDK test suite headless
  (`tools/ci/run-sdk-tests-container.sh`), and `wayland-tests` runs the meson
  `wayland` suite. Release bundles are built on `main` only (below), with
  `./build.sh --disable-tests`, because `sdk-tests` has already run the suite for
  that commit. The SDK step fails only on failures that are not listed in
  `tools/ci/known-failures.txt`; edit that file, with the reason, when a known
  failure is fixed or a new one is accepted. The suite must also run exactly
  the number of tests in `tools/ci/min-tests.txt` (76; the SDK step passes
  `--exact`), so a test that drops out of the build fails the run and so does a
  test added without raising the number. It counts every result (ok, known failures, exclusions and skips).
  The tests in the meson `wayland` suite (`tools/ci/wayland-tests.txt`) are not
  run and not counted there (`tools/run-sdk-tests.sh` passes `--no-suite wayland`).
  A test that can never pass in the SDK job and is not a bug (`calendar-package`)
  is in `tools/ci/permanent-exclusions.txt` as `name: reason`; the checker
  rejects an entry without a reason. `known-failures.txt` is empty except for
  `date-time-chooser`, whose reason and removal condition are recorded there;
  never add to it to hide a new failure.
  A test may skip only when it is named in `tools/ci/expected-skips.txt` (today
  `conference-web-flow` and `conference-zoom-web`, which skip without a Flatpak
  portal); any other skip fails as `UNEXPECTED SKIP`, so a test that quietly
  starts skipping cannot pass. The suite is baselined in UTC with tzdata
  installed (the tooling step links `/etc/localtime` to UTC), so whoever adds or
  removes tests also updates `min-tests.txt`. `./build.sh` uses the same three
  files, and `tools/ci/test-check-test-results.py` self-tests the checker in the
  pipeline.
- On `main` only, after `sdk-tests` and `wayland-tests`, `build-flatpaks` builds the public
  (`io.github.mtharpe.gnome_calendar`) and development
  (`io.github.mtharpe.gnome_calendar.Devel`) bundles; `publish-github-release`
  attaches them to a GitHub Release (tag `build-YYYYMMDD-<shortsha>`, or the
  `v*` tag passed as the release tag), and `publish-flatpak-repo` publishes the
  GPG-signed OSTree repository to GitHub Pages so `flatpak update` and GNOME
  Software can upgrade installs. Download and install by hand with the bundled
  `install.sh`. A release is published only after the pipeline passed for that
  commit, and `tools/ci/publish-circleci-release.py` refuses a tag that already
  points at another commit (`tools/ci/check-release-tag.sh` is the standalone
  form of that check). A push to `ci/**` never publishes.
- The scripts keep their container checks. The CircleCI jobs (and the Sprite
  scripts) set `CALENDAR_CI=1`, which skips those checks, including the one in
  `tools/package-calendar.py`, and keeps flatpak-builder output on the terminal
  instead of `builder.log`; `CALENDAR_BUILD_DEPS_ONLY=1` makes `build.sh`
  stop after the dependency build that the test jobs need.
- The `wayland-tests` job in `.circleci/config.yml` runs the meson `wayland`
  suite (`event-popover`, `week-view-scroll` and
  `attendee-summary-row`, listed in `tools/ci/wayland-tests.txt`) natively under a
  headless weston and a headless mutter (they abort under the SDK's Broadway
  backend on GTK 4.24). Add a GTK test that needs a real backend to the suite in
  `tests/meson.build` (`suite: 'wayland'`) and to that list; the job expects
  exactly the listed number of tests. Its exit code alone would hide a case that skips, so for
  each compositor `tools/ci/check-tap-cases.py` also reads the binary's TAP
  output and fails on any skipped, TODO or failed case, on a run shorter than its
  plan, or on fewer cases than the `g_test_add*()` calls in the test's source
  (`--cases-from-source`, so no number is kept by hand). The job runs without `--privileged`;
  `build-flatpaks` keeps it for bwrap.

### Bumping the Fedora image

All Fedora containers in `.circleci/config.yml` (`sdk-tests`, `wayland-tests`
and `build-flatpaks`) use `fedora:45` pinned by digest, so an upstream image
update cannot change what gates a release without a commit. To bump it, read the
current digest of the multi-arch index:

```sh
skopeo inspect --raw docker://docker.io/library/fedora:45 | sha256sum
# or: docker buildx imagetools inspect fedora:45   (the "Digest:" line)
```

then run `python3 tools/ci/fedora-digest.py <sha256:digest>` to rewrite all
three `FEDORA_IMAGE` lines in `.circleci/config.yml` together (`ci-self-tests`
runs `tools/ci/test-fedora-digest.py`, which fails if they ever disagree). Push on
a branch: the pipeline there must pass `ci-self-tests`, `sdk-tests` and
`wayland-tests` before it is merged (`build-flatpaks` runs only on `main`, after
those three). A new Fedora release (`fedora:46`) is a bigger change: `sdk-tests`
is a native meson/ninja build, while Fedora's flatpak-builder version matters
only to `build-flatpaks`, on `main`. To roll back, revert the bump commit.
