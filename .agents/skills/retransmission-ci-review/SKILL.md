---
name: retransmission-ci-review
description: Explain skipped Retransmission checks or evaluate how a workflow or path change affects CI selection, actual test coverage and generated web assets.
---

# Trace a CI decision

For a specific run, identify the workflow revision, event, base and tested
SHA. Use the run's actual log when available. Label predictions separately.

1. Check workflow triggers first. In [Sanity](../../../.github/workflows/actions.yml)
   trace the diff from the merge base through `what-to-make`. Compare its
   logged paths with `git diff --name-only --no-renames origin/main...HEAD`
   only when those refs represent the same change.
2. Follow each relevant output through job conditions, matrix entries,
   CMake options and individual test steps. For example, a change confined
   to qt/CMakeLists.txt can select Qt without selecting make-tests.
3. Check independent workflows. [Webapp](../../../.github/workflows/webapp.yml)
   distinguishes PR checks from generated bundle updates on main.
   A platform build using the prebuilt bundle cannot verify regeneration.
4. For selection edits, compare a client-only change, a shared build edit,
   documentation alone, the workflow itself and a push to main. Check a
   rename across path groups. Inspect [cache policy](../../../.github/CACHE_POLICY.md)
   when changing cache keys or restore behavior.

Report the event, changed paths, expected jobs and observed steps.
Distinguish a missing run from a skipped job or a disabled test target.
