<div align="center">
  <img src="data/icons/hicolor/scalable/apps/io.github.mtharpe.gnome_calendar.svg" width="128" height="128">

  # Calendar

  Manage your schedule, with video meetings built in

</div>

Calendar is an unofficial fork of [GNOME Calendar](https://gitlab.gnome.org/GNOME/gnome-calendar).
It tracks upstream and adds meeting features for people whose calendars live on
Google or Microsoft accounts. It is not affiliated with or supported by the GNOME
project: please report problems with this fork here, not upstream.

## What this fork adds

- **Video conferencing in the event editor.** Add a Google Meet, Zoom or
  Microsoft Teams meeting to an event; the meeting is created when the event is
  saved, and its join link is added to the event. Connect conference accounts in
  **Settings**, assign them to a calendar account and optionally pick a default.
  Zoom uses a normal website sign-in (SSO included); Meet and Teams use the
  calendar's existing GNOME Online Accounts sign-in. No developer OAuth
  registration or administrator access is needed.
  Teams is implemented but **disabled by default** until it passes a live
  account check.
- **Recurring meetings and "this and future" edits.** Changing one occurrence
  onward splits the series on the server and keeps the conference link of each
  part consistent.
- **Invitation replies (RSVP).** Accept, decline or answer "maybe" to invitations
  from the event popover, with the reply saved to the calendar server.
  Declined meetings can be hidden.
- **Reminder snooze.** A bundled GNOME Shell extension adds snooze actions to
  Calendar reminder notifications (until 5 minutes before the start, at the start,
  or for a chosen delay). It supports GNOME Shell 50 and 51.

Details, restrictions and the security model: [docs/development/custom-calendar.md](docs/development/custom-calendar.md).

## Installation

Releases are published on this repository's
[Releases page](https://github.com/mtharpe/gnome-calendar-fork/releases). Each release
has a `public` and a `development` build. For everyday use, download
`gnome-calendar-custom-public.tar.xz`: it holds the Flatpak bundle, the reminder
extension and an installer. Check it against `SHA256SUMS-public.txt`, then:

```sh
sha256sum --check --ignore-missing SHA256SUMS-public.txt
tar xf gnome-calendar-custom-public.tar.xz
cd gnome-calendar-custom
./install.sh        # as your user, not with sudo
```

`install.sh` installs the app for your user (it refuses to run as root),
installs and enables the reminder extension, and removes the extension's older
copies. Sign out and back in so GNOME Shell loads the extension.

The app installs as `io.github.mtharpe.gnome_calendar`, side by side with the
stock GNOME Calendar (`org.gnome.Calendar`), which it does not replace. In the app
grid it is also called "Calendar"; tell the two apart by this fork's Hatter blue calendar icon.
Start it from the app grid or with:

```sh
flatpak run io.github.mtharpe.gnome_calendar
```

To install only the app, without the reminder extension, use the release's
`calendar-public.flatpak`:

```sh
flatpak install --user calendar-public.flatpak
```

Remove it with `flatpak uninstall --user io.github.mtharpe.gnome_calendar`, and
the extension with `gnome-extensions uninstall calendar-reminder-snooze@mtharpe.github.io`.

The `development` build (`gnome-calendar-custom-development.tar.xz`) installs a
preview as `io.github.mtharpe.gnome_calendar.Devel`, with a striped icon, next to
both; it is meant for testing, not daily use.

## Building from source

`./build.sh` builds the Flatpak and the combined release archive with
`flatpak-builder` against the GNOME SDK from Flathub. It runs inside a
development container (toolbox, distrobox or similar, with `flatpak` and
`flatpak-builder` installed in it) or in CI:

```sh
./build.sh                          # development app, io.github.mtharpe.gnome_calendar.Devel
CALENDAR_PROFILE=public ./build.sh  # public app, io.github.mtharpe.gnome_calendar
```

Each run writes a new `dist/release-XXXXXX/` folder (random suffix) holding
`calendar.flatpak` and the release archive `gnome-calendar-custom.tar.xz`; set
`CALENDAR_RELEASE_DIR` to choose the folder instead. The test suite runs on
GitHub Actions (`.github/workflows/tests.yml`); see [HACKING.md](HACKING.md) for the coding
style and [docs/development](docs/development) for design notes.

## Reporting bugs

Open an issue at
[github.com/mtharpe/gnome-calendar-fork/issues](https://github.com/mtharpe/gnome-calendar-fork/issues).
Include the Calendar version (About dialog), your GNOME Shell version, the
calendar account type (Google, Microsoft, CalDAV…) and the conference service.
Never paste meeting links, passwords, tokens, cookies or invitation contents
from real meetings; replace them with placeholders.

Problems that also happen in upstream GNOME Calendar belong in
[upstream's issue tracker](https://gitlab.gnome.org/GNOME/gnome-calendar/issues/).

## Credits and licence

GNOME Calendar is written by the GNOME Calendar contributors
(see [THANKS.md](THANKS.md) and the [upstream project](https://apps.gnome.org/Calendar)).
This fork keeps their work under the same licence, the GNU General Public
License version 3 or later: see [COPYING](COPYING). Translations come from the
[GNOME translation teams](https://l10n.gnome.org/module/gnome-calendar/).

If you like GNOME Calendar, consider [donating to GNOME](https://donate.gnome.org/).
