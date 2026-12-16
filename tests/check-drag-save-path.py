#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reject direct calendar writes from view drags.

The event editor and the three view drop handlers must use the shared save path
(gcal_event_save_async via gcal_event_save_move_async) so a moved series gets
the same conference planning, SEQUENCE settlement and conflict checks.
"""

import pathlib
import re
import sys

C_TOKEN = re.compile(
    r"""("(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|(/\*.*?\*/)|(//[^\n]*)""",
    re.DOTALL,
)
FORBIDDEN = re.compile(r"\bgcal_manager_(?:update|move|create|remove)_event\w*\s*\(")


def strip_c_comments(text: str) -> str:
    def replace(match: re.Match) -> str:
        if match.group(1) is not None:
            return match.group(1)
        return re.sub(r"[^\n]", " ", match.group(0))

    return C_TOKEN.sub(replace, text)


def main(views_root: str) -> int:
    problems = []

    for path in sorted(pathlib.Path(views_root).rglob("*.c")):
        raw = path.read_text(errors="ignore")
        cleaned = strip_c_comments(raw)
        lines = raw.splitlines()
        for match in FORBIDDEN.finditer(cleaned):
            number = cleaned.count("\n", 0, match.start()) + 1
            snippet = lines[number - 1].strip() if number <= len(lines) else match.group(0).strip()
            problems.append(f"{path}:{number}: {snippet}")

    if problems:
        sys.stderr.write(
            "View drops write the calendar directly instead of the shared save path:\n"
        )
        sys.stderr.write("\n".join(problems) + "\n")
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
