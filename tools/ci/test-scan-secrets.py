#!/usr/bin/python3
# Self-test for tools/ci/scan-secrets.py, plus the scan of the repository's tracked files. The
# credential-shaped strings are assembled at run time so this file itself stays clean.
import os, re, subprocess, tempfile, unittest

here = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(here, "scan-secrets.py")


def scan(text, filename="sample.txt"):
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, filename)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text + "\n")
        r = subprocess.run(["python3", "-I", TOOL, "--files", filename],
                           capture_output=True, text=True, cwd=d)
        return r.returncode, r.stderr


class ScanSecrets(unittest.TestCase):
    def test_detects_credential_shapes(self):
        samples = {
            "key": "-----BEGIN " + "OPENSSH PRIVATE KEY-----",
            "github": "gh" + "p_" + "a" * 36,
            "aws": "AK" + "IA" + "A" * 16,
            "slack": "xox" + "b-" + "1" * 12,
            "url": "https://admin:hunter22" + "@host.invalid/x",
            "assign": 'api_key = "' + "Ab1" * 10 + '"',
            "path": "cache in /ho" + "me/alice/.cache/x",
            "slashless_path": "home is /ho" + "me/alice",
            "slashless_macos_path": "dir=/Us" + "ers/bob",
        }
        for name, text in samples.items():
            with self.subTest(name):
                rc, err = scan(text)
                self.assertEqual(rc, 1, err)
                self.assertNotIn(text, err)

    def test_detects_circleci_token(self):
        token = "CCIPRJ_" + "a" * 30
        rc, err = scan("circle-token=" + token, filename="docs/x.md")
        self.assertEqual(rc, 1, err)
        self.assertNotIn(token, err)

    def test_detects_circleci_personal_token(self):
        token = "CCIPAT_" + "a" * 30
        rc, err = scan("circle-token=" + token, filename="docs/x.md")
        self.assertEqual(rc, 1, err)
        self.assertNotIn(token, err)
        # The badge exception stays pinned to the CCIPRJ_ token only.
        badge = ("https://dl.circleci.com/status-badge/img/gh/mtharpe/gnome-calendar/"
                 "tree/main.svg?style=svg&circle-token=")
        rc, err = scan(badge + token, filename="README.md")
        self.assertEqual(rc, 1, err)

    def test_badge_exception_is_narrow(self):
        # The exception is pinned to the real badge token's digest, so any other
        # token fails even on a README.md badge line. The real token passes through
        # Repository.test_tracked_files_are_clean.
        token = "CCIPRJ_" + "b" * 30
        badge = ("https://dl.circleci.com/status-badge/img/gh/mtharpe/gnome-calendar/"
                 "tree/main.svg?style=svg&circle-token=")
        rc, err = scan(badge + token, filename="README.md")
        self.assertEqual(rc, 1, err)
        rc, err = scan("circle-token=" + token, filename="README.md")
        self.assertEqual(rc, 1, err)
        rc, err = scan(badge + token, filename="tools/x.md")
        self.assertEqual(rc, 1, err)

    def test_badge_line_allows_only_the_pinned_token(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location("scan_secrets", TOOL)
        tool = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tool)
        badge = ("https://dl.circleci.com/status-badge/img/gh/mtharpe/gnome-calendar/"
                 "tree/main.svg?style=svg&circle-token=")
        with open(os.path.join(here, "..", "..", "README.md"), encoding="utf-8") as f:
            real = next(line for line in f if "dl.circleci.com/status-badge/img/" in line)
        self.assertTrue(tool.is_allowed("README.md", "CircleCI token", real))
        other = "CCIPRJ_" + "c" * 30
        self.assertFalse(tool.is_allowed("README.md", "CircleCI token", badge + other))
        self.assertFalse(tool.is_allowed("README.md", "CircleCI token", real.rstrip("\n") + " " + other))
        self.assertFalse(tool.is_allowed("docs/x.md", "CircleCI token", real))
        self.assertFalse(tool.is_allowed("README.md", "GitHub token", real))

    def test_scans_svg_and_skips_uppercase_binary_suffix(self):
        secret = "gh" + "p_" + "b" * 36
        rc, err = scan(f"<svg><!-- {secret} --></svg>", filename="icon.svg")
        self.assertEqual(rc, 1, err)
        self.assertNotIn(secret, err)
        rc, err = scan(f"<svg><!-- {secret} --></svg>", filename="ICON.SVG")
        self.assertEqual(rc, 1, err)
        self.assertEqual(scan(secret, filename="IMAGE.PNG")[0], 0)

    def test_placeholders_pass(self):
        for text in ("user@example.com", "/ho" + "me/user/.config", "/ho" + "me/user", "/ho" + "me/runner/work",
                     "token = $GITHUB_TOKEN", "gh" + "p_PLACEHOLDER", 'password = "changeme"',
                     "https://user:pass@example.org/x", "export SPRITE_ORG=<your-fly-org>"):
            with self.subTest(text):
                self.assertEqual(scan(text)[0], 0)


class Repository(unittest.TestCase):
    def test_tracked_files_are_clean(self):
        r = subprocess.run(["python3", "-I", TOOL], capture_output=True, text=True, cwd=here)
        self.assertEqual(r.returncode, 0, r.stderr)
        m = re.match(r"^(\d+) tracked files scanned, no secrets found\s*$", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertGreaterEqual(int(m.group(1)), 100, r.stdout)


if __name__ == "__main__":
    unittest.main()
