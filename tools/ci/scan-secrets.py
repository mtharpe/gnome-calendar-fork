#!/usr/bin/python3
# Small in-repo secrets scan over tracked files (AGENTS.md, "Private data": tests, fixtures and
# docs use placeholders only). It looks for credential shapes and host-specific home paths;
# placeholders such as /home/user, /home/example or "ghp_" followed by fewer than 36
# characters pass. Usage: scan-secrets.py [--files F...]   (default: every tracked file)
import hashlib, os, re, subprocess, sys

CIRCLECI_TOKEN = re.compile(r"\bCCIPRJ_[A-Za-z0-9_]{20,}\b")
CIRCLECI_PERSONAL_TOKEN = re.compile(r"\bCCIPAT_[A-Za-z0-9_]{20,}\b")

RULES = [
    ("private key block", re.compile(r"-----BEGIN (?:[A-Z]+ )*PRIVATE KEY-----")),
    ("GitHub token", re.compile(r"\b(?:gh[pousr]_[A-Za-z0-9]{36,}|github_pat_[A-Za-z0-9_]{50,})\b")),
    ("CircleCI token", CIRCLECI_TOKEN),
    ("CircleCI personal token", CIRCLECI_PERSONAL_TOKEN),
    ("AWS access key id", re.compile(r"\b(?:AKIA|ASIA)[0-9A-Z]{16}\b")),
    ("Slack token", re.compile(r"\bxox[abprs]-[A-Za-z0-9-]{10,}")),
    ("Fly.io token", re.compile(r"\b(?:FlyV1 fm\d|fo1_[A-Za-z0-9_-]{30,})")),
    ("Google API key", re.compile(r"\bAIza[0-9A-Za-z_-]{35}\b")),
    ("credential in a URL", re.compile(r"\b[a-z][a-z0-9+.-]*://[^\s/:@]+:[^\s/@$<{]{3,}@(?!example\.)[A-Za-z0-9.-]+")),
    ("secret assignment", re.compile(r"(?i)\b(?:api[_-]?key|secret|token|passw(?:or)?d)\b\s*[:=]\s*['\"][A-Za-z0-9+/_=-]{24,}['\"]")),
    ("host home path", re.compile(r"(?<![\w.])/(?:home|Users)/(?!user\b|example\b|username\b|you\b|runner\b|build\b|\$|<|\{|\*)[A-Za-z0-9._-]+(?:/|\b|$)")),
]
# Binary and generated files carry no reviewable text.
SKIP_SUFFIX = (".png", ".jpg", ".gz", ".xz", ".zst", ".mo", ".ico", ".gresource", ".woff2", ".pdf")
# Owner-accepted 2026-12-13: the CircleCI badge token in README.md is status-scoped
# (it can only read this project's build status) and the owner keeps it in the badge
# image URL. Only that exact token is allowed, only in README.md, only on the badge
# image line, and only as the line's single CircleCI token. It is pinned by SHA-256 so
# a different or additional CCIPRJ_ token on the same line is still reported. If the
# badge token is rotated, update this digest in the same change.
ALLOWED_BADGE_TOKEN_SHA256 = "5ec7f722dee2510cb4fb356e826f18087b20176d55117f7fbb7f04c65f6d5a97"


def is_allowed(path, name, line):
    if path != "README.md" or name != "CircleCI token":
        return False
    if "dl.circleci.com/status-badge/img/" not in line:
        return False
    tokens = CIRCLECI_TOKEN.findall(line)
    return (len(tokens) == 1 and
            hashlib.sha256(tokens[0].encode()).hexdigest() == ALLOWED_BADGE_TOKEN_SHA256)


def scan(paths, root=None):
    hits = []
    for path in paths:
        if path.lower().endswith(SKIP_SUFFIX):
            continue
        full_path = os.path.join(root, path) if root is not None else path
        try:
            with open(full_path, encoding="utf-8", errors="replace") as f:
                for n, line in enumerate(f, 1):
                    for name, rx in RULES:
                        if rx.search(line) and not is_allowed(path, name, line):
                            hits.append((path, n, name))
        except (IsADirectoryError, FileNotFoundError):
            continue
    return hits


def main(argv):
    root = None
    if argv[:1] == ["--files"]:
        paths = argv[1:]
    else:
        root = subprocess.run(
            ["git", "rev-parse", "--show-toplevel"],
            capture_output=True, text=True, check=True,
        ).stdout.strip()
        out = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True, check=True).stdout
        paths = [p for p in out.decode().split("\0") if p]
    hits = scan(paths, root=root)
    for path, n, name in hits:
        print(f"{path}:{n}: looks like a {name} (the line itself is not printed)", file=sys.stderr)
    if hits:
        print("Use placeholders in tests, fixtures and docs (AGENTS.md); rotate anything real.", file=sys.stderr)
        return 1
    print(f"{len(paths)} tracked files scanned, no secrets found")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
