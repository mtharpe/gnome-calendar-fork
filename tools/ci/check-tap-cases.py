#!/usr/bin/env python3
"""Judge the GLib TAP cases inside one meson test of a testlog.json.

Usage: check-tap-cases.py --test NAME [--min-cases N] [--cases-from-source FILE.c] <testlog.json>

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
  --cases-from-source derives a floor from the test's C source instead of a number
  kept by hand: the count of g_test_add*() calls outside comments (a case
  registered in a loop only raises the real count, so the floor stays valid).

Used by the wayland-tests job (.circleci/config.yml) for event-popover;
tools/ci/test-check-tap-cases.py self-tests it.
"""
import argparse
import json
import pathlib
import re
import sys

PLAN = re.compile(r"^(\s*)1\.\.(\d+)\s*(?:#\s*(.*))?$")
RESULT = re.compile(r"^(\s*)(not ok|ok)\b\s*(\d+)?\s*([^#]*?)\s*(?:#\s*(.*))?$")
BAIL = re.compile(r"^\s*Bail out!", re.IGNORECASE)
DIRECTIVE = re.compile(r"^(SKIP|TODO)", re.IGNORECASE)


ADD_CALL = re.compile(r"\bg_test_add(?:_func|_data_func|_data_func_full)?\s*\(")
COMMENT = re.compile(
    r"""("(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|/\*.*?\*/|//[^\n]*""",
    re.DOTALL,
)


def cases_in_source(path):
    """Count g_test_add*() calls in a C file, ignoring comments."""
    stripped = COMMENT.sub(lambda m: m.group(1) if m.group(1) is not None else " ", path.read_text())
    return len(ADD_CALL.findall(stripped))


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
    parser.add_argument("--cases-from-source", type=pathlib.Path, default=None,
                        help="C source of the test: its g_test_add*() count is the minimum number of cases")
    parser.add_argument("testlog", type=pathlib.Path)
    args = parser.parse_args()

    if args.cases_from_source is not None:
        if not args.cases_from_source.is_file():
            raise SystemExit(f"Test source not found: {args.cases_from_source}")
        derived = cases_in_source(args.cases_from_source)
        if derived < 1:
            raise SystemExit(f"No g_test_add calls found in {args.cases_from_source}")
        args.min_cases = max(args.min_cases, derived)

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
        if m:
            indent, count, comment = m.groups()
            comment = (comment or "").strip()
            if indent:
                if comment and DIRECTIVE.match(comment):
                    sub_problems.append(f"subtest PLAN SKIP: 1..{count} # {comment}")
            elif plan is None:
                plan = int(count)
                if comment and DIRECTIVE.match(comment):
                    sub_problems.append(f"PLAN SKIP: whole binary skipped # {comment}")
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
    if entry.get("result") != "OK":
        print(f"  FAIL: meson result is {entry.get('result')!r}, expected 'OK'")
        failed = True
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
