#!/usr/bin/env python3
"""Write a release Calendar manifest from the development one.

Two release identities exist (#73):
- public: the fork's own ID (io.github.mtharpe.gnome_calendar), its own name,
  icon and metainfo; this is what GitHub releases publish;
- private: org.gnome.Calendar, the owner's drop-in for the stock app, with the
  upstream name and metainfo; never published.

Everything else (runtime, permissions, modules) stays identical to the
development manifest, so the builds cannot drift apart. Write the output next
to the source manifest so its relative source paths ("../") resolve the same way.
"""

import argparse
import json
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "build-aux/org.gnome.Calendar.json"
APP_MODULE = "gnome-calendar"
IDENTITIES = {
    "public": "io.github.mtharpe.gnome_calendar",
    "private": "org.gnome.Calendar",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--identity", choices=sorted(IDENTITIES), required=True)
    args = parser.parse_args()
    app_id = IDENTITIES[args.identity]

    manifest = json.loads(SOURCE.read_text())
    if manifest["app-id"] != IDENTITIES["public"] + ".Devel":
        parser.error("The development manifest no longer uses the public development ID")
    manifest["app-id"] = app_id
    tags = [tag for tag in manifest.get("tags", []) if tag != "devel"]
    if tags:
        manifest["tags"] = tags
    else:
        manifest.pop("tags", None)

    modules = [m for m in manifest["modules"] if isinstance(m, dict) and m.get("name") == APP_MODULE]
    if len(modules) != 1:
        parser.error(f"Expected exactly one {APP_MODULE} module")
    options = modules[0].get("config-opts", [])
    if "-Dprofile=development" not in options:
        parser.error("The development manifest no longer selects the development profile")
    release_options = ["-Dprofile=default" if o == "-Dprofile=development" else o for o in options]
    # A release bundle must not be a debug build; drop any inherited buildtype.
    release_options = [o for o in release_options
                       if not o.startswith("-Dbuildtype=") and not o.startswith("-Dapp_id=")]
    release_options.append("-Dbuildtype=release")
    # The meson default is the public ID; spell it out so the manifest says which.
    release_options.append(f"-Dapp_id={app_id}")
    modules[0]["config-opts"] = release_options

    args.output.write_text(json.dumps(manifest, indent=4) + "\n")


if __name__ == "__main__":
    main()
