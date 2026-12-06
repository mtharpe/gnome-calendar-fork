#!/usr/bin/env python3
"""Self-test for check-test-results.py with inline meson testlog fixtures.

Run by the sdk-tests job (.github/workflows/tests.yml); no build needed:
    python3 tools/ci/test-check-test-results.py
"""
import json
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
CHECKER = HERE / "check-test-results.py"


def log(**results):
    return "\n".join(json.dumps({"name": f"calendar:{n.replace('_', '-')}", "result": r})
                     for n, r in results.items()) + "\n"


BASE = dict(a="OK", b="OK", c="OK", flaky="FAIL", conference_web_flow="SKIP", conference_zoom_web="SKIP")


def run(tmp, text, known="flaky\n", skips="conference-web-flow\nconference-zoom-web\n", extra=()):
    (tmp / "log.json").write_text(text)
    (tmp / "known.txt").write_text(known)
    args = [sys.executable, str(CHECKER), "--min-tests", "6", *extra]
    if skips is not None:
        (tmp / "skips.txt").write_text(skips)
        args += ["--skips", str(tmp / "skips.txt")]
    else:
        args += ["--skips", str(tmp / "missing-skips.txt")]
    p = subprocess.run(args + [str(tmp / "log.json"), str(tmp / "known.txt")], capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def main():
    failures = []

    def check(name, cond, out):
        print(("ok   " if cond else "FAIL ") + name)
        if not cond:
            failures.append(name)
            print(out)

    with tempfile.TemporaryDirectory() as t:
        tmp = pathlib.Path(t)
        rc, out = run(tmp, log(**BASE))
        check("expected skips and a known failure pass", rc == 0 and "2 skipped (0 unexpected)" in out, out)

        rc, out = run(tmp, log(**BASE, d="SKIP"))
        check("a third skip fails", rc == 1 and "UNEXPECTED SKIP: d" in out, out)

        # A swap keeps the count at 2 but must still fail.
        rc, out = run(tmp, log(**{**BASE, "conference_web_flow": "OK"}, d="SKIP"))
        check("a swapped skip fails", rc == 1 and "UNEXPECTED SKIP: d" in out, out)

        rc, out = run(tmp, log(**{**BASE, "conference_web_flow": "OK"}))
        check("a listed test that ran only gets a note",
              rc == 0 and "conference-web-flow is in the expected-skips list but ran (OK)" in out, out)

        rc, out = run(tmp, log(**BASE), skips="")
        check("an empty skips file allows no skips", rc == 1 and out.count("UNEXPECTED SKIP") == 2, out)

        rc, out = run(tmp, log(**BASE), skips=None)
        check("a missing skips file is an error", rc != 0 and "Skips file not found" in out, out)

        rc, out = run(tmp, log(**{**BASE, "a": "FAIL"}))
        check("a new failure still fails", rc == 1 and "NEW FAILURE: a" in out, out)

        rc, out = run(tmp, log(a="OK", b="OK", c="OK", flaky="FAIL", conference_web_flow="SKIP"))
        check("too few tests still fails", rc == 1 and "TOO FEW TESTS" in out, out)

    # The real lists next to the checker parse and the default skips file exists.
    check("expected-skips.txt exists", (HERE / "expected-skips.txt").is_file(), "")
    if failures:
        print(f"{len(failures)} failed: {', '.join(failures)}")
        return 1
    print("all passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
