# Application IDs and build profiles (#73)

The owner decided on 2026-12-05: public builds use the fork's own ID, and the
owner keeps a private drop-in build that replaces the stock GNOME Calendar.

| `CALENDAR_PROFILE` | App ID | Name, icon, metainfo | Who uses it | Published? |
|---|---|---|---|---|
| `development` (default) | `io.github.mtharpe.gnome_calendar.Devel` | "Calendar" (`app_name`), fork icon (striped), `fork.metainfo.xml.in.in` | agents, CI, Sprite, live tests | yes, as the development bundle |
| `public` | `io.github.mtharpe.gnome_calendar` | "Calendar" (`app_name`), fork icon, `fork.metainfo.xml.in.in` | everyone; installs next to GNOME Calendar | yes |
| `private` (alias `release`) | `org.gnome.Calendar` | "Calendar", GNOME icon, upstream metainfo | the owner only (drop-in, #30) | **no**: never built by CI (see below) |

- Building the private drop-in: only on the debugging Sprite, never on CI.
  `build.sh` refuses `private` when `GITHUB_ACTIONS` or `CIRCLECI` is set, and the
  CircleCI jobs build only `public` and `development`, so no CI artifact or release
  can carry an
  `org.gnome.Calendar` bundle. On this machine:
  `tools/sprite/sprite.sh send <commit>`, then `tools/sprite/sprite.sh run --keep private`
  (`--keep` holds the lease so no other run replaces `dist/`). The bundle is under
  `/srv/src/gnome-calendar/dist/` on the Sprite; copy it with
  `tools/sprite/sprite.sh fetch <remote-path> > <file>` (it prints the file), then
  `tools/sprite/sprite.sh release`, and the owner installs it with its `install.sh`. The private
  identity checks (`tools/ci/run-private-sdk-checks.sh`) are not part of the CircleCI
  pipeline; run them in the container or on the Sprite before an owner build, but they
  make no bundle and upload nothing.
- The release gate (`tools/ci/release_transaction.py`) checks each bundle's app ID from
  its content: `bundle.json` in the tarball, and the Flatpak ref inside both `.flatpak`
  files, so a wrongly built or misnamed bundle cannot be published.
- Meson options: `app_id` (default `io.github.mtharpe.gnome_calendar`; the
  development profile appends `.Devel`) and `app_name` (default `Calendar`; ignored for
  `org.gnome.Calendar`, which is always "Calendar"). "Calendar" keeps its translations;
  any other name is shown as given.
  `tools/release-manifest.py --identity public|private` writes the release manifests.
- Derived from the ID: the desktop file, D-Bus service, search-provider ini (bus name,
  desktop ID, object path `/<id with . as />/SearchProvider`), metainfo, icons, the
  conferencing data folder `$XDG_DATA_HOME/<id>/`, and the keyring attribute
  `application=<id>`. `tests/test-search-provider-path.c` checks that the ini names the
  path the application exports; CircleCI runs it only in `sdk-tests`, which
  builds `-Dprofile=development`. The public bundle is built with
  `--disable-tests` (`build-flatpaks`), and the private identity checks are not
  part of the pipeline.
- Not tied to the ID, and kept on purpose: the GSettings schema `org.gnome.calendar`
  (private to the Flatpak), the GResource prefix `/org/gnome/calendar`, and the secret
  schema name. Keeping them keeps upstream merges clean.
- Source filenames keep their upstream names (`org.gnome.Calendar.*.in`,
  `build-aux/org.gnome.Calendar.json`), so upstream merges and `po/POTFILES` are not
  affected.

## The old development ID

`org.gnome.Calendar.Devel` is GNOME Nightly's ID, so the fork stopped using it. The
owner's installed `org.gnome.Calendar.Devel` is left alone and keeps working with its
data. On 2026-12-05 its data was **copied** (never moved) to the new development ID:
`~/.var/app/org.gnome.Calendar.Devel/{config/glib-2.0/settings/keyfile, data/org.gnome.Calendar.Devel/conferencing/}`
were copied with `cp`, and `conferencing.db` with `sqlite3 ... .backup` from a
read-only source, into `~/.var/app/io.github.mtharpe.gnome_calendar.Devel/`, with the
inner folder renamed to the new ID. Integrity check `ok`, and every table had the same
row count. Conferencing sign-ins (keyring entries with `application=org.gnome.Calendar.Devel`)
are not copied: connect each account once more in the new development app.

## Name

The owner chose on 2026-12-05 that the public build is also called "Calendar" in
GNOME, like the stock app. The icon (Hatter blue calendar icon, striped for
development) is what tells the two "Calendar" entries apart when both are installed. The
metainfo still says it is a fork based on GNOME Calendar, with the fork's own developer
and links.

A future Flathub submission will likely need a distinct name. Set it without code
changes: `-Dapp_name=<Name>` in the release manifest's config-opts (via
`tools/release-manifest.py`), or the default in `meson_options.txt`. The desktop file,
metainfo `<name>` and window title follow it.
