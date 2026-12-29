#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Give every locale the fork's strings after an upstream merge.

The fork adds a few strings to every catalog it knows. When upstream adds a
new locale, that catalog lacks them, and the key-set and coverage gates fail.
`translation_sync.py sync` adds the missing keys with empty values; this
script then fills each value it added with the English text, so the merge
stays green until someone translates them. Only the fork's own keys (in our
en.yml, not in upstream's) on lines the sync added since HEAD are touched:
upstream's untranslated strings, and an empty value already committed (a
regional variant inheriting its base language), are left as they are.

Run from the repo root after `scripts/translation_sync.py sync`, with
upstream fetched (default ref upstream/main; pass another as the argument).
"""

import json
import re
import subprocess
import sys
from pathlib import Path

import yaml

ADDED = re.compile(r"^  (?P<key>[^\"'\s].*?): ''$")


def added_lines(path: Path) -> set[str]:
    diff = subprocess.run(
        ["git", "diff", "-U0", "HEAD", "--", str(path)],
        capture_output=True, text=True, check=True,
    ).stdout
    return {line[1:] for line in diff.splitlines() if line.startswith("+") and not line.startswith("+++")}


def fork_keys(upstream_ref: str, english: dict) -> set[str]:
    theirs = subprocess.run(
        ["git", "show", f"{upstream_ref}:translations/en.yml"],
        capture_output=True, text=True, check=True,
    ).stdout
    return set(english) - set(yaml.safe_load(theirs)["translations"])


def main() -> int:
    root = Path("translations")
    english = yaml.safe_load((root / "en.yml").read_text(encoding="utf-8"))["translations"]
    ours = fork_keys(sys.argv[1] if len(sys.argv) > 1 else "upstream/main", english)
    filled = 0
    for path in sorted(root.glob("*.yml")):
        if path.name == "en.yml":
            continue
        new = added_lines(path)
        if not new:
            continue
        lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
        changed = False
        for i, line in enumerate(lines):
            if line.rstrip("\n") not in new:
                continue
            match = ADDED.match(line.rstrip("\n"))
            if not match:
                continue
            key = match.group("key")
            if key not in ours:
                continue
            text = english.get(key)
            if not text:
                continue
            lines[i] = f"  {json.dumps(key, ensure_ascii=False)}: {json.dumps(text, ensure_ascii=False)}\n"
            changed = True
            filled += 1
            print(f"{path.name}: {key!r} -> English")
        if changed:
            path.write_text("".join(lines), encoding="utf-8")
    print(f"filled {filled} value(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
