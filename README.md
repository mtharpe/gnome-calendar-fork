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
- **Invitation replies (RSVP) and unanswered Inbox.** Accept, decline or answer
  "maybe" from the event popover or the header-bar Invitation Inbox, with
  accurate multi-backend RSVP tracking (Google, CalDAV, EWS, Microsoft 365) and
  distinct grid styling for pending, tentative and declined invitations.
  Declined meetings can be hidden.
- **Reminder snooze.** A bundled GNOME Shell extension adds snooze actions to
  Calendar reminder notifications (5 minutes before start, at start, 15 minutes,
  or a custom delay). It supports GNOME Shell 50 and 51.

Details, restrictions and the security model: [docs/development/custom-calendar.md](docs/development/custom-calendar.md).

## Installation

### Requirements

On each machine where you install Calendar:

- **Flatpak** installed, with Flathub available for the `org.gnome.Platform//51` runtime:
  ```sh
  flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
  ```
- For the combined installer (`install.sh`, app + reminder snooze extension):
  - **GNOME Shell 50 or 51** (checked against the extension's `metadata.json`).
  - Standard desktop tools on the host: `python3`, `flatpak`, `gnome-shell`, `gnome-extensions`, `gsettings`, and `readlink`.
  - Run `install.sh` **directly on the desktop host as your regular user** — never as `root`/`sudo`, and never through a container host wrapper (`distrobox-host-exec`, `host-spawn`, or `flatpak-spawn`).
- If you do not run GNOME Shell 50/51 (or do not want the extension), install the standalone `.flatpak` file instead. Reminder notifications still work and fall back to the built-in **Snooze 10 min** button.

### Build profiles (which bundle to pick)

| Profile | Flatpak App ID | Behavior | Where it comes from |
|---|---|---|---|
| `public` | `io.github.mtharpe.gnome_calendar` | Installs side by side with stock GNOME Calendar; uses the Hatter blue calendar icon. | GitHub Releases or source build |
| `development` | `io.github.mtharpe.gnome_calendar.Devel` | Preview build with a striped icon; installs alongside `public` and stock Calendar. | GitHub Releases or source build |
| `private` (alias `release`) | `org.gnome.Calendar` | Drop-in replacement for the user Flatpak of stock GNOME Calendar. | Source / Sprite build only (never published on GitHub Releases) |

See [docs/development/app-ids.md](docs/development/app-ids.md) for full identity details.

### Option 1: Install from a GitHub Release (recommended)

Releases are published on this repository's
[Releases page](https://github.com/mtharpe/gnome-calendar-fork/releases). Each release
includes `public` and `development` archives.

1. Download `gnome-calendar-custom-public.tar.xz` and `SHA256SUMS-public.txt` from the release.
2. Verify the archive checksum, unpack it, and run the installer as your normal user:
   ```sh
   sha256sum --check --ignore-missing SHA256SUMS-public.txt
   tar xf gnome-calendar-custom-public.tar.xz
   cd gnome-calendar-custom
   ./install.sh
   ```
   `install.sh` verifies every file in `bundle.json` (SHA-256 checksums, extension archive integrity, and GNOME Shell version compatibility), installs or updates the Flatpak for your user, installs and enables `calendar-reminder-snooze@mtharpe.github.io`, and removes retired legacy extension UUIDs.
3. **Sign out and back in** so GNOME Shell loads the new or updated reminder extension. The Flatpak app itself is ready to launch immediately.
4. Verify the installation:
   ```sh
   flatpak info --user io.github.mtharpe.gnome_calendar
   gnome-extensions info calendar-reminder-snooze@mtharpe.github.io
   ```
5. Launch from the GNOME app grid (look for the Hatter blue Calendar icon) or run:
   ```sh
   flatpak run io.github.mtharpe.gnome_calendar
   ```

**App only (without the GNOME Shell extension):** download `calendar-public.flatpak` from the release and install or upgrade it in place:

```sh
flatpak kill io.github.mtharpe.gnome_calendar 2>/dev/null || true
flatpak install --user -y --noninteractive --reinstall --bundle calendar-public.flatpak
```

**Preview builds:** follow the same steps with `gnome-calendar-custom-development.tar.xz` and `SHA256SUMS-development.txt` (installs as `io.github.mtharpe.gnome_calendar.Devel`, with a striped icon).

**Updating an existing installation:** download the newer release tarball and re-run `./install.sh`. It stops any running Calendar Flatpak instance, upgrades the Flatpak and extension in place without deleting your calendars, settings, or saved conferencing connections (`~/.var/app/<app-id>/`), and refreshes desktop/icon caches. Sign out and back in after updating to reload the Shell extension.

### Automatic Flatpak upgrades (`flatpak update` / GNOME Software)

Every passing `main` build also updates a GPG-signed Flatpak OSTree repository on GitHub Pages (`https://mtharpe.github.io/gnome-calendar-fork/`). Add the remote once and switch/install from it (preserving `~/.var/app/io.github.mtharpe.gnome_calendar/`):

```sh
flatpak remote-add --user --if-not-exists gnome-calendar-fork https://mtharpe.github.io/gnome-calendar-fork/gnome-calendar.flatpakrepo
flatpak install --user -y --reinstall gnome-calendar-fork io.github.mtharpe.gnome_calendar
```

After that, `flatpak update --user io.github.mtharpe.gnome_calendar` (or GNOME Software) upgrades Calendar automatically. *(If you also use the GNOME Shell reminder snooze extension, re-run `./install.sh` from a release tarball whenever the extension itself changes.)*

### Option 2: Build a bundle on a Fly.io Sprite and install on any machine

This is the recommended way to build from a commit — and the only way to build the `private` (`org.gnome.Calendar`) drop-in bundle — without installing build dependencies on your desktop machine. Full Sprite setup notes are in [tools/sprite/README.md](tools/sprite/README.md).

1. Set your Fly.io organisation name and initialize the Sprite once:
   ```sh
   export SPRITE_ORG=<your-fly-org>
   tools/sprite/sprite.sh setup
   ```
2. Send the commit you want to build (for example `main`) and run the build (`public`, `development`, or `private`):
   ```sh
   tools/sprite/sprite.sh send main
   tools/sprite/sprite.sh run --keep private
   ```
   When it finishes, the last lines print the exact bundle path on the Sprite, e.g. `/srv/src/gnome-calendar/dist/release-XXXXXX/gnome-calendar-custom.tar.xz`.
3. Fetch the bundle archive to your machine and release the Sprite lease:
   ```sh
   tools/sprite/sprite.sh fetch /srv/src/gnome-calendar/dist/release-XXXXXX/gnome-calendar-custom.tar.xz > gnome-calendar-custom.tar.xz
   tools/sprite/sprite.sh release
   ```
4. Copy `gnome-calendar-custom.tar.xz` to any target machine (e.g. via `scp` or USB drive), extract it, and run `./install.sh` on the host desktop as your regular user:
   ```sh
   tar xf gnome-calendar-custom.tar.xz
   cd gnome-calendar-custom
   ./install.sh
   ```
   Sign out and back in to load the updated GNOME Shell extension.

### Option 3: Build in a local development container

`./build.sh` builds the Flatpak and combined release archive with `flatpak-builder` against the GNOME 51 SDK from Flathub. Run it inside a development container (`toolbox`, `distrobox`, or similar with `flatpak` and `flatpak-builder` installed):

```sh
./build.sh                          # development: io.github.mtharpe.gnome_calendar.Devel
CALENDAR_PROFILE=public ./build.sh  # public:      io.github.mtharpe.gnome_calendar
CALENDAR_PROFILE=private ./build.sh # private:     org.gnome.Calendar (drop-in)
```

Each run writes a new `dist/release-XXXXXX/` folder containing `calendar.flatpak` and `gnome-calendar-custom.tar.xz` (set `CALENDAR_RELEASE_DIR=/path/to/dir` to pick the output directory). Exit the container back to the host desktop (or copy `gnome-calendar-custom.tar.xz` to another machine), extract it, and run `./install.sh` on the host as your normal user.

### First-time setup after installing

1. **Calendar accounts:** Calendar reads your Google, Microsoft, and CalDAV calendars from **GNOME Settings → Online Accounts** (Evolution Data Server).
2. **Video conferencing:** Open Calendar → **Preferences → Conferencing** to connect a Zoom account (normal web sign-in, SSO supported) or assign Google Meet to a calendar account, and optionally pick a default conference service per calendar account.
3. **Reminder snooze extension:** After signing out and back in, confirm `calendar-reminder-snooze@mtharpe.github.io` is enabled (`gnome-extensions list --enabled`). Reminder notifications will show a **Snooze ▾** button with `5 min before`, `At start`, `15 min`, and `Custom…`.

### Uninstalling

Remove the Flatpak app for the profile you installed:

```sh
flatpak uninstall --user io.github.mtharpe.gnome_calendar        # public
flatpak uninstall --user io.github.mtharpe.gnome_calendar.Devel  # development
flatpak uninstall --user org.gnome.Calendar                      # private drop-in
```

Remove the GNOME Shell reminder extension:

```sh
gnome-extensions uninstall calendar-reminder-snooze@mtharpe.github.io
```

Per-app user data (settings and local conferencing state) is stored under `~/.var/app/<app-id>/`; remove that directory only if you want to erase local app data as well.

## Development and testing

The official test suite runs on CircleCI (`.circleci/config.yml`); see [HACKING.md](HACKING.md) for the coding style and [docs/development](docs/development) for design notes.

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
