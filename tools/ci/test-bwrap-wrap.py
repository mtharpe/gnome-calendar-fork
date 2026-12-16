#!/usr/bin/python3
# Self-test for tools/sprite/bwrap-wrap.py's argv/FD rewrite (#56). Pure Python, no bwrap needed.
import importlib.util, os, sys, unittest
from unittest import mock

root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
spec = importlib.util.spec_from_file_location("bwrap_wrap", os.path.join(root, "tools/sprite/bwrap-wrap.py"))
bw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bw)

def b(*a): return [x.encode() for x in a]
def argv(*a): return bw.walk(b(*a), bw.rewrite_fd)[0]
BIND = ["--bind", "/proc", "/proc"]

class Walk(unittest.TestCase):
    def test_plain_delimiter_leaves_command_alone(self):
        self.assertEqual(argv("--proc", "/proc", "--", "/bin/tool", "--proc", "/x", "--args", "nope"),
                         b(*BIND, "--", "/bin/tool", "--proc", "/x", "--args", "nope"))

    def test_option_value_equal_to_delimiter(self):
        self.assertEqual(argv("--setenv", "SAMPLE", "--", "--proc", "/proc", "--", "/bin/true"),
                         b("--setenv", "SAMPLE", "--", *BIND, "--", "/bin/true"))
        self.assertEqual(argv("--setenv", "--", "V", "--proc", "/proc", "--", "/bin/true"),
                         b("--setenv", "--", "V", *BIND, "--", "/bin/true"))

    def test_no_delimiter(self):
        self.assertEqual(argv("--proc", "/proc", "/bin/true", "--proc", "/x"),
                         b(*BIND, "/bin/true", "--proc", "/x"))
        self.assertEqual(argv("--proc", "/proc"), b(*BIND))

    def test_delimiter_last(self):
        self.assertEqual(argv("--proc", "/proc", "--"), b(*BIND, "--"))
        self.assertEqual(bw.walk(b("--proc", "/proc", "--"))[1], 3)

    def test_nonnumeric_args(self):
        with self.assertRaises(SystemExit): argv("--args", "x", "--", "/bin/true")
        # after the delimiter it belongs to the command and is not read
        self.assertEqual(argv("--", "/bin/true", "--args", "x"), b("--", "/bin/true", "--args", "x"))

    def test_missing_operand(self):
        with self.assertRaises(SystemExit): argv("--proc")

    def test_tail_index(self):
        out, k, unk = bw.walk(b("--proc", "/proc", "--", "x"))
        self.assertEqual(out[k:], b("--", "x"))

    def test_non_proc_target_binds_host_proc(self):
        self.assertEqual(
            argv("--proc", "/newroot/proc", "--", "/bin/true"),
            b("--bind", "/proc", "/newroot/proc", "--", "/bin/true"),
        )

class Unknown(unittest.TestCase):
    def test_unknown_option_passes_rest_through_with_no_boundary(self):
        out, k, unk = bw.walk(b("--proc", "/proc", "--no-such", "/usr/bin/flatpak-validate-icon", "--proc", "/x"))
        self.assertEqual(out, b(*BIND, "--no-such", "/usr/bin/flatpak-validate-icon", "--proc", "/x"))
        self.assertEqual(k, len(out)); self.assertTrue(unk)

    def test_unknown_option_in_fd_data(self):
        r = os.memfd_create("t")
        self.addCleanup(os.close, r)
        os.write(r, b"--no-such\0--proc\0/proc\0")
        out_fd = int(bw.rewrite_fd(str(r).encode())[0])
        self.addCleanup(os.close, out_fd)
        os.lseek(out_fd, 0, os.SEEK_SET)
        self.assertEqual(os.read(out_fd, 100).split(b"\0")[:-1], b("--no-such", "--proc", "/proc"))

class Main(unittest.TestCase):
    def run_main(self, *a):
        with mock.patch.object(bw.os, "execv", side_effect=SystemExit(0)) as ex:
            with self.assertRaises(SystemExit): bw.main(list(a))
        return ex.call_args[0]

    def test_unknown_option_never_reaches_the_validator_shortcut(self):
        path, args = self.run_main("--no-such", "/usr/bin/flatpak-validate-icon")
        self.assertEqual(path, "/usr/bin/bwrap")
        self.assertEqual(args, b("bwrap", "--no-such", "/usr/bin/flatpak-validate-icon"))

    def test_validator_after_delimiter_runs_directly(self):
        path, args = self.run_main("--proc", "/proc", "--", "/usr/bin/flatpak-validate-icon", "--proc", "/y")
        self.assertEqual(path, b"/usr/bin/flatpak-validate-icon")
        self.assertEqual(args, b("/usr/bin/flatpak-validate-icon", "--proc", "/y"))

    def test_option_value_delimiter_then_validator(self):
        path, args = self.run_main("--setenv", "A", "--", "--", "/usr/bin/flatpak-validate-icon")
        self.assertEqual(path, b"/usr/bin/flatpak-validate-icon")

    def test_ordinary_command_goes_to_bwrap_with_proc_rewritten(self):
        path, args = self.run_main("--proc", "/proc", "--", "/bin/true")
        self.assertEqual((path, args), ("/usr/bin/bwrap", b("bwrap", *BIND, "--", "/bin/true")))

    def test_non_system_validator_path_is_not_direct_execed(self):
        for fake in ("/tmp/flatpak-validate-icon", "./flatpak-validate-icon",
                     "/usr/bin/evil-flatpak-validate-icon", "/opt/bin/flatpak-validate-icon"):
            with self.subTest(fake=fake):
                path, args = self.run_main("--proc", "/proc", "--", fake)
                self.assertEqual(path, "/usr/bin/bwrap")
                self.assertEqual(args, b("bwrap", *BIND, "--", fake))
        for allowed in ("/usr/libexec/flatpak-validate-icon", "/usr/bin/flatpak-validate-icon",
                        "/usr/lib/flatpak/flatpak-validate-icon"):
            with self.subTest(allowed=allowed):
                path, args = self.run_main("--proc", "/proc", "--", allowed)
                self.assertEqual(path, allowed.encode())
                self.assertEqual(args, [allowed.encode()])

