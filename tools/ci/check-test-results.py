#!/usr/bin/env python3
"""Fail only on test failures that are not in the known-failures list.

Usage: check-test-results.py [--min-tests N] [--skips PATH] <testlog.json> [known-failures.txt]

Used by CI (.github/workflows/tests.yml) and by the flatpak-builder test step of
./build.sh (tools/run-build-sdk-tests.sh), so both apply the same rules.

Reads meson's testlog.json (one JSON object per line). A test that failed,
timed out or errored and is not listed is a new failure: exit 1. Listed tests
that failed are reported, and listed tests that passed are noted so the list
can be trimmed. A log with no results at all is an error, so a build or setup
problem cannot pass as "no new failures". With --min-tests, a log with fewer
tests than N also fails, so a test that vanished from the build cannot pass
silently. N counts every result (ok, known failures and skips), because it exists
to catch tests that vanish. N defaults to the number in min-tests.txt next to this
script; raise it when tests are added, lower it only when one is removed on purpose.

A SKIP result is allowed only for tests named in expected-skips.txt (--skips): any
other skip is "UNEXPECTED SKIP" and fails, so a test that starts skipping cannot
hide inside --min-tests. A listed test that did not skip only gets a note. A
missing skips file is an error; an empty one means no skips are allowed.
"""
import argparse
import json
import pathlib
import sys

BAD = {"FAIL", "TIMEOUT", "ERROR", "UNEXPECTEDPASS"}


def load_known(path):
    names = set()
    for line in pathlib.Path(path).read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            names.add(line)
    return names


def load_skips(path):
    path = pathlib.Path(path)
    if not path.is_file():
        raise SystemExit(f"Skips file not found: {path}")
    return load_known(path)


def default_min_tests():
    path = pathlib.Path(__file__).with_name("min-tests.txt")
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            return int(line)
    raise SystemExit(f"No number in {path}")


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--min-tests", type=int, default=None,
                        help="fail when fewer tests ran (default: min-tests.txt)")
    parser.add_argument("--skips", type=pathlib.Path,
                        default=pathlib.Path(__file__).with_name("expected-skips.txt"),
                        help="tests allowed to SKIP (default: expected-skips.txt)")
    parser.add_argument("log", type=pathlib.Path)
    parser.add_argument("known", nargs="?", type=pathlib.Path,
                        default=pathlib.Path(__file__).with_name("known-failures.txt"))
    args = parser.parse_args(argv[1:])
    log = args.log
    if args.min_tests is None:
        args.min_tests = default_min_tests()
    known = load_known(args.known)
    expected_skips = load_skips(args.skips)
    results = {}
    for line in log.read_text().splitlines():
        if line.strip():
            entry = json.loads(line)
            results[entry["name"].split(":", 1)[-1]] = entry["result"]
    if not results:
        print(f"No test results in {log}.", file=sys.stderr)
        return 1
    new = sorted(n for n, r in results.items() if r in BAD and n not in known)
    allowed = sorted(n for n, r in results.items() if r in BAD and n in known)
    fixed = sorted(n for n, r in results.items() if r not in BAD and n in known and r in {"OK", "EXPECTEDFAIL"})
    skipped = sorted(n for n, r in results.items() if r == "SKIP")
    unexpected = [n for n in skipped if n not in expected_skips]
    unskipped = sorted(n for n in expected_skips if n in results and results[n] != "SKIP")
    print(f"{len(results)} tests: {sum(r == 'OK' for r in results.values())} ok, "
          f"{len(allowed)} known failures, {len(new)} new failures, {len(skipped)} skipped "
          f"({len(unexpected)} unexpected)")
    for name in allowed:
        print(f"  known failure: {name} ({results[name]})")
    for name in fixed:
        print(f"  note: {name} is in the known list but passed; consider removing it")
    for name in new:
        print(f"  NEW FAILURE: {name} ({results[name]})")
    for name in unexpected:
        print(f"  UNEXPECTED SKIP: {name}")
    for name in unskipped:
        print(f"  note: {name} is in the expected-skips list but ran ({results[name]}); consider removing it")
    too_few = len(results) < args.min_tests
    if too_few:
        print(f"  TOO FEW TESTS: {len(results)} ran, at least {args.min_tests} expected")
    return 1 if new or unexpected or too_few else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
