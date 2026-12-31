# Preview Sanity locally

Run from the repository root with Python 3 and Git.

```sh
python3 .github/ci/preview.py
```

The preview compares the working tree with the merge base of HEAD and
the local `origin/main` ref. It includes committed, staged, unstaged and
untracked changes, respects Git ignores and makes no network requests.
GitHub uses the PR merge commit and its first parent, so an outdated
base or local edits can change the result.

| To preview | Arguments |
| --- | --- |
| Only uncommitted changes | `--base HEAD` |
| A hypothetical change | `--paths gtk/CMakeLists.txt tests/qt/a.cc` |
| The dependency chain behind each job | `--explain` |
| A PR with the `ci:full` label | `--full` |
| A push to main, including cache cleanup | `--main` |
| Paths, planner outputs and expanded jobs as JSON | `--json` |

The count includes the planner and each selected matrix cell. Other
workflows, such as webapp, have separate triggers.

## How changes select checks

The [planner](../.github/ci/plan.py) follows edges from each edited
component to its consumers. For example, `libtransmission-app` reaches
GTK and Qt. A change to `tests/gtk` enables GTK and its tests.
Clang-tidy selects its translation units directly from changed paths.
The preview shows one shortest reason for each selection.

Component CMake files follow their component. Shared build inputs,
third-party dependencies, release tooling and Sanity infrastructure
select the full profile.

## Request the full matrix on a PR

Add `ci:full` before pushing the next commit. To check the current commit,
add the label and select **Re-run all jobs** on its Sanity run. A re-run
reads the current PR labels. Remove `ci:full` to resume automatic selection
on the next run.

Adding or removing labels alone never starts or cancels Sanity.

Run the planner and workflow consistency tests with
`python3 -m unittest discover -s .github/ci`.
