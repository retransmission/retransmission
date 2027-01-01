# Reading a CI run

Start with the event and commit on the run summary. A push to `main`
enables a broader set of checks than a pull request targeting `main`.
To see what a successful run covered, follow the changed paths through
the workflow to the individual build and test steps.

## Trace a Sanity job

In [Sanity](../../.github/workflows/actions.yml), open the `what-to-make`
job and inspect **Check for diffs**. It compares the checkout with the
merge base of `origin/main` and `HEAD`. Each `get_changes` call writes
a flag for a group of paths. The job combines those flags with the
event type to produce outputs such as `make-qt`.

For a PR changing only the indicated path, these four outputs illustrate
how the selection works.

| Path | make-gtk | make-qt | make-mac | make-tests |
| --- | --- | --- | --- | --- |
| `qt/CMakeLists.txt` | No | Yes | No | No |
| `libtransmission-app/session.cc` | Yes | Yes | No | Yes |
| `macosx/App/Controller.mm` | No | No | Yes | No |
| `CMakeLists.txt` | Yes | Yes | Yes | Yes |
| `docs/README.md` | No | No | No | No |

For example, a Qt-only build edit can start `alpine-musl`. Its CMake
step sets `ENABLE_QT` from `make-qt` and `ENABLE_TESTS` from `make-tests`.
The Qt build can pass with the test step skipped. A root CMake edit
selects both. Inspect the job's `if`, the configure command and the
test step before reporting coverage.

Changes to the Sanity workflow itself, shared actions or `release/`
set `ci-actions-changed`. Check this flag when a small edit triggers
many platform builds.

## Find the relevant log

- **Test failures** — Check the configuration, test filter and first
  failing case. Jobs using [run-tests](../../.github/actions/run-tests/action.yml)
  can supply their own filters. Reproduce the selected case with
  [CTest](../development/testing.md).
- **Native macOS** — Look for the Xcode jobs gated by `make-mac`.
  The universal job checks incremental builds and both architectures
  of the app and Quick Look extension before uploading the app archive.
- **Web assets** — The separate [webapp workflow](../../.github/workflows/webapp.yml)
  checks the standalone esbuild path through CMake. Its generated-file
  checks on PRs and update job on main serve different purposes.
- **Cache misses** — Compare the job's cache key and restore logs with
  the [cache policy](../../.github/CACHE_POLICY.md) before changing a key.
