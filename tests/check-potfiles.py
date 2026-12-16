#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every source file with a translatable string must be listed in POTFILES.in."""

import pathlib
import re
import sys

CALL = re.compile(r"(?<![A-Za-z0-9_])(_|N_|C_|NC_|Q_|ngettext|g_dngettext|g_dpgettext2)\s*\(")
BLUEPRINT_CALL = re.compile(r"(?<![A-Za-z0-9_])(_|C_)\s*\(")


def main(root: str) -> int:
    root = pathlib.Path(root)
    listed = {
        line.strip()
        for line in (root / "po/POTFILES.in").read_text().splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    }

    nonexistent = [entry for entry in sorted(listed) if not (root / entry).is_file()]

    missing = []
    for path in sorted((root / "src").rglob("*")):
        if path.suffix not in (".c", ".h", ".blp"):
            continue
        pattern = BLUEPRINT_CALL if path.suffix == ".blp" else CALL
        relative = str(path.relative_to(root))
        if pattern.search(path.read_text(errors="ignore")) and relative not in listed:
            missing.append(relative)

    failed = False
    if nonexistent:
        sys.stderr.write(
            "Entries in po/POTFILES.in not found on disk:\n"
            + "\n".join(nonexistent)
            + "\n"
        )
        failed = True

    if missing:
        sys.stderr.write(
            "Translatable sources missing from po/POTFILES.in:\n"
            + "\n".join(missing)
            + "\n"
        )
        failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
