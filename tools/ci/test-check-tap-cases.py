#!/usr/bin/env python3
"""Self-test for check-tap-cases.py with inline meson testlog fixtures.

Run by the wayland-tests job (.circleci/config.yml); no build needed:
    python3 tools/ci/test-check-tap-cases.py
"""
import json
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
CHECKER = HERE / "check-tap-cases.py"


def tap(*lines, plan=None):
    body = list(lines)
    n = plan if plan is not None else len(body)
    return "\n".join(["# random seed: R02S0", f"1..{n}", "# Start of popover tests", *body,
                      "# End of popover tests"]) + "\n"


def run(tmp, stdout, name="event-popover", min_cases=3, result="OK"):
    entry = {"name": f"calendar:{name}", "result": result, "stdout": stdout}
    other = {"name": "calendar:other", "result": "OK", "stdout": "1..1\nnot ok 1 /x\n"}
    (tmp / "log.json").write_text(json.dumps(other) + "\n" + json.dumps(entry) + "\n")
    p = subprocess.run([sys.executable, str(CHECKER), "--test", "event-popover",
                        "--min-cases", str(min_cases), str(tmp / "log.json")],
                       capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def main():
    failures = []

    def check(name, cond, out):
        print(("ok   " if cond else "FAIL ") + name)
        if not cond:
            failures.append(name)
            print(out)

    good = ["ok 1 /popover/a", "ok 2 /popover/b", "ok 3 /popover/c"]
    with tempfile.TemporaryDirectory() as t:
        tmp = pathlib.Path(t)
        rc, out = run(tmp, tap(*good))
        check("all cases ok passes", rc == 0 and "3/3 TAP cases ok" in out, out)

        rc, out = run(tmp, tap("ok 1 /popover/a", "ok 2 /popover/b # SKIP no portal", "ok 3 /popover/c"))
        check("a skipped case fails", rc == 1 and "SKIP: /popover/b" in out, out)

        rc, out = run(tmp, tap("ok 1 /popover/a", "not ok 2 /popover/b # TODO later", "ok 3 /popover/c"))
        check("a TODO case fails", rc == 1 and "NOT OK: /popover/b" in out, out)

        rc, out = run(tmp, tap("ok 1 /popover/a", "not ok 2 /popover/b", "ok 3 /popover/c"))
        check("a failed case fails", rc == 1 and "NOT OK: /popover/b" in out, out)

        rc, out = run(tmp, tap(*good[:2], plan=3), min_cases=2)
        check("a short run fails against its plan", rc == 1 and "2 results for a plan of 3" in out, out)

        rc, out = run(tmp, tap(*good), min_cases=4)
        check("fewer cases than --min-cases fail", rc == 1 and "fewer than --min-cases 4" in out, out)

        rc, out = run(tmp, "\n".join(good) + "\n")
        check("no plan fails", rc == 1 and "no TAP plan" in out, out)

        rc, out = run(tmp, tap(*good), name="something-else")
        check("a missing test fails", rc == 1 and "is not in" in out, out)

        # #70: directive variants, as TAP matches them (case-insensitive prefix).
        for variant in ("# SKIPPED not run", "# skip: no portal", "# Skip", "#SKIP"):
            rc, out = run(tmp, tap("ok 1 /popover/a", f"ok 2 /popover/b {variant}", "ok 3 /popover/c"))
            check(f"a '{variant}' case fails", rc == 1 and "SKIP: /popover/b" in out, out)
        rc, out = run(tmp, tap("ok 1 /popover/a", "ok 2 /popover/b # todo later", "ok 3 /popover/c"))
        check("a lower-case todo case fails", rc == 1 and "TODO: /popover/b" in out, out)

        rc, out = run(tmp, "1..0 # SKIP no display\n", min_cases=0)
        check("a skipped plan (1..0 # SKIP) fails", rc == 1 and "PLAN SKIP" in out, out)

        rc, out = run(tmp, tap("ok 1 /popover/a", "Bail out! compositor died", plan=3), min_cases=1)
        check("Bail out! fails", rc == 1 and "BAIL OUT: Bail out! compositor died" in out, out)

        rc, out = run(tmp, tap(*good, "Bail out! late"))
        check("Bail out! after a full plan still fails", rc == 1 and "BAIL OUT" in out, out)

        # TAP14 subtests are indented; their parent reports the top-level line.
        sub_ok = ["# Subtest: /popover/group", "    1..2", "    ok 1 /popover/group/x",
                  "    ok 2 /popover/group/y", "ok 1 /popover/group"]
        rc, out = run(tmp, tap(*sub_ok, "ok 2 /popover/b", "ok 3 /popover/c", plan=3))
        check("passing indented subtests count only their parent", rc == 0 and "3/3 TAP cases ok" in out, out)

        sub_skip = ["# Subtest: /popover/group", "    1..2", "    ok 1 /popover/group/x # SKIP",
                    "    ok 2 /popover/group/y", "ok 1 /popover/group"]
        rc, out = run(tmp, tap(*sub_skip, "ok 2 /popover/b", "ok 3 /popover/c", plan=3))
        check("a skipped indented subtest fails", rc == 1 and "subtest SKIP: /popover/group/x" in out, out)

        sub_fail = ["# Subtest: /popover/group", "    1..1", "    not ok 1 /popover/group/x",
                    "ok 1 /popover/group"]
        rc, out = run(tmp, tap(*sub_fail, "ok 2 /popover/b", "ok 3 /popover/c", plan=3))
        check("a failed indented subtest fails", rc == 1 and "subtest NOT OK: /popover/group/x" in out, out)

        sub_plan_skip = ["# Subtest: /popover/group", "    1..0 # SKIP no portal",
                         "ok 1 /popover/group"]
        rc, out = run(tmp, tap(*sub_plan_skip, "ok 2 /popover/b", "ok 3 /popover/c", plan=3))
        check("a skipped indented subtest plan (1..0 # SKIP) fails",
              rc == 1 and "subtest PLAN SKIP" in out, out)

        for bad_result in ("FAIL", "TIMEOUT", "SKIP", "ERROR"):
            rc, out = run(tmp, tap(*good), result=bad_result)
            check(f"non-OK meson result ({bad_result}) fails even with clean TAP",
                  rc == 1 and "expected 'OK'" in out, out)

    # --cases-from-source derives the floor from the C source.
    with tempfile.TemporaryDirectory() as t:
        tmp = pathlib.Path(t)
        (tmp / "t.c").write_text(
            "/* g_test_add (\"/x/commented\", ...); */\n"
            "// g_test_add_func (\"/x/line-comment\", f);\n"
            "const char *glob = \"text/*\";\n"
            "char q = '\"';\n"
            "g_test_add_func (\"/x/a\", a);\n"
            "const char *close_pat = \"*/\";\n"
            "g_test_add (\"/x/b\", Fixture, NULL, setup, b, teardown);\n"
            "g_test_add_data_func (\"/x/c\", NULL, c);\n")
        (tmp / "log.json").write_text(json.dumps(
            {"name": "calendar:event-popover", "result": "OK", "stdout": tap(*good[:2])}) + "\n")
        p = subprocess.run([sys.executable, str(CHECKER), "--test", "event-popover",
                            "--cases-from-source", str(tmp / "t.c"), str(tmp / "log.json")],
                           capture_output=True, text=True)
        check("a case missing against the source count fails (2 ran, 3 registered)",
              p.returncode == 1 and "fewer than --min-cases 3" in p.stdout, p.stdout + p.stderr)
        (tmp / "log.json").write_text(json.dumps(
            {"name": "calendar:event-popover", "result": "OK", "stdout": tap(*good)}) + "\n")
        p = subprocess.run([sys.executable, str(CHECKER), "--test", "event-popover",
                            "--cases-from-source", str(tmp / "t.c"), str(tmp / "log.json")],
                           capture_output=True, text=True)
        check("all registered cases ran passes", p.returncode == 0, p.stdout + p.stderr)
        p = subprocess.run([sys.executable, str(CHECKER), "--test", "event-popover",
                            "--cases-from-source", str(tmp / "missing.c"), str(tmp / "log.json")],
                           capture_output=True, text=True)
        check("a missing source file is an error", p.returncode != 0, p.stdout + p.stderr)

    if failures:
        print(f"{len(failures)} self-test(s) failed")
        return 1
    print("check-tap-cases.py self-test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
