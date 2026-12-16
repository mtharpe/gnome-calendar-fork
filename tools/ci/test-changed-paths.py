#!/usr/bin/python3
# Self-test for tools/ci/changed-paths.py: only a pull request that touches nothing but
# Markdown documentation skips the heavy suites; anything else (or nothing known) runs them.
import os, subprocess, tempfile, unittest

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "changed-paths.py")


def run(cwd, *args):
    r = subprocess.run(["python3", "-I", TOOL, *args], cwd=cwd, capture_output=True, text=True,
                       check=True)
    return r.stdout.strip()


def git(cwd, *args):
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                    "-c", "commit.gpgsign=false", *args], cwd=cwd, check=True,
                   capture_output=True)


class ChangedPaths(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name
        git(self.d, "init", "-q")
        os.makedirs(os.path.join(self.d, "src"))
        os.makedirs(os.path.join(self.d, "docs"))
        with open(os.path.join(self.d, "src/x.c"), "w") as f:
            f.write("int main(void) { return 0; }\n" * 20)
        with open(os.path.join(self.d, "README.md"), "w") as f:
            f.write("hi\n")
        git(self.d, "add", "-A")
        git(self.d, "commit", "-q", "-m", "base")
        git(self.d, "tag", "base")

    def tearDown(self):
        self.tmp.cleanup()

    def pr(self):
        git(self.d, "add", "-A")
        git(self.d, "commit", "-q", "-m", "change")
        return run(self.d, "pull_request", "base...HEAD")

    def test_docs_only_pr_is_light(self):
        with open(os.path.join(self.d, "README.md"), "a") as f:
            f.write("more\n")
        with open(os.path.join(self.d, "docs/a.md"), "w") as f:
            f.write("a\n")
        self.assertEqual(self.pr(), "heavy=false")

    def test_code_pr_is_heavy(self):
        with open(os.path.join(self.d, "src/x.c"), "a") as f:
            f.write("/* c */\n")
        self.assertEqual(self.pr(), "heavy=true")

    def test_rename_code_to_docs_is_heavy(self):
        os.rename(os.path.join(self.d, "src/x.c"), os.path.join(self.d, "docs/x.md"))
        self.assertEqual(self.pr(), "heavy=true")

    def test_deleting_code_is_heavy(self):
        os.remove(os.path.join(self.d, "src/x.c"))
        self.assertEqual(self.pr(), "heavy=true")

    def test_push_is_always_heavy(self):
        # A cancelled code push followed by a docs-only push must not skip the tests.
        with open(os.path.join(self.d, "README.md"), "a") as f:
            f.write("more\n")
        git(self.d, "add", "-A")
        git(self.d, "commit", "-q", "-m", "docs")
        for event in ("push", "workflow_dispatch", "workflow_call", ""):
            with self.subTest(event=event):
                self.assertEqual(run(self.d, event, "HEAD~1..HEAD"), "heavy=true")

    def test_non_markdown_docs_files_are_heavy(self):
        for name in ("docs/a.txt", "docs/a.png", "docs/a.svg", "docs/build.sh", "docs/a.md.py"):
            with self.subTest(name=name):
                os.makedirs(os.path.dirname(os.path.join(self.d, name)), exist_ok=True)
                with open(os.path.join(self.d, name), "w") as f:
                    f.write("x\n")
                self.assertEqual(self.pr(), "heavy=true")
                git(self.d, "reset", "-q", "--hard", "base")

    def test_other_files_are_heavy(self):
        for name in (".circleci/config.yml", "tools/ci/x.py", "tests/test-a.c",
                     "po/uk.po", "meson.build", "src/sub.md.c",
                     "docs/development/custom-calendar.md"):
            with self.subTest(name=name):
                os.makedirs(os.path.dirname(os.path.join(self.d, name)), exist_ok=True)
                with open(os.path.join(self.d, name), "w") as f:
                    f.write("x\n")
                self.assertEqual(self.pr(), "heavy=true")
                git(self.d, "reset", "-q", "--hard", "base")
                git(self.d, "clean", "-qfd")

    def test_unknown_diff_is_heavy(self):
        self.assertEqual(run(self.d, "pull_request", "nosuchref...HEAD"), "heavy=true")
        self.assertEqual(run(self.d, "pull_request", "base...HEAD"), "heavy=true")  # empty


if __name__ == "__main__":
    unittest.main()
