#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reject direct calendar writes from view drags.

The event editor and the three view drop handlers must use the shared save path
(gcal_event_save_async via gcal_event_save_move_async) so a moved series gets
the same conference planning, SEQUENCE settlement and conflict checks.
"""

import pathlib
import sys

FORBIDDEN = "gcal_manager_update_event ("


def main(views_root: str) -> int:
    problems = []

    for path in sorted(pathlib.Path(views_root).rglob("*.c")):
        for number, line in enumerate(path.read_text(errors="ignore").splitlines(), 1):
            stripped = line.lstrip()
            if FORBIDDEN in line and not stripped.startswith(("*", "//")):
                problems.append(f"{path}:{number}: {stripped}")

    if problems:
        sys.stderr.write(
            "View drops write the calendar directly instead of the shared save path:\n"
        )
        sys.stderr.write("\n".join(problems) + "\n")
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
