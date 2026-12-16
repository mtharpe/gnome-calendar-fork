# Debugging Sprite

Policy (user decision 2026-11-29): CircleCI (`.circleci/config.yml`) is the
official check. This Fly.io Sprite is for debugging and quick rebuilds; nothing
builds or tests on the development machine. A ticket counts as verified when the
CircleCI pipeline on its pushed branch passes.

The Sprite is `gnome-calendar` (override with `SPRITE_NAME`) in the Fly.io organisation
named by `SPRITE_ORG`, which has no default: the repository names no organisation. Keep its
URL private (`auth: sprite`). Never destroy it or restore a checkpoint without the user.

## Setup

`sprite.sh` reads the organisation from `SPRITE_ORG`. When it is unset, every command
except the usage text stops at once with exit code 2, before taking any lease, and says so.
Set it once in your shell profile, so every terminal and agent shell gets it:

```sh
sprite org list                                    # organisations your `sprite login` can reach
echo 'export SPRITE_ORG=<your-fly-org>' >> ~/.bashrc   # or a file in ~/.bashrc.d/
```

Open a new terminal (or restart the agents) so they see it. For a single command,
`SPRITE_ORG=<your-fly-org> tools/sprite/sprite.sh status` works too.

## Use

```sh
tools/sprite/sprite.sh setup [--wait]                 # once: tooling, SDK, workarounds
tools/sprite/sprite.sh send [--wait] [<commit>]       # take the lease, replace the code with git archive <commit>
tools/sprite/sprite.sh run [--keep] [development|public|private]   # build + test, then give the lease back
tools/sprite/sprite.sh release [--force]              # give the lease back
tools/sprite/sprite.sh status                         # who holds the lease, which commit is on the Sprite
tools/sprite/sprite.sh fetch /srv/logs/<file>
tools/sprite/sprite.sh checkpoint "<comment>"          # snapshot the Sprite
```

Take a checkpoint with a comment before dependency upgrades or bulk refactors, and after a
milestone. Never restore a checkpoint (or destroy the Sprite) without the owner's
confirmation: a restore throws away everything on the Sprite since, including another
agent's lease and sent tree. The helper only creates checkpoints; restoring stays a manual,
owner-confirmed step.

## One user at a time (the lease)

There is one source tree (`/srv/src/gnome-calendar`) and one set of build directories on
the Sprite, so two agents sending at once overwrite each other's code (#78). `send` therefore
takes a lease on the Sprite, held through `run`:

- The lease is `/srv/locks/gnome-calendar.lease` (owner, commit, start time, last
  heartbeat, state), changed only under `flock` on `/srv/locks/gnome-calendar.lock`.
- The owner is the worktree: `sprite.sh` keeps a random token in that worktree's git dir
  (`git rev-parse --git-path sprite-lease-token`). The label others see is
  `user@host worktree-name`; set `SPRITE_LOCK_OWNER` (for example to your agent name) to change it.
  Two agents sharing one worktree would share that token: each sets its own
  `SPRITE_LOCK_TOKEN` (32 lowercase hex digits, for example `openssl rand -hex 16`).
- If someone else holds it, `send`, `run` and `setup` stop at once with exit code 75 and
  print the holder, its commit, since when and its last heartbeat. With `--wait`, `send` and
  `setup` retry every `SPRITE_LOCK_POLL` seconds (default 60) until it is free. If the guard
  `flock` itself stays taken for 60 s, that also counts as busy (75), so `--wait` keeps waiting.
- `send` again from the same worktree renews the lease. `run` builds only for the holder,
  and only when the tree holds the lease's commit (a failed or partial `send` leaves no send
  record, so `run` asks for a new `send`). It releases the lease when it ends, whatever the
  exit code; `run --keep` holds it for another run (for example `development` then
  `release`), then `sprite.sh release`. `setup` uses a lease the worktree already holds and
  leaves it held; otherwise it takes one and gives it back.
- Stale rule: a lease whose last heartbeat (send, run start) is older than
  `SPRITE_LOCK_STALE_HOURS` (default 2) is broken by the next `send`/`setup`, which prints
  "Breaking stale lease" and the old holder. If your run was interrupted, `sprite.sh release`
  frees it at once; `release --force` frees someone else's, so ask them first.
- On the Sprite, `send` checks the archive's sha256 and the commit id `git archive`
  embeds before replacing the tree, and records what it sent in
  `/srv/locks/gnome-calendar.sent`. The first line of every run log is
  `== built commit <sha> (git archive sha256 <sum>, sent by <owner> at <time>)`.
- `fetch` reads files and needs no lease. `SPRITE_LOCK_DIR` and `SPRITE_SRC_DIR` point
  `lease.sh` at scratch directories; they are for testing the lease (CI runs
  `tools/ci/test-sprite-lease.py`), and `run` always builds `/srv/src/gnome-calendar`.

`run` is `./build.sh` with the same test judging as CI (`tools/ci/check-test-results.py`,
`known-failures.txt`, `min-tests.txt`); a good result ends with
a summary line of the form `N tests: ... ok, ... known failures, 0 new failures, ... skipped`.
The counts change as tests are added: the floor is `tools/ci/min-tests.txt`, the known
failures are in `tools/ci/known-failures.txt`, and neither is repeated here (a flaky test may
move between ok and known failures). `private` (alias `release`) builds the owner's `org.gnome.Calendar` drop-in: this Sprite is
the only place it is built, since CI refuses it (#73, docs/development/app-ids.md). A release run writes
`calendar.flatpak`, `gnome-calendar-custom.tar.xz` and `install.sh` under
`/srv/src/gnome-calendar/dist/`. Cold builds take 3 to 5 minutes, warm ones about the same.

## Secrets and code

- Code goes over stdin as `git archive <commit>`: tracked files only, no `.git`, no
  untracked files, no credentials. The Sprite gets no GitHub access, no `gh`, no SSH key,
  and never pushes. Never send the live EDS/Zoom fixture or any credential.
- The scripts contain no secrets, no Sprite URL and no organisation name.

## What the setup works around (Sprite only)

- Everything runs as root: bubblewrap refuses the Sprite user's ambient capabilities.
- `bwrap-wrap.py` (set as `FLATPAK_BWRAP`): the Sprite masks parts of `/proc`, so bwrap
  cannot mount a fresh proc ("too revealing"); the wrapper binds `/proc` instead, also
  inside flatpak's `--args FD`. It runs `flatpak-validate-icon` directly because glycin
  starts a nested sandbox and hangs forever inside this one.
- `/etc/localtime` points at `UTC`; with Ubuntu's `Etc/UTC` the `conference-editor` test
  sees "14:00 (UTC)" instead of "14:00". CI does the same.
- `CALENDAR_CI=1` skips the container-only checks in `tools/container-flatpak.sh`,
  `tools/run-release-sdk-tests.sh` and `tools/package-calendar.py`, as in the workflows
  (`build.sh` has no check of its own; it goes through `tools/container-flatpak.sh`).
  It also keeps flatpak-builder's output on the terminal instead of `builder.log`.
- `bwrap-wrap.py` stops scanning at `--`: it rewrites `--proc` (and reads `--args FD`, from
  top-level argv only) in bwrap's own options, and passes the sandboxed command's
  arguments after `--` through untouched.

## Pitfalls

- A file uploaded with `--file` loses its executable bit; the scripts are run with
  `bash` and the wrapper is installed with `install -m 755`.
- The `sprite exec` shell is not root: the scripts use `sudo`.
