#!/usr/bin/python3
# Self-test for tools/sprite/lease.sh, the Sprite source-tree lease (#78). Runs lease.sh in
# temporary directories (SPRITE_LOCK_DIR, SPRITE_SRC_DIR): no Sprite, no root needed.
# Also checks that sprite.sh reads the Fly.io organisation from SPRITE_ORG (#83).
import fcntl, hashlib, os, re, subprocess, tempfile, time, unittest

root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
LEASE = os.path.join(root, "tools/sprite/lease.sh")
SPRITE_SH = os.path.join(root, "tools/sprite/sprite.sh")
A, B = "a" * 32, "b" * 32
BUSY = 75


class Lease(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = os.path.join(self.tmp.name, "locks")
        self.src = os.path.join(self.tmp.name, "src", "gnome-calendar")
        self.repo = os.path.join(self.tmp.name, "repo")
        git = ["git", "-C", self.repo, "-c", "user.name=t", "-c", "user.email=t@example.invalid",
               "-c", "commit.gpgsign=false"]
        subprocess.run(["git", "init", "-q", self.repo], check=True)
        with open(os.path.join(self.repo, "hello.txt"), "w") as f:
            f.write("hello\n")
        subprocess.run(git + ["add", "hello.txt"], check=True)
        subprocess.run(git + ["commit", "-q", "-m", "one"], check=True)
        self.sha = subprocess.run(git + ["rev-parse", "HEAD"], check=True, capture_output=True,
                                  text=True).stdout.strip()
        self.archive = subprocess.run(git + ["archive", self.sha], check=True, capture_output=True).stdout

    def tearDown(self):
        self.tmp.cleanup()

    def env(self, hours="2", **extra):
        values = dict(os.environ, SPRITE_LOCK_DIR=self.dir, SPRITE_SRC_DIR=self.src,
                      SPRITE_LOCK_STALE_HOURS=hours)
        values.update(extra)
        return values

    def lease(self, *args, stdin=None, hours="2", **extra):
        return subprocess.run(["bash", LEASE, *args], input=stdin, capture_output=True,
                              env=self.env(hours, **extra))

    def send(self, token):
        digest = hashlib.sha256(self.archive).hexdigest()
        return self.lease("extract", token, self.sha, digest, stdin=self.archive)

    def out(self, r):
        return (r.stdout + r.stderr).decode()

    def set_heartbeat(self, epoch):
        path = os.path.join(self.dir, "gnome-calendar.lease")
        with open(path) as f:
            lines = [l if not l.startswith("heartbeat=") else f"heartbeat={epoch}"
                     for l in f.read().splitlines()]
        with open(path, "w") as f:
            f.write("\n".join(lines) + "\n")

    def test_second_caller_is_refused_with_holder(self):
        self.assertEqual(self.lease("acquire", A, "agent-one", self.sha).returncode, 0)
        r = self.lease("acquire", B, "agent-two", "c" * 40)
        self.assertEqual(r.returncode, BUSY)
        self.assertIn("held by: agent-one", self.out(r))
        self.assertIn(self.sha, self.out(r))
        # The holder may renew; the refused caller cannot run or release.
        self.assertEqual(self.lease("acquire", A, "agent-one", self.sha).returncode, 0)
        self.assertEqual(self.lease("check", B).returncode, BUSY)
        self.assertEqual(self.lease("release", B).returncode, BUSY)
        self.assertEqual(self.lease("check", A, "running development").returncode, 0)

    def test_release_frees_it(self):
        self.lease("acquire", A, "agent-one", self.sha)
        self.assertEqual(self.lease("release", A).returncode, 0)
        self.assertIn("lease free", self.out(self.lease("status")))
        self.assertEqual(self.lease("acquire", B, "agent-two", self.sha).returncode, 0)

    def test_force_release(self):
        self.lease("acquire", A, "agent-one", self.sha)
        r = self.lease("release", "--force")
        self.assertEqual(r.returncode, 0)
        self.assertIn("agent-one", self.out(r))
        self.assertEqual(self.lease("acquire", B, "agent-two", self.sha).returncode, 0)

    def test_stale_lease_is_broken_with_message(self):
        self.lease("acquire", A, "agent-one", self.sha)
        self.set_heartbeat(int(time.time()) - 3 * 3600)
        self.assertIn("stale", self.out(self.lease("status")))
        r = self.lease("acquire", B, "agent-two", self.sha)
        self.assertEqual(r.returncode, 0)
        self.assertIn("Breaking stale lease", self.out(r))
        self.assertIn("agent-one", self.out(r))
        self.assertEqual(self.lease("check", A).returncode, BUSY)
        # Same age, longer limit: still held.
        self.set_heartbeat(int(time.time()) - 3 * 3600)
        self.assertEqual(self.lease("acquire", A, "agent-one", self.sha, hours="4").returncode, BUSY)

    def test_extract_needs_the_lease_and_checks_the_archive(self):
        digest = hashlib.sha256(self.archive).hexdigest()
        self.assertEqual(self.lease("extract", A, self.sha, digest, stdin=self.archive).returncode, BUSY)
        self.lease("acquire", A, "agent-one", self.sha)
        bad = self.lease("extract", A, self.sha, "0" * 64, stdin=self.archive)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("differs", self.out(bad))
        wrong = self.lease("extract", A, "d" * 40, digest, stdin=self.archive)
        self.assertNotEqual(wrong.returncode, 0)
        self.assertFalse(os.path.exists(self.src))
        ok = self.lease("extract", A, self.sha, digest, stdin=self.archive)
        self.assertEqual(ok.returncode, 0, self.out(ok))
        self.assertTrue(os.path.exists(os.path.join(self.src, "hello.txt")))
        line = self.lease("built-line").stdout.decode()
        self.assertTrue(line.startswith(f"== built commit {self.sha} (git archive sha256 {digest}, sent by agent-one"), line)

    def test_inputs_are_validated(self):
        self.assertEqual(self.lease("acquire", "nope", "x", self.sha).returncode, 2)
        self.assertEqual(self.lease("acquire", A, "x", "HEAD").returncode, 2)
        self.assertEqual(self.lease("acquire", A, "x", self.sha, hours="0").returncode, 2)
        r = self.lease("acquire", A, "evil\nheartbeat=0", self.sha)
        self.assertEqual(r.returncode, 0)
        with open(os.path.join(self.dir, "gnome-calendar.lease")) as f:
            lease = f.read()
        self.assertEqual(sum(l.startswith("heartbeat=") for l in lease.splitlines()), 1)

    def test_concurrent_acquires_get_one_winner(self):
        # The delay widens the window between "is it free?" and the write: without the
        # flock guard every caller would see a free lease and win.
        tokens = [f"{i:032x}" for i in range(1, 6)]
        procs = [subprocess.Popen(["bash", LEASE, "acquire", t, f"agent-{i}", self.sha],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  env=self.env(SPRITE_LOCK_TEST_DELAY="0.5"))
                 for i, t in enumerate(tokens)]
        codes = sorted(p.wait() for p in procs)
        self.assertEqual(codes, [0] + [BUSY] * 4)

    def test_guard_timeout_reads_as_busy(self):
        os.makedirs(self.dir)
        with open(os.path.join(self.dir, "gnome-calendar.lock"), "w") as guard:
            fcntl.flock(guard, fcntl.LOCK_EX)
            r = self.lease("acquire", A, "agent-one", self.sha, SPRITE_LOCK_GUARD_WAIT="1")
        self.assertEqual(r.returncode, BUSY, self.out(r))

    def test_ready_needs_the_leased_commit_in_the_tree(self):
        self.lease("acquire", A, "agent-one", self.sha)
        self.assertEqual(self.lease("ready", A, "running development").returncode, BUSY)
        self.assertEqual(self.send(A).returncode, 0)
        self.assertEqual(self.lease("ready", A, "running development").returncode, 0)
        self.assertEqual(self.lease("ready", B, "running development").returncode, BUSY)
        # A renewal for another commit whose send then fails leaves nothing runnable.
        self.lease("acquire", A, "agent-one", "e" * 40)
        self.assertNotEqual(self.send(A).returncode, 0)
        self.assertEqual(self.lease("ready", A, "running development").returncode, BUSY)

    def test_failed_extract_forgets_the_previous_commit(self):
        self.lease("acquire", A, "agent-one", self.sha)
        self.assertEqual(self.send(A).returncode, 0)
        digest = hashlib.sha256(self.archive).hexdigest()
        r = self.lease("extract", A, self.sha, digest, stdin=self.archive[:len(self.archive) // 2])
        self.assertNotEqual(r.returncode, 0)
        # Checksum failed before the tree was touched, so the record still matches the tree.
        self.assertIn(self.sha, self.lease("built-line").stdout.decode())
        # An archive that passes both checks but breaks mid-extraction (cut after the
        # pax header and the file header): no send record may survive to name a commit.
        cut = self.archive[:1536]
        r = self.lease("extract", A, self.sha, hashlib.sha256(cut).hexdigest(), stdin=cut)
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn("differs", self.out(r))
        self.assertIn("UNKNOWN", self.lease("built-line").stdout.decode())
        self.assertEqual(self.lease("ready", A, "running development").returncode, BUSY)

    def test_unknown_built_line(self):
        self.assertIn("UNKNOWN", self.lease("built-line").stdout.decode())

    def test_dangerous_src_dir_is_rejected_before_removal(self):
        self.lease("acquire", A, "agent-one", self.sha)
        digest = hashlib.sha256(self.archive).hexdigest()
        for bad_src in ("/", "/srv", "/srv/src", "/srv/src/", "/srv/src/..",
                        "/srv/src/gnome-calendar/..", "/tmp", "/tmp/",
                        "/tmp/a/../b", "/etc/calendar", "relative/dir"):
            with self.subTest(bad_src=bad_src):
                r = self.lease("extract", A, self.sha, digest, stdin=self.archive, SPRITE_SRC_DIR=bad_src)
                self.assertEqual(r.returncode, 2, self.out(r))
                self.assertIn("unsafe SPRITE_SRC_DIR", self.out(r))


class SpriteOrg(unittest.TestCase):
    """sprite.sh takes the Fly.io organisation from SPRITE_ORG only (#83): a stand-in
    `sprite` on PATH records each call, so no Sprite and no account are needed."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.repo = os.path.join(self.tmp.name, "repo")
        subprocess.run(["git", "init", "-q", self.repo], check=True)
        bin_dir = os.path.join(self.tmp.name, "bin")
        os.mkdir(bin_dir)
        self.calls = os.path.join(self.tmp.name, "calls")
        fake = os.path.join(bin_dir, "sprite")
        with open(fake, "w") as f:
            # `mktemp -d` is answered like the Sprite would: a fresh directory name.
            f.write('#!/bin/bash\nprintf "%s\\n" "$*" >> "$SPRITE_TEST_CALLS"\n'
                    'case "$*" in\n'
                    '  *" mktemp -d "*) echo "${SPRITE_TEST_STAGE:-/tmp/sprite-stage.TESTDIR123}" ;;\n'
                    '  *" check "*) exit "${SPRITE_TEST_CHECK_RC:-0}" ;;\n'
                    '  *" extract "*) exit "${SPRITE_TEST_EXTRACT_RC:-0}" ;;\n'
                    'esac\n')
        os.chmod(fake, 0o755)
        self.path = bin_dir + os.pathsep + os.environ.get("PATH", "")

    def tearDown(self):
        self.tmp.cleanup()

    def sprite_sh(self, *args, **extra):
        env = {k: v for k, v in os.environ.items() if k not in ("SPRITE_ORG", "SPRITE_NAME")}
        env.update(PATH=self.path, SPRITE_TEST_CALLS=self.calls, SPRITE_LOCK_OWNER="test", **extra)
        return subprocess.run(["bash", SPRITE_SH, *args], cwd=self.repo, capture_output=True,
                              text=True, env=env)

    def sprite_calls(self):
        if not os.path.exists(self.calls):
            return []
        with open(self.calls) as f:
            return f.read().splitlines()

    def test_unset_org_stops_before_any_sprite_call(self):
        for args in (["status"], ["send", "--wait"], ["run"], ["release", "--force"],
                     ["setup", "--wait"], ["fetch", "/srv/logs/x"]):
            for extra in ({}, {"SPRITE_ORG": ""}):
                with self.subTest(args=args, env=extra):
                    r = self.sprite_sh(*args, **extra)
                    self.assertEqual(r.returncode, 2, r.stderr)
                    self.assertIn("SPRITE_ORG is not set", r.stderr)
                    self.assertIn("tools/sprite/README.md", r.stderr)
                    self.assertEqual(self.sprite_calls(), [])

    def test_org_and_name_come_from_the_environment(self):
        r = self.sprite_sh("status", SPRITE_ORG="example-org")
        self.assertEqual(r.returncode, 0, r.stderr)
        r = self.sprite_sh("status", SPRITE_ORG="example-org", SPRITE_NAME="example-sprite")
        self.assertEqual(r.returncode, 0, r.stderr)
        calls = [c for c in self.sprite_calls() if " mktemp " not in c and " rm " not in c]
        self.assertEqual(len(calls), 2, calls)
        self.assertTrue(calls[0].startswith("-o example-org -s gnome-calendar exec "), calls[0])
        self.assertTrue(calls[1].startswith("-o example-org -s example-sprite exec "), calls[1])

    def test_staging_is_a_mktemp_directory_not_a_fixed_tmp_name(self):
        """Everything uploaded goes under sudo, so it must live in a directory the Sprite
        made with `mktemp -d`, never in a predictable /tmp/sprite-*-$$ name (a planted file
        or symlink there would run as root)."""
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "commit.gpgsign=false"]
        subprocess.run(git + ["-C", self.repo, "commit", "-q", "--allow-empty", "-m", "one"], check=True)
        for args in (["status"], ["send"], ["run"], ["setup"]):
            if os.path.exists(self.calls):
                os.remove(self.calls)
            with self.subTest(args=args):
                self.sprite_sh(*args, SPRITE_ORG="example-org")
                calls = self.sprite_calls()
                self.assertTrue(any(" mktemp -d " in c for c in calls), calls)
                uploads = [c for c in calls if " --file " in c]
                self.assertTrue(uploads, calls)
                for c in uploads:
                    for dest in re.findall(r"--file \S+?:(\S+)", c):
                        self.assertTrue(dest.startswith("/tmp/sprite-stage.TESTDIR123/"), c)
                for c in calls:
                    for bad in ("/tmp/sprite-lease", "/tmp/sprite-run", "/tmp/sprite-setup",
                                "/tmp/setup.sh", "/tmp/bwrap-wrap.py"):
                        self.assertNotIn(bad, c)
                self.assertTrue(any(" rm -rf -- /tmp/sprite-stage.TESTDIR123" in c for c in calls), calls)

    def test_mkstage_rejects_malformed_stage_paths(self):
        for bad_stage in ("/tmp/sprite-stage.short", "/tmp/sprite-stage.TESTDIR123/../etc", "/var/tmp/sprite-stage.TESTDIR123"):
            if os.path.exists(self.calls):
                os.remove(self.calls)
            with self.subTest(bad_stage=bad_stage):
                r = self.sprite_sh("status", SPRITE_ORG="example-org", SPRITE_TEST_STAGE=bad_stage)
                self.assertEqual(r.returncode, 1, r.stderr)
                self.assertFalse(any(" rm -rf " in c for c in self.sprite_calls()))

    def test_send_releases_newly_acquired_lease_on_extract_failure(self):
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "commit.gpgsign=false"]
        subprocess.run(git + ["-C", self.repo, "commit", "-q", "--allow-empty", "-m", "one"], check=True)
        r = self.sprite_sh("send", SPRITE_ORG="example-org", SPRITE_TEST_CHECK_RC="75", SPRITE_TEST_EXTRACT_RC="1")
        self.assertEqual(r.returncode, 1, r.stderr)
        calls = self.sprite_calls()
        self.assertTrue(any(" acquire " in c for c in calls), calls)
        self.assertTrue(any(" extract " in c for c in calls), calls)
        self.assertTrue(any(" release " in c for c in calls), calls)

    def test_checkpoint_takes_a_comment(self):
        r = self.sprite_sh("checkpoint", SPRITE_ORG="example-org")
        self.assertEqual(r.returncode, 2)
        self.assertEqual(self.sprite_calls(), [])
        r = self.sprite_sh("checkpoint", "before dependency upgrade", SPRITE_ORG="example-org")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.sprite_calls(),
                         ["-o example-org -s gnome-calendar checkpoint create --comment before dependency upgrade"])
        r = self.sprite_sh("checkpoint", "x")
        self.assertEqual(r.returncode, 2)
        self.assertIn("SPRITE_ORG is not set", r.stderr)

    def test_usage_needs_no_org(self):
        r = self.sprite_sh()
        self.assertEqual(r.returncode, 2)
        self.assertIn("sprite.sh setup", r.stderr)
        self.assertNotIn("SPRITE_ORG", r.stderr)
        self.assertEqual(self.sprite_calls(), [])


if __name__ == "__main__":
    unittest.main()