class MainFD(unittest.TestCase):
    def _track_rewrite_fd(self):
        orig = bw.rewrite_fd

        def tracked(fdarg):
            nfd_bytes, unknown = orig(fdarg)
            self.addCleanup(os.close, int(nfd_bytes))
            return nfd_bytes, unknown

        return mock.patch.object(bw, "rewrite_fd", side_effect=tracked)

    def test_unknown_option_in_args_fd_never_reaches_the_validator_shortcut(self):
        r = os.memfd_create("t")
        self.addCleanup(os.close, r)
        os.write(r, b"--no-such\0")
        with self._track_rewrite_fd(), mock.patch.object(bw.os, "execv", side_effect=SystemExit(0)) as ex:
            with self.assertRaises(SystemExit):
                bw.main(["--args", str(r), "/usr/bin/flatpak-validate-icon"])
        path, args = ex.call_args[0]
        self.assertEqual(path, "/usr/bin/bwrap")
        self.assertEqual(args[0], b"bwrap"); self.assertEqual(args[-1], b"/usr/bin/flatpak-validate-icon")

    def test_known_args_fd_still_allows_the_validator_shortcut(self):
        r = os.memfd_create("t")
        self.addCleanup(os.close, r)
        os.write(r, b"--proc\0/proc\0")
        with self._track_rewrite_fd(), mock.patch.object(bw.os, "execv", side_effect=SystemExit(0)) as ex:
            with self.assertRaises(SystemExit):
                bw.main(["--args", str(r), "--", "/usr/bin/flatpak-validate-icon"])
        self.assertEqual(ex.call_args[0][0], b"/usr/bin/flatpak-validate-icon")

class FD(unittest.TestCase):
    def feed(self, items):
        r = os.memfd_create("t")
        out_fd = None
        try:
            if items:
                os.write(r, b"\0".join(b(*items)) + b"\0")
            out_fd = int(bw.rewrite_fd(str(r).encode())[0])
            os.lseek(out_fd, 0, os.SEEK_SET)
            data = os.read(out_fd, 65536)
            return data.split(b"\0")[:-1] if data else []
        finally:
            os.close(r)
            if out_fd is not None:
                os.close(out_fd)

    def test_empty_args_fd_stays_empty(self):
        r = os.memfd_create("t")
        self.addCleanup(os.close, r)
        out_fd = int(bw.rewrite_fd(str(r).encode())[0])
        self.addCleanup(os.close, out_fd)
        os.lseek(out_fd, 0, os.SEEK_SET)
        self.assertEqual(os.read(out_fd, 64), b"")

    def test_fd_rewrites_and_stops(self):
        self.assertEqual(self.feed(["--proc", "/proc", "--", "--proc", "/x"]),
                         b(*BIND, "--", "--proc", "/x"))

    def test_fd_option_value_delimiter(self):
        self.assertEqual(self.feed(["--setenv", "S", "--", "--proc", "/proc"]),
                         b("--setenv", "S", "--", *BIND))

    def test_fd_no_delimiter_and_trailing(self):
        self.assertEqual(self.feed(["--proc", "/proc"]), b(*BIND))
        self.assertEqual(self.feed(["--proc", "/proc", "--"]), b(*BIND, "--"))

    def test_top_level_args_roundtrip(self):
        r = os.memfd_create("t")
        self.addCleanup(os.close, r)
        os.write(r, b"--proc\0/proc\0")
        out = bw.walk(b("--args", str(r), "--", "/bin/true"), bw.rewrite_fd)[0]
        out_fd = int(out[1])
        self.addCleanup(os.close, out_fd)
        self.assertEqual(out[0], b"--args"); self.assertEqual(out[2:], b("--", "/bin/true"))
        os.lseek(out_fd, 0, os.SEEK_SET)
        self.assertEqual(os.read(out_fd, 100).split(b"\0")[:-1], b(*BIND))

if __name__ == "__main__":
    unittest.main()
