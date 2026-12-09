#!/usr/bin/env python3
"""Check every relative link and anchor in doc/ before the site is built.

mkdocs --strict verifies that nav entries exist; it does not catch a link to a
missing page or a dangling `#anchor` inside prose. This script does, using only
the standard library so it can run anywhere the docs are edited.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

DOC_ROOT = Path(__file__).resolve().parent.parent / "doc"

LINK_RE = re.compile(r"(?<!!)\[[^\]]*\]\(([^)]+)\)")
HEADING_RE = re.compile(r"^(#{1,6})\s+(.*)$")
FENCE_RE = re.compile(r"^\s*(```|~~~)")
ANCHOR_OK = re.compile(r"[a-z0-9\-_ ]+")


def github_slug(text: str) -> str:
    """Slug mkdocs/Python-Markdown produces for a heading."""
    text = re.sub(r"`([^`]*)`", r"\1", text)
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", text)
    text = re.sub(r"[^\w\- ]", "", text.strip().lower())
    return text.replace(" ", "-")


def headings(path: Path) -> set[str]:
    slugs: set[str] = set()
    in_fence = False
    seen: dict[str, int] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if FENCE_RE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        match = HEADING_RE.match(line)
        if not match:
            continue
        slug = github_slug(match.group(2))
        if slug in seen:
            seen[slug] += 1
            slug = f"{slug}_{seen[slug]}"
        else:
            seen[slug] = 0
        slugs.add(slug)
    return slugs


def main() -> int:
    pages = sorted(DOC_ROOT.rglob("*.md"))
    if not pages:
        print(f"no pages found under {DOC_ROOT}")
        return 1

    cache: dict[Path, set[str]] = {}
    broken: list[str] = []
    checked = 0

    for page in pages:
        text = page.read_text(encoding="utf-8")
        in_fence = False
        for number, line in enumerate(text.splitlines(), start=1):
            if FENCE_RE.match(line):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            for target in LINK_RE.findall(line):
                if target.startswith(("http://", "https://", "mailto:")):
                    continue
                checked += 1
                path_part, _, anchor = target.partition("#")
                if path_part:
                    target_path = (page.parent / path_part).resolve()
                    if not target_path.exists():
                        broken.append(f"{page.relative_to(DOC_ROOT)}:{number}: missing {target}")
                        continue
                    if target_path.suffix != ".md":
                        continue
                else:
                    target_path = page
                if anchor:
                    if target_path not in cache:
                        cache[target_path] = headings(target_path)
                    if anchor not in cache[target_path]:
                        broken.append(
                            f"{page.relative_to(DOC_ROOT)}:{number}: missing anchor #{anchor} in {target_path.name}"
                        )

    for problem in broken:
        print(problem)
    print(f"{len(pages)} pages, {checked} links checked, {len(broken)} broken")
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())
