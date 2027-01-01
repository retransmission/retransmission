"""Check Markdown links and images against the Git tree. Run from the repository root."""

import posixpath
import re
import subprocess
import sys
from pathlib import Path, PurePosixPath
from urllib.parse import unquote, urlsplit

from markdown_it import MarkdownIt


def parse(path, parser):
    anchors = set()
    links = []
    tokens = parser.parse(Path(path).read_text(encoding="utf-8"))
    for i, token in enumerate(tokens):
        if token.type != "inline":
            continue
        if tokens[i - 1].type == "heading_open":
            text = "".join(
                t.content for t in token.children if t.type in ("text", "code_inline", "image")
            )
            slug = re.sub(r"[^\w -]", "", text.lower()).replace(" ", "-")
            anchor = slug
            suffix = 0
            while anchor in anchors:
                suffix += 1
                anchor = f"{slug}-{suffix}"
            anchors.add(anchor)
        for child in token.children:
            url = child.attrGet("href") or child.attrGet("src")
            if url:
                links.append((token.map[0] + 1, url))
    return anchors, links


def main():
    # Match the case of tracked paths even on case-insensitive filesystems.
    tracked = subprocess.check_output(["git", "ls-files", "-z"]).decode().split("\0")
    files = {name for name in tracked if name and Path(name).exists()}
    paths = files | {str(parent) for path in files for parent in PurePosixPath(path).parents}
    parser = MarkdownIt().enable("table")
    pages = {name: parse(name, parser) for name in sorted(files) if name.endswith(".md")}
    errors = 0
    for name, (_, links) in pages.items():
        for line, url in links:
            dest = urlsplit(url)
            if dest.scheme or dest.netloc:
                continue
            path = unquote(dest.path)
            target = name
            if path:
                target = posixpath.normpath(posixpath.join(posixpath.dirname(name), path))
            fragment = unquote(dest.fragment).lower()
            if target not in paths:
                reason = "missing path"
            elif fragment and target in pages and fragment not in pages[target][0]:
                reason = "missing heading"
            else:
                continue
            print(f"{name}:{line}: {reason}: {url}")
            errors += 1
    print(f"Checked {len(pages)} Markdown files, found {errors} broken links")
    return int(errors > 0)


if __name__ == "__main__":
    sys.exit(main())
