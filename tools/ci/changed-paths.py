#!/usr/bin/python3
# Decides whether the heavy suites must run; prints "heavy=true" or "heavy=false".
#
#   changed-paths.py EVENT [RANGE]   (run inside the checkout)
#
# Only a pull_request with a computable diff can be light; every other event (push,
# workflow_dispatch, workflow_call, ...) is heavy, so a cancelled code push followed by a
# docs-only push can never leave code untested. The diff is taken with --no-renames, so a
# rename shows both its old and new path (src/x.c -> docs/x.md still touches src/x.c).
# Only Markdown documentation counts as light: anything else, including workflow, tool,
# test and translation files and non-Markdown files under docs/, is heavy. An empty or
# failed diff is heavy.
import re, subprocess, sys

# docs/development/custom-calendar.md is copied into the release package, so it is heavy.
LIGHT = re.compile(r"^(?!docs/development/custom-calendar\.md$)(docs/(.*/)?[^/]+\.md|[^/]*\.md|LICENSE[^/]*|COPYING[^/]*)$")


def heavy(names):
    names = [n.strip() for n in names if n.strip()]
    return not names or any(not LIGHT.match(n) for n in names)


def decide(event, rng):
    if event != "pull_request" or not rng:
        return True
    r = subprocess.run(["git", "diff", "--no-renames", "--name-only", rng],
                       capture_output=True, text=True)
    return r.returncode != 0 or heavy(r.stdout.splitlines())


if __name__ == "__main__":
    event = sys.argv[1] if len(sys.argv) > 1 else ""
    rng = sys.argv[2] if len(sys.argv) > 2 else ""
    print("heavy=" + ("true" if decide(event, rng) else "false"))
