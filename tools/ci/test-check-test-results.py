#!/usr/bin/env python3
"""Self-test for check-test-results.py with inline meson testlog fixtures.

Run by the ci-self-tests job (.circleci/config.yml); no build needed:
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


def run(tmp, text, known="flaky\n", skips="conference-web-flow\nconference-zoom-web\n", extra=(),
        exclusions="# none\n"):
    (tmp / "log.json").write_text(text)
    (tmp / "known.txt").write_text(known)
    (tmp / "excl.txt").write_text(exclusions)
    extra = (*extra, "--exclusions", str(tmp / "excl.txt"))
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

        rc, out = run(tmp, log(**BASE, e="OK"), extra=("--exact",))
        check("--exact fails when a test was added without a bump",
              rc == 1 and "TOO MANY TESTS: 7 ran, exactly 6 expected" in out, out)

        rc, out = run(tmp, log(**BASE), extra=("--exact",))
        check("--exact passes at the exact count", rc == 0, out)

        rc, out = run(tmp, log(**BASE, e="OK"))
        check("without --exact more tests than the floor pass", rc == 0, out)

        rc, out = run(tmp, log(**BASE, pkg="FAIL"), exclusions="pkg: runs build.sh, refuses the sandbox\n")
        check("an excluded test may fail and its reason is printed",
              rc == 0 and "excluded: pkg (FAIL): runs build.sh" in out and "1 excluded" in out, out)

        rc, out = run(tmp, log(**BASE, pkg="FAIL"), exclusions="other: not this one\n")
        check("a failure outside the exclusions still fails", rc == 1 and "NEW FAILURE: pkg" in out, out)

        rc, out = run(tmp, log(**BASE), exclusions="pkg\n")
        check("an exclusion without a reason is an error", rc != 0 and "expected 'name: reason'" in out, out)

        rc, out = run(tmp, log(**BASE), exclusions="pkg:  \n")
        check("an exclusion with an empty reason is an error", rc != 0 and "expected 'name: reason'" in out, out)

        rc, out = run(tmp, log(**BASE), exclusions="flaky: also known\n")
        check("a name in both lists is an error", rc != 0 and "Both known failures and permanent exclusions" in out, out)

        rc, out = run(tmp, log(**{**BASE, "a": "EXPECTEDFAIL"}))
        check("EXPECTEDFAIL is allowed", rc == 0, out)

        for status in ("INTERRUPT", "UNKNOWN", ""):
            rc, out = run(tmp, log(**{**BASE, "a": status}))
            check(f"unrecognized result {status!r} fails closed",
                  rc == 1 and f"NEW FAILURE: a ({status})" in out, out)

        dup_log = log(**{**BASE, "a": "FAIL"}) + json.dumps({"name": "calendar:a", "result": "OK"}) + "\n"
        rc, out = run(tmp, dup_log)
        check("duplicate test names fail closed", rc == 1 and "Duplicate test results" in out and "a" in out, out)

    # The real lists next to the checker parse and the default skips file exists.
    check("expected-skips.txt exists", (HERE / "expected-skips.txt").is_file(), "")
    excl = HERE / "permanent-exclusions.txt"
    check("permanent-exclusions.txt parses, every entry with a reason", excl.is_file() and subprocess.run(
        [sys.executable, "-c", "import importlib.util,sys;s=importlib.util.spec_from_file_location('c',sys.argv[1]);"
         "m=importlib.util.module_from_spec(s);s.loader.exec_module(m);print(len(m.load_exclusions(sys.argv[2])))",
         str(CHECKER), str(excl)], capture_output=True, text=True).returncode == 0, "")
    if failures:
        print(f"{len(failures)} failed: {', '.join(failures)}")
        return 1
    print("all passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
