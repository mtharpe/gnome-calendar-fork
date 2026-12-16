#!/usr/bin/python3
# The Fedora container image is pinned by digest in every CircleCI job that uses it
# (docs/development/custom-calendar.md, "Bumping the Fedora image").
#   fedora-digest.py --check            fail unless every pin is the same image (CI runs this)
#   fedora-digest.py <sha256:HEX|HEX>   rewrite every pin to the new digest (keeps the tag)
#   fedora-digest.py --root DIR ...     operate on another checkout (for the self-test)
# Get the digest of the multi-arch index with: skopeo inspect --raw docker://docker.io/library/fedora:45 | sha256sum
import argparse, glob, os, re, sys

PIN = re.compile(r"(fedora:[0-9A-Za-z._-]+)@sha256:([0-9a-f]{64})")
root_default = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def files(root):
    return sorted(glob.glob(os.path.join(root, ".circleci", "config.y*ml")))


def pins(root):
    found = []
    for path in files(root):
        with open(path) as f:
            for n, line in enumerate(f, 1):
                for m in PIN.finditer(line):
                    found.append((os.path.relpath(path, root), n, m.group(1), m.group(2)))
    return found


def check(root):
    found = pins(root)
    if not found:
        print("no pinned fedora image found", file=sys.stderr)
        return 1
    if len({(tag, digest) for _, _, tag, digest in found}) != 1:
        print("Fedora image pins disagree; bump them together (fedora-digest.py <digest>):", file=sys.stderr)
        for path, n, tag, digest in found:
            print(f"  {path}:{n}: {tag}@sha256:{digest}", file=sys.stderr)
        return 1
    print(f"{len(found)} Fedora pins agree: {found[0][2]}@sha256:{found[0][3]}")
    return 0


def bump(root, digest):
    digest = digest.removeprefix("sha256:")
    if not re.fullmatch(r"[0-9a-f]{64}", digest):
        print("digest: 64 lowercase hex digits (optionally prefixed sha256:)", file=sys.stderr)
        return 2
    count = 0
    for path in files(root):
        with open(path) as f:
            text = f.read()
        new, n = PIN.subn(lambda m: f"{m.group(1)}@sha256:{digest}", text)
        if n:
            count += n
            if new != text:
                with open(path, "w") as f:
                    f.write(new)
    print(f"{count} pins now at sha256:{digest}")
    return 0 if count else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--root", default=root_default)
    ap.add_argument("digest", nargs="?")
    a = ap.parse_args()
    if a.check == bool(a.digest):
        ap.error("give either --check or a digest")
    return check(a.root) if a.check else bump(a.root, a.digest)


if __name__ == "__main__":
    sys.exit(main())
