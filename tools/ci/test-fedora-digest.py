#!/usr/bin/python3
# Fails when the pinned Fedora image digests in .circleci/config.yml differ from each other,
# and self-tests tools/ci/fedora-digest.py on a scratch copy.
import os, shutil, subprocess, tempfile, unittest

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(os.path.dirname(here))
TOOL = os.path.join(here, "fedora-digest.py")
NEW = "b" * 64


def run(*args):
    return subprocess.run(["python3", "-I", TOOL, *args], capture_output=True, text=True)


class FedoraDigest(unittest.TestCase):
    def test_repository_pins_agree(self):
        r = run("--check")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("3 Fedora pins agree", r.stdout)

    def scratch(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        shutil.copytree(os.path.join(root, ".circleci"), os.path.join(tmp.name, ".circleci"))
        return tmp.name

    def test_bump_rewrites_every_place(self):
        d = self.scratch()
        r = run("--root", d, NEW)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("3 pins now at", r.stdout)
        check = run("--root", d, "--check")
        self.assertEqual(check.returncode, 0, check.stderr)
        self.assertIn(NEW, check.stdout)

    def test_mismatch_is_detected(self):
        d = self.scratch()
        path = os.path.join(d, ".circleci", "config.yml")
        with open(path) as f:
            text = f.read()
        import re
        with open(path, "w") as f:
            f.write(re.sub(r"(fedora:[0-9]+@sha256:)[0-9a-f]{64}", r"\g<1>" + "c" * 64, text, count=1))
        r = run("--root", d, "--check")
        self.assertEqual(r.returncode, 1)
        self.assertIn("disagree", r.stderr)

    def test_bad_digest_is_refused(self):
        self.assertEqual(run("--root", self.scratch(), "sha256:nothex").returncode, 2)


if __name__ == "__main__":
    unittest.main()
