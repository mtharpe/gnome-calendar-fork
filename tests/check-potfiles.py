#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every source file with a translatable string must be listed in POTFILES.in."""

import pathlib
import re
import sys

CALL = re.compile(r"(?<![A-Za-z0-9_])(_|N_|C_)\s*\(")
BLUEPRINT_CALL = re.compile(r"(?<![A-Za-z0-9_])_\s*\(")


def main(root: str) -> int:
    root = pathlib.Path(root)
    listed = {
        line.strip()
        for line in (root / "po/POTFILES.in").read_text().splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    }

    missing = []
    for path in sorted((root / "src").rglob("*")):
        if path.suffix not in (".c", ".blp"):
            continue
        pattern = CALL if path.suffix == ".c" else BLUEPRINT_CALL
        relative = str(path.relative_to(root))
        if pattern.search(path.read_text(errors="ignore")) and relative not in listed:
            missing.append(relative)

    if missing:
        sys.stderr.write(
            "Translatable sources missing from po/POTFILES.in:\n"
            + "\n".join(missing)
            + "\n"
        )
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
