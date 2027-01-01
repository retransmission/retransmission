# Checking local links

Run from the root of a Git checkout with Python 3.10 or later.

```sh
python3 -m venv build/docs-venv
build/docs-venv/bin/python -m pip install --only-binary=:all: --require-hashes -r tools/docs/requirements.txt
build/docs-venv/bin/python tools/docs/check-links.py
```

The checker reads tracked Markdown files from the working tree. Stage new
files first so their paths are visible to Git. It checks relative links
and images against tracked paths, including case, and checks Markdown
fragments against heading text. Diagnostics identify the start of the
containing Markdown block.

The check runs offline after installation. It skips external URLs and
raw HTML. Heading matching covers ordinary Markdown headings and repeated
names. Custom HTML anchors and hosting-specific slug rules may need
manual review.
