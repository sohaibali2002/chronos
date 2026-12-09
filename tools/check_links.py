"""Local documentation link checker.

`mkdocs build --strict` already fails on a broken internal link or anchor.  This
script exists for the two things MkDocs cannot see:

* links that leave the site (``https://``), which strict mode never resolves;
* files in ``docs/`` that no page links to, which is how a page quietly rots.

It resolves relative paths against the page that contains them and checks
``#anchors`` against the headings MkDocs would generate.  No network access is
needed: external links are counted and reported, not fetched.

Usage::

    python tools/check_links.py [--docs-dir docs] [--quiet]

Exit codes: 0 clean, 1 problems found.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

LINK_RE = re.compile(r"(?<!!)\[[^\]]*\]\((?P<target>[^)\s]+)(?:\s+\"[^\"]*\")?\)")
HEADING_RE = re.compile(r"^(?P<level>#{1,6})\s+(?P<text>.+?)\s*#*\s*$")
CODE_FENCE_RE = re.compile(r"^```")
SNIPPET_RE = re.compile(r"--8<--\s+\"(?P<path>[^\"]+)\"")
NAV_RE = re.compile(r"^\s*-\s+[^:\n]+:\s*(?P<path>[\w./-]+\.md)\s*$", re.MULTILINE)


def nav_pages(config: Path, docs_dir: Path) -> set[Path]:
    """Pages listed in ``mkdocs.yml``'s nav count as linked, whatever their name."""
    if not config.exists():
        return set()
    found: set[Path] = set()
    for match in NAV_RE.finditer(config.read_text(encoding="utf-8")):
        found.add((docs_dir / match.group("path")).resolve())
    return found


@dataclass(frozen=True, slots=True)
class Problem:
    page: str
    line: int
    target: str
    reason: str

    def __str__(self) -> str:
        return f"{self.page}:{self.line}: {self.target} -> {self.reason}"


def slugify(text: str) -> str:
    """Approximate the anchor MkDocs (python-markdown) generates."""
    cleaned = re.sub(r"<[^>]+>", "", text)
    cleaned = re.sub(r"[`*_]", "", cleaned)
    cleaned = cleaned.strip().lower()
    cleaned = re.sub(r"[^\w\s-]", "", cleaned)
    return re.sub(r"[\s]+", "-", cleaned).strip("-")


def parse_page(path: Path) -> tuple[list[tuple[int, str]], set[str]]:
    """Return (links, anchors) for one markdown file, skipping fenced code."""
    links: list[tuple[int, str]] = []
    anchors: set[str] = set()
    in_fence = False
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        if CODE_FENCE_RE.match(raw.strip()):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        heading = HEADING_RE.match(raw)
        if heading:
            anchors.add(slugify(heading.group("text")))
        for match in LINK_RE.finditer(raw):
            links.append((number, match.group("target")))
    return links, anchors


def page_url_path(path: Path, docs_dir: Path) -> str:
    return path.relative_to(docs_dir).with_suffix(".md").as_posix()


def check(docs_dir: Path) -> tuple[list[Problem], int, set[Path]]:
    docs_dir = docs_dir.resolve()
    problems: list[Problem] = []
    external = 0
    referenced: set[Path] = set()
    pages = sorted(docs_dir.rglob("*.md"))
    anchor_cache: dict[Path, set[str]] = {}

    def anchors_of(path: Path) -> set[str]:
        if path not in anchor_cache:
            anchor_cache[path] = parse_page(path)[1] if path.exists() else set()
        return anchor_cache[path]

    for page in pages:
        links, _ = parse_page(page)
        for line, target in links:
            if target.startswith(("http://", "https://", "mailto:")):
                external += 1
                continue
            if target.startswith("#"):
                if target[1:] and target[1:] not in anchors_of(page):
                    problems.append(Problem(page_url_path(page, docs_dir), line, target, "missing anchor"))
                continue
            path_part, _, anchor = target.partition("#")
            if not path_part:
                continue
            candidate = (page.parent / path_part).resolve()
            if candidate.is_dir():
                candidate = candidate / "index.md"
            if not candidate.exists():
                problems.append(Problem(page_url_path(page, docs_dir), line, target, "missing file"))
                continue
            referenced.add(candidate)
            if anchor and candidate.suffix == ".md" and anchor not in anchors_of(candidate):
                problems.append(Problem(page_url_path(page, docs_dir), line, target, "missing anchor"))

    # snippet includes count as references too; mkdocs resolves them against the
    # project root, so check the page directory first and then the root
    for page in pages:
        for match in SNIPPET_RE.finditer(page.read_text(encoding="utf-8")):
            raw = match.group("path")
            for base in (page.parent, docs_dir.parent):
                included = (base / raw).resolve()
                if included.exists():
                    referenced.add(included)
                    break
            else:
                problems.append(Problem(page_url_path(page, docs_dir), 0, raw, "missing snippet"))

    referenced |= {
        page
        for page in nav_pages(docs_dir.parent / "mkdocs.yml", docs_dir)
        if page.exists()
    }
    orphans = {page for page in pages if page.name != "index.md" and page not in referenced}
    return problems, external, orphans


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Check internal links in the docs directory.")
    parser.add_argument("--docs-dir", type=Path, default=Path("docs"))
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    if not args.docs_dir.is_dir():
        print(f"no docs directory at {args.docs_dir}", file=sys.stderr)
        return 1
    problems, external, orphans = check(args.docs_dir)
    pages = len(list(args.docs_dir.rglob("*.md")))
    for problem in problems:
        print(problem)
    for orphan in sorted(orphans):
        print(f"{orphan.relative_to(args.docs_dir).as_posix()}: not linked from any page")
    if not args.quiet:
        print(
            f"checked {pages} pages, {external} external link(s), "
            f"{len(problems)} broken, {len(orphans)} unlinked"
        )
    return 1 if problems or orphans else 0


if __name__ == "__main__":
    raise SystemExit(main())
