"""Preview Sanity for a local branch or a list of repository-relative paths."""

import argparse
import json
import os
import subprocess
from pathlib import Path, PurePosixPath

from plan import TIDY, changes, git_paths, resolve


# test_workflow checks these selectors against the job guards in actions.yml.
CHECKS = {
    "test-style": ("code-style",),
    "test-translations": ("translations",),
    "test-core-or-qt": ("sanitizer-tests-linux", "sanitizer-tests-windows"),
    "test-tsan": ("tsan-tests-linux",),
    "test-core": ("sanitizer-tests-macos-26",),
    "tidy-linux": ("clang-tidy-linux",),
    "tidy-windows": ("clang-tidy-windows",),
    "make-mac": ("macos-xcodebuild-universal-git-26",),
    "full": ("macos-cmake-intel-git-15", "openbsd", "netbsd"),
    "build-desktop": ("alpine-musl", "debian", "ubuntu-26-04-arm64"),
    "windows": ("windows",),
    "make-source-tarball": ("make-source-tarball",),
    "build-mac-arm": ("macos-cmake-arm64-tar-26",),
    "test-s390x": ("s390x",),
    "rhel": ("rhel-family",),
    "make-core": ("utp-disabled", "crypto"),
    "make-android": ("android",),
    "build-headless": ("freebsd",),
}
TOOLKIT_AREA = {toolkit: area for area, (_, versions, _) in TIDY.items() for toolkit in versions}
STATIC = {"debian": ("oldstable", "stable"), "crypto": ("wolfssl", "mbedtls")}


def local_paths(base):
    ancestor = subprocess.check_output(["git", "merge-base", base, "HEAD"], text=True).strip()
    tracked, deleted = changes(ancestor)
    new = git_paths("ls-files", "--others", "--exclude-standard", "-z")
    return sorted(set(tracked + new)), deleted.difference(new)


def preview(paths, full=False, main=False, deleted=()):
    outputs, reasons = resolve(paths, full or main, deleted)
    jobs = {"what-to-make": "Sanity"}
    for flag, names in CHECKS.items():
        value = outputs[flag]
        if not value:
            continue
        for name in names:
            cells = value if isinstance(value, list) else STATIC.get(name, ("",))
            for cell in cells:
                reason = flag
                if flag.startswith("tidy-"):
                    cell = cell["toolkit"]
                    reason = "tidy-" + TOOLKIT_AREA[cell]
                elif flag == "windows":
                    if cell["arch"] != "x64":
                        reason = "multiarch"
                    cell = f"{cell['arch']}, {cell['runner']}, IPO {cell['ipo']}"
                elif flag == "rhel":
                    cell = f"{cell['docker-image']}:{cell['version']}"
                label = f"{name} ({cell})" if cell else name
                jobs[label] = " -> ".join(reasons["full"] if outputs["full"] else reasons[reason])
    if main:
        jobs["prune-caches"] = "push to main"
    return {"paths": paths, "outputs": outputs, "jobs": jobs}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--base", default="origin/main",
                        help="compare the working tree with the merge base (default: origin/main)")
    source.add_argument("--paths", nargs="+", help="simulate changed files instead of reading Git")
    source.add_argument("--main", action="store_true", help="simulate a push to main, including cache cleanup")
    parser.add_argument("--full", action="store_true", help="simulate a PR labeled ci:full")
    parser.add_argument("--explain", action="store_true", help="show the full dependency chain for each job")
    parser.add_argument("--json", action="store_true", help="include raw planner outputs in JSON")
    args = parser.parse_args()
    os.chdir(Path(__file__).resolve().parents[2])
    deleted = set()
    if args.paths:
        if any(Path(p).is_absolute() or ".." in Path(p).parts or not Path(p).parts for p in args.paths):
            parser.error("use repository-relative file paths")
        paths = sorted({str(PurePosixPath(p)) for p in args.paths})
    elif args.main or args.full:
        paths = []
    else:
        try:
            paths, deleted = local_paths(args.base)
        except subprocess.CalledProcessError:
            parser.error("cannot compare with the base revision, check --base or use --paths")
    result = preview(paths, args.full, args.main, deleted)
    if args.json:
        print(json.dumps(result, indent=2))
        return
    profile = "main" if args.main else "full PR" if result["outputs"]["full"] else "PR"
    count = len(result["jobs"])
    print(f"Sanity · {profile} · {count} {'job' if count == 1 else 'jobs'}")
    for job, reason in result["jobs"].items():
        if not args.explain:
            reason = reason.split(" -> ", 1)[0]
        print(f"  {job:<44} {reason}")


if __name__ == "__main__":
    main()
