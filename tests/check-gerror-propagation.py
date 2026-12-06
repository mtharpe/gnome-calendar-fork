#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reject g_autoptr (GError) values passed to g_propagate_error by value.

g_propagate_error (dest, src) transfers ownership of src to *dest; it does not
clear the caller's variable. If src is an autoptr, the cleanup at scope exit
frees the same GError again. Propagate with g_steal_pointer instead.
"""

import pathlib
import re
import sys

AUTOPTR = re.compile(r"g_autoptr\s*\(\s*GError\s*\)\s*(\w+)")
PROPAGATE = re.compile(r"g_propagate_error\s*\(([^;]*)\)", re.S)
IDENT = re.compile(r"(\w+)\s*$")


def main(source_root: str) -> int:
    problems = []

    for path in sorted(pathlib.Path(source_root).rglob("*.c")):
        text = path.read_text(errors="ignore")
        autoptrs = set(AUTOPTR.findall(text))
        if not autoptrs:
            continue

        for match in PROPAGATE.finditer(text):
            args = match.group(1)
            pieces = [piece.strip() for piece in args.split(",", 1)]
            if len(pieces) != 2:
                continue
            argument = pieces[1]
            if "g_steal_pointer" in argument:
                continue
            ident = IDENT.search(argument)
            if not ident or ident.group(1) not in autoptrs:
                continue
            line = text.count("\n", 0, match.start()) + 1
            problems.append(f"{path}:{line}: {match.group(0).strip()}")

    if problems:
        sys.stderr.write(
            "g_autoptr (GError) passed to g_propagate_error without ownership transfer:\n"
        )
        sys.stderr.write("\n".join(problems) + "\n")
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
