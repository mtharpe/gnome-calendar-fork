#!/usr/bin/env python3
"""Judge the GLib TAP cases inside one meson test of a testlog.json.

Usage: check-tap-cases.py --test NAME [--min-cases N] <testlog.json>

meson runs a GLib test binary as one test and records only its exit code, so a
case that calls g_test_skip() (or is marked TODO/incomplete) passes unseen. This
reads the binary's TAP output from the log's "stdout" and fails when:
- the test is missing from the log, or printed no TAP plan ("1..N");
- the plan skips the whole binary ("1..0 # SKIP ...") or the output says "Bail out!";
- any case is "not ok", or has a SKIP or TODO directive. As TAP says, the
  directive is matched case-insensitively by prefix, so "# SKIPPED", "# skip:"
  and "# Todo" count too;
- an indented (TAP14 subtest) result is "not ok" or skipped. Only results at the
  start of a line count toward the plan; a subtest's parent reports its own line;
- the number of "ok"/"not ok" lines differs from the plan (a crash mid-run);
- fewer than N cases ran (--min-cases), so a case dropped from the binary fails.

Used by the wayland-popover job (.github/workflows/tests.yml) for event-popover;
tools/ci/test-check-tap-cases.py self-tests it.
"""
import argparse
import json
import pathlib
import re
import sys

PLAN = re.compile(r"^1\.\.(\d+)\s*(?:#\s*(.*))?$")
RESULT = re.compile(r"^(\s*)(not ok|ok)\b\s*(\d+)?\s*([^#]*?)\s*(?:#\s*(.*))?$")
BAIL = re.compile(r"^\s*Bail out!", re.IGNORECASE)
DIRECTIVE = re.compile(r"^(SKIP|TODO)", re.IGNORECASE)


def find_test(path, name):
    for line in path.read_text().splitlines():
        if not line.strip():
            continue
        entry = json.loads(line)
        if entry.get("name", "").split(":", 1)[-1].strip() == name:
            return entry
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--test", required=True, help="meson test name, e.g. event-popover")
    parser.add_argument("--min-cases", type=int, default=1)
    parser.add_argument("testlog", type=pathlib.Path)
    args = parser.parse_args()

    if not args.testlog.is_file():
        raise SystemExit(f"Test log not found: {args.testlog}")
    entry = find_test(args.testlog, args.test)
    if entry is None:
        print(f"FAIL: {args.test} is not in {args.testlog}")
        return 1

    plan = None
    ok = 0
    problems = []
    sub_problems = []
    bailed = None
    for line in (entry.get("stdout") or "").splitlines():
        # Keep the indentation: it is what tells a TAP14 subtest from a top-level case.
        line = line.rstrip()
        if BAIL.match(line):
            bailed = bailed or line.strip()
            continue
        m = PLAN.match(line)
        if m and plan is None:
            plan = int(m.group(1))
            if m.group(2) and DIRECTIVE.match(m.group(2).strip()):
                sub_problems.append(f"PLAN SKIP: whole binary skipped # {m.group(2).strip()}")
            continue
        m = RESULT.match(line)
        if not m:
            continue
        indent, status, _num, desc, directive = m.groups()
        directive = (directive or "").strip()
        d = DIRECTIVE.match(directive)
        kind = d.group(1).upper() if d else ""
        if status == "not ok":
            problem = f"NOT OK: {desc}" + (f" # {directive}" if directive else "")
        elif kind:
            problem = f"{kind}: {desc} # {directive}"
        else:
            problem = None
        if indent:
            if problem:
                sub_problems.append(f"subtest {problem}")
        elif problem:
            problems.append(problem)
        else:
            ok += 1

    total = ok + len(problems)
    problems += sub_problems
    if bailed:
        problems.append(f"BAIL OUT: {bailed}")
    print(f"{args.test}: {ok}/{plan if plan is not None else '?'} TAP cases ok, "
          f"{len(problems)} not ok/skipped (meson result {entry.get('result')})")
    for p in problems:
        print(f"  {p}")
    failed = bool(problems)
    if plan is None:
        print("  FAIL: no TAP plan line (1..N) in the test's stdout")
        failed = True
    elif total != plan:
        print(f"  FAIL: {total} results for a plan of {plan} (the binary stopped early?)")
        failed = True
    if total < args.min_cases:
        print(f"  FAIL: {total} cases ran, fewer than --min-cases {args.min_cases}")
        failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
