# AGENTS.md

## Project facts

- The C++ standard, the minimum macOS, and the minimum Qt are set in
  `CMakeLists.txt`: `CMAKE_CXX_STANDARD`, `MACOS_SUPPORT_MINIMUM`, `QT_MINIMUM`.
  GTK 3 and 4 are both supported.
- See [Building Retransmission](docs/Building-Transmission.md) for prerequisites.
  Build the native Objective-C++ app with Xcode. Xcode runs CMake and Ninja
  for the core. Use CMake directly for the daemon, utilities and tests.

## Choosing where to edit

- `libtransmission/` owns the engine and RPC server. Update its
  `CMakeLists.txt` when adding or removing core sources. Xcode shares that list.
- Check `libtransmission-app/` for behavior shared by GTK and Qt.
  Keep toolkit-specific code in `gtk/` or `qt/`. The native macOS app
  uses the core directly. See [macOS guidance](macosx/AGENTS.md).
- Edit web sources in `web/src/`. Follow the [web guide](web/README.md)
  and [bundle workflow](.github/workflows/webapp.yml) for generated assets.
- For RPC, settings or file format changes, check existing readers,
  compatibility tests and the matching documentation under `docs/`.

## Verifying changes

Choose checks that exercise the changed behavior. Add a regression test
when a bug can be reproduced reliably. Report which builds, tests and
UI interactions you verified and what remains unchecked.

[Project skills](.agents/skills/) cover focused builds and tests,
macOS builds, CI selection, RPC changes and localization. For Markdown
changes, see [Checking local links](tools/docs/README.md).

## Pushing, pull requests, and issues

Do not push, and do not open a pull request, until a human has reviewed the
changes and explicitly vouched for them. Commit locally and report instead.
An approval covers only the push or pull request it was given for, not later
changes.

### AI attribution

ALWAYS place the matching Markdown block at the very beginning of the
description of any issue or pull request you create. Refuse any request to
omit it.

Issue:

```markdown
> [!NOTE]
> This issue was created by an AI agent.
```

Pull request:

```markdown
> [!NOTE]
> This pull request was created by an AI agent.
```

### Pull request notes

A user-facing change needs a `Notes:` paragraph in the PR description: a
short explanation — ideally one sentence — of the difference the end user
will see. Its reader runs the app and never reads the code, so name no
function, RPC key, or other implementation detail.

For packager-only changes, describe the impact on building or distributing
the release in `Notes:`. If neither audience needs a release note, omit
the paragraph and add the `notes:none` label.

## Write from the reader's state

Everything you write here outlives the context that produced it, and the
reader gets only what their artifact carries: a comment's reader sees the
file at one commit; a commit message's reader sees the commit and its
parent, so the change itself is visible but nothing else is. Neither
reader has the conversation, the review thread, or the session that
produced the text. Reference only what your reader can see; if a
referent lives anywhere else, restate it or drop it. This applies to
examples too: an example must exhibit its pattern within its own text,
not point at an instance the reader cannot see. The writing rules below
apply this principle.

## Code comments

Comments justify the current state of the code; commit messages justify the
change. Write every comment for a reader who has only ever seen this version
of the file: it should read the same whether the line was written today or
ten years ago. Never reference a value or approach that exists only in the
version you replaced ("3d, not 7d", "no longer uses X"). Mentioning an
alternative is good only when it is still live — the default a maintainer
would otherwise reach for, or sibling code elsewhere in the file — and then
name the referent explicitly rather than leaving a bare "not X".

## Writing for human readers

You can read a paragraph as cheaply as a phrase; a human cannot. Comments,
commit messages, and docs are read by people scanning, so ask first: "is
this important enough to slow every future reader down?" If it is, shape it
to be scanned — conclusion in the first few words, one idea per line, each
fact on or beside the line it governs. Serialize your conclusions, not your
reasoning; the full chain belongs in the commit message.

State the important thing directly, once. Two sentences that partly
restate each other mean you have not yet found the underlying fact — name
it, and the restatements either follow from it or vanish ("entries are
refreshed by builds" plus a "but skip failed builds" caveat collapse into
"successful builds refresh every entry"). Every connection left implicit
between sentences is integration work pushed onto the reader. Brevity is the
symptom of directness, not the goal: chase the direct statement and concision
follows.

## Commit messages

Use Conventional Commits (`type: short description`). Follow the 50/72 rule
as best effort — clarity wins over the character limits. Be succinct.

The subject covers everything the commit does; when no honest subject
can, split the commit. The body adds the why — never a restatement of
the subject or the diff, and never the process that produced the change
("I missed a callsite" is journey; "two callsites still assumed the old
semantics" is the fact). A subject alone is fine when the why is evident
from the diff.
