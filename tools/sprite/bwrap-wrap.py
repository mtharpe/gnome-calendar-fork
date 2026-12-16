#!/usr/bin/python3
# Sprite-only workaround (installed as /srv/bwrap-wrap.py by setup.sh). The Sprite masks parts of /proc, so bwrap
# cannot mount a fresh proc ("too revealing"). flatpak hands bwrap its arguments through
# `--args FD`; rewrite `--proc /proc` to `--bind /proc /proc` in them and re-exec bwrap.
# Options are walked with their argument counts, as bubblewrap's parse_args_recurse does, so
# only a `--` (or the first non-option argument) in option position ends the scan: an option
# VALUE equal to `--` (`--setenv X --`) does not, and the sandboxed command's own arguments
# are passed through untouched.
import os, sys

# Argument count of every bwrap option that takes arguments (see NO_ARGS for the rest).
OPT_ARGS = {}
for _n, _opts in (
    (1, "--args --argv0 --userns --userns2 --pidns --uid --gid --hostname --chdir --unsetenv "
        "--lock-file --sync-fd --remount-ro --exec-label --file-label --proc --dev --tmpfs "
        "--mqueue --dir --seccomp --add-seccomp-fd --block-fd --userns-block-fd --info-fd "
        "--json-status-fd --cap-add --cap-drop --size --perms --overlay-src --tmp-overlay "
        "--ro-overlay --umask"),
    (2, "--bind --bind-try --dev-bind --dev-bind-try --ro-bind --ro-bind-try --bind-fd "
        "--ro-bind-fd --setenv --symlink --file --bind-data --ro-bind-data --chmod"),
    (3, "--overlay"),
):
    for _o in _opts.split():
        OPT_ARGS[_o.encode()] = _n
# Options without arguments. An option in neither table is unknown: its argument count cannot be
# guessed, so the scan stops there and bwrap, which rejects it, gets the rest untouched.
NO_ARGS = set(o.encode() for o in (
    "--help --version --unshare-all --share-net --unshare-user --unshare-user-try --unshare-ipc "
    "--unshare-pid --unshare-net --unshare-uts --unshare-cgroup --unshare-cgroup-try --clearenv "
    "--new-session --die-with-parent --as-pid-1 --disable-userns --assert-userns-disabled "
    "--level-prefix").split())


def walk(items, on_args=None):
    """Rewrite the bwrap options in items. Returns (out, k, unknown): the new list, the index in it
    where the untouched tail begins (the `--` or the first non-option argument, or the end) and
    whether an unknown option was met (then k is the end, so nothing is taken for the command,
    and bwrap gets to reject the option). on_args(fd) returns (new fd, unknown seen in its data)."""
    out, i, unknown = [], 0, False
    while i < len(items):
        a = items[i]
        if a == b"--" or not a.startswith(b"-"):
            break
        n = OPT_ARGS.get(a)
        if n is None and a not in NO_ARGS:
            # Unknown option: no command boundary is known, so report none (k = the end).
            out += items[i:]
            return out, len(out), True
        n = n or 0
        if a == b"--proc":
            if i + 1 >= len(items):
                sys.exit("bwrap-wrap.py: --proc without a destination argument")
            out += [b"--bind", b"/proc", items[i + 1]]
        elif a == b"--args" and on_args is not None:
            if i + 1 >= len(items):
                sys.exit("bwrap-wrap.py: --args without a file descriptor argument")
            nfd, bad = on_args(items[i + 1])
            unknown = unknown or bad
            out += [b"--args", nfd]
        else:
            out += items[i:i + 1 + n]
        i += 1 + n
    k = len(out)
    out += items[i:]
    return out, (len(out) if unknown else k), unknown


def read_fd_items(fdarg):
    try:
        fd = int(fdarg)
    except ValueError:
        sys.exit("bwrap-wrap.py: --args needs a numeric file descriptor, got %r" % fdarg)
    data = b""
    os.lseek(fd, 0, os.SEEK_SET)
    while True:
        chunk = os.read(fd, 65536)
        if not chunk: break
        data += chunk
    items = data.split(b"\0")
    if items and items[-1] == b"": items.pop()
    return items


def rewrite_fd(fdarg):
    # An argument file is itself walked with the same option rules (bwrap rejects --args inside it).
    items, _, unknown = walk(read_fd_items(fdarg))
    nfd = os.memfd_create("bwrap-args")
    if items:
        buf = memoryview(b"\0".join(items) + b"\0")
        written = 0
        while written < len(buf):
            written += os.write(nfd, buf[written:])
    os.lseek(nfd, 0, os.SEEK_SET)
    os.set_inheritable(nfd, True)
    return str(nfd).encode(), unknown


VALIDATOR_PATHS = (
    b"/usr/libexec/flatpak-validate-icon",
    b"/usr/bin/flatpak-validate-icon",
    b"/usr/lib/flatpak/flatpak-validate-icon",
)


def main(argv):
    res, k, _ = walk([a.encode() for a in argv], rewrite_fd)
    # glycin (gdk-pixbuf loader) inside flatpak-validate-icon starts its own nested sandbox and
    # hangs forever inside this one. The validator only reads a file of our own build tree: run it directly.
    cmd = res[k:]
    if cmd[:1] == [b"--"]: cmd = cmd[1:]
    if cmd and cmd[0] in VALIDATOR_PATHS:
        os.execv(cmd[0], cmd)
    os.execv("/usr/bin/bwrap", [b"bwrap"] + res)


if __name__ == "__main__":
    main(sys.argv[1:])
