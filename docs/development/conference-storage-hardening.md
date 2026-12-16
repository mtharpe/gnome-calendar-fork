# Conference storage hardening

The conference store (`src/conferencing/gcal-conference-store.c`) and the
browser profile root (`src/conferencing/gcal-conference-web-sessions.c`) both
keep private state below a directory the application creates. Two checks now
guard them; this note records why they are shaped the way they are.

## Defensive SQLite handles

Every handle the store opens — the live database and the schema-4 backup — is
hardened right after `sqlite3_open_v2` and before any schema is read:

- `SQLITE_DBCONFIG_DEFENSIVE` is enabled, so ordinary SQL cannot rewrite the
  schema and cannot write to internal shadow tables.
- `PRAGMA trusted_schema` is set to 0, so triggers, views and virtual tables
  found in the file never run application code.

The check is repeated on the backup handle because a backup file could also
have been tampered with. A handle that cannot be hardened fails the open with
`GCAL_CONFERENCE_ERROR_STORAGE`; it is never used unhardened.

Defensive mode does not block the store's own migrations: those are DDL issued
through `sqlite3_exec` by this process, not from an untrusted schema. The
`PRAGMA user_version` writes used for migration remain allowed. Opening a
database stamped at any of versions 1-5 still upgrades it to 5, so existing
installs keep working.

## Physical parent must be private

`gcal_conference_check_private_parent()` resolves the directory actually used (after
`realpath`), then `lstat`s it and refuses it unless it is owned by
`geteuid ()` and has no group- or other-write bits (`st_mode & 022 == 0`).

- The store checks the physical parent of the database file.
- The web sessions check the physical parent of the resolved profile root.

The lexical parent is not enough: a symlinked or replaced ancestor could point
elsewhere. `realpath` follows legitimate aliases such as `/home` ->
`/var/home`, and the check then applies to the real directory. Group- and
other-read/execute are still allowed, so the usual `0755` XDG parent directory
keeps working; only a shared writable directory is refused.

The parent directories created by the application use mode `0700`, so normal
operation is unaffected. A database placed directly in a world-writable
directory such as `/tmp` is refused, which is intended.

## Tests

- `tests/test-conference-accounts.c` verifies defensive mode and
  `trusted_schema`, that every schema version 1-5 opens and ends at 5, and the
  shared/private parent cases. Inspecting the live handle uses a
  `-Wl,--wrap=sqlite3_open_v2` link argument for that executable.
- `tests/test-conference-web-sessions.c` verifies that a profile root under a
  `0777` parent is refused. Its fixtures, and those in
  `tests/test-conference-web-flow.c` and `tests/test-conference-zoom-web.c`,
  now create the root one level below their temporary directory so the
  fixture's parent is the private temp directory, matching production, instead
  of `/tmp`.

`tests/meson.build` must pass `-Wl,--wrap=sqlite3_open_v2` to
`test-conference-accounts`; the wrapper is otherwise undefined at link time.
