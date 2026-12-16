#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reject g_autoptr (GError) values passed to error-transferring APIs without stealing.

g_propagate_error (dest, src), g_propagate_prefixed_error (dest, src, ...), and
g_task_return_error (task, src) transfer ownership of src; they do not clear the
caller's variable. If src is a g_autoptr (GError), cleanup at scope exit frees
the same GError again. Transfer ownership with g_steal_pointer (&name) instead.
"""

import pathlib
import re
import sys

C_LEX = re.compile(
    r"""("(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|/\*.*?\*/|//[^\n]*""",
    re.DOTALL,
)
SCAN_TOKEN = re.compile(
    r"(?P<lbrace>\{)"
    r"|(?P<rbrace>\})"
    r"|(?P<autoptr>\bg_autoptr\s*\(\s*GError\s*\)\s*(?P<var>[A-Za-z_]\w*))"
    r"|(?P<call>\b(?P<func>g_propagate_error|g_propagate_prefixed_error|g_task_return_error)\s*\()",
)
STEAL_RE = re.compile(r"^g_steal_pointer\s*\(\s*&\s*([A-Za-z_]\w*)\s*\)$")
CAST_RE = re.compile(r"^\(\s*(?:const\s+)?GError\s*\*\s*\)\s*")
IDENT_RE = re.compile(r"^([A-Za-z_]\w*)$")


def sanitize_c(text: str) -> str:
    """Replace comments with spaces and blank string/char contents, keeping newlines."""
    def replace(match: re.Match) -> str:
        token = match.group(0)
        if match.group(1) is not None:
            return token[0] + re.sub(r"[^\n]", " ", token[1:-1]) + token[-1]
        return re.sub(r"[^\n]", " ", token)

    return C_LEX.sub(replace, text)


def extract_balanced_args(text: str, open_paren_index: int) -> tuple[list[str], int] | None:
    """Extract top-level comma-separated arguments starting at `(`."""
    depth = 0
    args = []
    start = open_paren_index + 1
    i = open_paren_index
    length = len(text)
    while i < length:
        ch = text[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                args.append(text[start:i].strip())
                return args, i + 1
        elif ch == "," and depth == 1:
            args.append(text[start:i].strip())
            start = i + 1
        i += 1
    return None


def strip_outer_parens(expr: str) -> str:
    expr = expr.strip()
    while expr.startswith("(") and expr.endswith(")"):
        depth = 0
        wraps_all = True
        for i, ch in enumerate(expr):
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0 and i < len(expr) - 1:
                    wraps_all = False
                    break
        if wraps_all and depth == 0:
            expr = expr[1:-1].strip()
        else:
            break
    return expr


def split_top_level_ternary(expr: str) -> tuple[str, str] | None:
    """If expr is `cond ? a : b` at top level, return `(a, b)`."""
    depth = 0
    q_idx = None
    ternary_depth = 0
    for i, ch in enumerate(expr):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif depth == 0:
            if ch == "?":
                if q_idx is None:
                    q_idx = i
                else:
                    ternary_depth += 1
            elif ch == ":" and q_idx is not None:
                if ternary_depth == 0:
                    return expr[q_idx + 1:i].strip(), expr[i + 1:].strip()
                ternary_depth -= 1
    return None


def split_top_level_comma(expr: str) -> list[str]:
    parts = []
    depth = 0
    start = 0
    for i, ch in enumerate(expr):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(expr[start:i].strip())
            start = i + 1
    parts.append(expr[start:].strip())
    return parts


def find_unstolen_autoptr(expr: str, autoptrs: set[str]) -> str | None:
    expr = strip_outer_parens(expr)
    while True:
        cast_match = CAST_RE.match(expr)
        if not cast_match:
            break
        expr = strip_outer_parens(expr[cast_match.end():])

    comma_parts = split_top_level_comma(expr)
    if len(comma_parts) > 1:
        return find_unstolen_autoptr(comma_parts[-1], autoptrs)

    ternary = split_top_level_ternary(expr)
    if ternary is not None:
        true_branch, false_branch = ternary
        return (
            find_unstolen_autoptr(true_branch, autoptrs)
            or find_unstolen_autoptr(false_branch, autoptrs)
        )

    if STEAL_RE.fullmatch(expr):
        return None

    ident = IDENT_RE.fullmatch(expr)
    if ident and ident.group(1) in autoptrs:
        return ident.group(1)
    return None


def check_source(raw: str, path: pathlib.Path) -> list[str]:
    cleaned = sanitize_c(raw)
    scopes: list[set[str]] = [set()]
    problems: list[str] = []

    for match in SCAN_TOKEN.finditer(cleaned):
        kind = match.lastgroup
        if kind == "lbrace":
            scopes.append(set())
        elif kind == "rbrace":
            if len(scopes) > 1:
                scopes.pop()
        elif kind == "autoptr":
            scopes[-1].add(match.group("var"))
        elif kind == "call":
            autoptrs = set().union(*scopes)
            if not autoptrs:
                continue
            parsed = extract_balanced_args(cleaned, match.end() - 1)
            if parsed is None:
                continue
            args, end_pos = parsed
            func = match.group("func")
            min_args = 3 if func == "g_propagate_prefixed_error" else 2
            if len(args) < min_args:
                continue
            if find_unstolen_autoptr(args[1], autoptrs) is not None:
                line = raw.count("\n", 0, match.start()) + 1
                snippet = " ".join(raw[match.start():end_pos].split())
                problems.append(f"{path}:{line}: {snippet}")

    return problems


def main(source_root: str) -> int:
    problems = []

    for path in sorted(pathlib.Path(source_root).rglob("*.c")):
        problems.extend(check_source(path.read_text(errors="ignore"), path))

    if problems:
        sys.stderr.write(
            "g_autoptr (GError) passed to error-transferring API without ownership transfer:\n"
        )
        sys.stderr.write("\n".join(problems) + "\n")
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
