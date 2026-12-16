#!/usr/bin/env python3
"""Fail only on test failures that are not in the known-failures list.

Usage: check-test-results.py [--min-tests N] [--exact] [--skips PATH] [--exclusions PATH]
                             <testlog.json> [known-failures.txt]

Used by CI (.circleci/config.yml) and by the flatpak-builder test step of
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

With --exact, more tests than N also fail ("TOO MANY TESTS"), so a test added to
the build without raising min-tests.txt cannot pass unnoticed: the number is then
the exact count of tests that run, not only a floor. CI uses it.

A test named in permanent-exclusions.txt (--exclusions) may fail for ever, for a
reason that is not a bug (for example a script that refuses to run in the Flatpak
sandbox). Each line is "name: reason"; a line without a reason is an error, and a
name may not also be in known-failures.txt. Failures that are not permanent
belong in known-failures.txt, never here.

A SKIP result is allowed only for tests named in expected-skips.txt (--skips): any
other skip is "UNEXPECTED SKIP" and fails, so a test that starts skipping cannot
hide inside --min-tests. A listed test that did not skip only gets a note. A
missing skips file is an error; an empty one means no skips are allowed.
"""
import argparse
import json
import pathlib
import sys

GOOD = {"OK", "EXPECTEDFAIL"}
ALLOWED_STATUSES = GOOD | {"SKIP"}


def load_known(path):
    names = set()
    for line in pathlib.Path(path).read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            names.add(line)
    return names


def load_exclusions(path):
    """Read "name: reason" lines; every exclusion must say why."""
    path = pathlib.Path(path)
    if not path.is_file():
        raise SystemExit(f"Exclusions file not found: {path}")
    names = {}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        name, sep, reason = line.partition(":")
        name, reason = name.strip(), reason.strip()
        if not sep or not name or not reason:
            raise SystemExit(f"{path}:{number}: expected 'name: reason', got {line!r}")
        names[name] = reason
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
    parser.add_argument("--exact", action="store_true",
                        help="also fail when more tests ran than --min-tests (a test was added without a bump)")
    parser.add_argument("--exclusions", type=pathlib.Path,
                        default=pathlib.Path(__file__).with_name("permanent-exclusions.txt"),
                        help="tests that may fail for ever, with a reason (default: permanent-exclusions.txt)")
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
    excluded = load_exclusions(args.exclusions)
    both = sorted(known & set(excluded))
    if both:
        raise SystemExit(f"Both known failures and permanent exclusions: {', '.join(both)}")
    results = {}
    duplicates = set()
    for line in log.read_text().splitlines():
        if line.strip():
            entry = json.loads(line)
            name = entry["name"].split(":", 1)[-1]
            if name in results:
                duplicates.add(name)
            results[name] = entry["result"]
    if not results:
        print(f"No test results in {log}.", file=sys.stderr)
        return 1
    if duplicates:
        print(f"Duplicate test results in {log}: {', '.join(sorted(duplicates))}", file=sys.stderr)
        return 1
    new = sorted(n for n, r in results.items() if r not in ALLOWED_STATUSES and n not in known and n not in excluded)
    permanent = sorted(n for n, r in results.items() if r not in ALLOWED_STATUSES and n in excluded)
    allowed = sorted(n for n, r in results.items() if r not in ALLOWED_STATUSES and n in known)
    fixed = sorted(n for n, r in results.items() if r in GOOD and n in known)
    skipped = sorted(n for n, r in results.items() if r == "SKIP")
    unexpected = [n for n in skipped if n not in expected_skips]
    unskipped = sorted(n for n in expected_skips if n in results and results[n] != "SKIP")
    print(f"{len(results)} tests: {sum(r == 'OK' for r in results.values())} ok, "
          f"{len(allowed)} known failures, {len(permanent)} excluded, {len(new)} new failures, {len(skipped)} skipped "
          f"({len(unexpected)} unexpected)")
    for name in allowed:
        print(f"  known failure: {name} ({results[name]})")
    for name in permanent:
        print(f"  excluded: {name} ({results[name]}): {excluded[name]}")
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
    too_many = args.exact and len(results) > args.min_tests
    if too_many:
        print(f"  TOO MANY TESTS: {len(results)} ran, exactly {args.min_tests} expected; "
              f"raise tools/ci/min-tests.txt for the test you added")
    return 1 if new or unexpected or too_few or too_many else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
