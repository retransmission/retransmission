"""Select Sanity jobs for a PR merge commit or a full main build."""

import json
import os
import subprocess
from collections import deque
from pathlib import Path, PurePosixPath


# Source roots and compile_commands.json filters for each toolkit.
TIDY = {
    "core": (
        ("libtransmission", "libtransmission-app", "tests/libtransmission", "tests/libtransmission-app"),
        ("core",),
        "(?:tests/)?libtransmission(?:-app)?/.*",
    ),
    "daemon": (("daemon",), ("daemon",), "daemon/.*"),
    "gtk": (("gtk", "tests/gtk"), ("gtk3", "gtk4"), "(?:tests/)?gtk/.*"),
    "qt": (("qt", "tests/qt"), ("qt5", "qt6"), "(qt|tests/qt)/.*"),
    "utils": (("utils", "tests/utils"), ("utils",), "(?:tests/)?utils/.*"),
}


def tidy_cells(areas, windows=False):
    for area in areas:
        _, toolkits, regex = TIDY[area]
        for toolkit in toolkits:
            # Windows dependencies ship Qt 6 only. Linux covers both GTK versions and Qt 5.
            if windows and toolkit in ("gtk3", "gtk4", "qt5"):
                continue
            cell = {"toolkit": toolkit, "regex": regex}
            if windows:
                cell["deps"] = "Deps" if area == "qt" else "CoreDeps"
                for target in ("daemon", "qt", "utils"):
                    cell[f"enable-{target}"] = "ON" if area == target else "OFF"
            else:
                cell.update({
                    "enable-daemon": area == "daemon",
                    "enable-gtk": toolkit if area == "gtk" else False,
                    "enable-qt": toolkit if area == "qt" else False,
                    "enable-tests": area != "daemon",
                    "enable-utils": area == "utils",
                })
            yield cell


def windows_cells(full, multiarch):
    # Only the reference x64 build uses IPO. Keep flags identical across
    # profiles so PRs can reuse main's compiler cache.
    if multiarch:
        yield {"arch": "x86", "ipo": "OFF", "runner": "windows-2022", "publish": True}
    yield {"arch": "x64", "ipo": "ON", "runner": "windows-2022", "publish": True}
    if full:
        yield {"arch": "x64", "ipo": "OFF", "runner": "windows-2025-vs2026"}
    if multiarch:
        yield {"arch": "arm64", "ipo": "OFF", "runner": "windows-11-arm", "publish": True}


def rhel_cells(full):
    if full:
        for image in ("fedora", "almalinux"):
            yield {"docker-image": image, "version": "latest", "compiler": "gcc", "gtk": "gtk4"}
    # AlmaLinux 9 provides GTK 3 and GCC 11, below our GCC 12 minimum.
    yield {
        "docker-image": "almalinux", "version": 9, "compiler": "clang", "gtk": "gtk3",
        "eol": "2027-05-31",  # https://wiki.almalinux.org/release-notes/
    }


# Edges point from a changed component to its consumers. Test-only edits
# enable the targets that their CMake subdirectories require.
DEPENDENTS = {
    "libtransmission": ("libtransmission-app", "android", "cli", "daemon", "macosx", "utils",
                        "tests/libtransmission", "make-core"),
    "libtransmission-app": ("gtk", "qt", "tests/libtransmission-app", "multiarch"),
    "Transmission.xcodeproj": ("macosx", "test-style"),
    "macosx": ("make-mac", "build-mac-arm"),
    "android": ("make-android",),
    "cli": ("make-cli", "build-headless"),
    "daemon": ("make-daemon", "build-headless"),
    "dist": ("make-dist", "windows"),
    "gtk": ("make-gtk", "test-desktop"),
    "qt": ("make-qt", "test-core-or-qt"),
    "utils": ("make-utils", "test-core"),
    "tests/utils": ("utils",),
    "tests/gtk": ("gtk",),
    "tests/qt": ("qt",),
    "tests/interop": ("gtk", "qt"),
    "tests/libtransmission": ("test-tsan", "test-s390x", "test-core"),
    "tests/libtransmission-app": ("test-s390x", "test-core"),
    "tests/assets": ("tests/libtransmission",),
}

# Build groups share runners and source artifacts.
GROUPS = {
    "test-core": ("build-headless", "test-core-or-qt"),
    "test-core-or-qt": ("windows", "test-desktop"),
    "test-desktop": ("build-desktop",),
    "build-headless": ("build-desktop", "windows"),
    "build-desktop": ("build-mac-arm", "rhel", "make-source-tarball"),
    "build-mac-arm": ("make-source-tarball",),
}

FLAGS = (
    "make-core", "make-android", "make-cli", "make-daemon", "make-dist", "make-gtk",
    "make-mac", "make-qt", "make-source-tarball", "make-utils", "test-core", "test-desktop",
    "test-core-or-qt", "test-style", "test-translations", "build-headless", "build-desktop",
    "test-s390x", "test-tsan", "build-mac-arm", "full",
)


def inputs(path, deleted):
    """Classify a repository-relative path before following dependency edges."""
    file = PurePosixPath(path)
    root = file.parts[0]
    component = "/".join(file.parts[:2]) if root == "tests" else root
    if root in {"release", "cmake", "third-party", ".gitmodules"} or path.startswith(
        (".github/actions/", ".github/ci/")
    ) or path == ".github/workflows/actions.yml":
        yield "full"
        return
    if path == "tests/desktop-file-test.cmake":
        yield "tests/interop"
        return
    cmake = file.name == "CMakeLists.txt" or path.endswith((".cmake", ".cmake.in"))
    if component not in DEPENDENTS and cmake:
        yield "full"
        return
    if root == "po" or (file.parent == PurePosixPath("qt/translations") and file.suffix == ".ts"):
        yield "test-translations"
        # Qt CMake lists each locale explicitly, so a deletion can break the build.
        if deleted and root == "qt":
            yield "qt"
        return
    if root == "web":
        # The webapp workflow builds the bundle. Sanity packages its checked-in files.
        if path.startswith("web/public_html/"):
            yield "make-source-tarball"
        return
    if path.startswith("tests/libtransmission/assets/"):
        yield "tests/gtk"
    if root == "tests" and component not in DEPENDENTS:
        yield "full"
        return
    if component in DEPENDENTS:
        yield component
    if path.startswith("dist/inno/") or "win32" in file.name:
        yield "multiarch"
    if file.name == ".clang-tidy":
        yield from ("tidy-" + area for area in TIDY)
    if (file.suffix in {".c", ".cc", ".h", ".m", ".mm"}
            or file.name.startswith(".clang-format") or path == "code_style.sh"):
        yield "test-style"
    # clang-tidy visits the edited sources, independently of build consumers.
    if cmake or file.suffix in {".c", ".cc", ".cpp", ".h", ".hh", ".hpp", ".mm", ".ui"} or path.endswith(".h.in"):
        for area, (roots, _, _) in TIDY.items():
            if component in roots:
                yield "tidy-" + area


def resolve(paths, full=False, deleted=()):
    """Keep one shortest explanation per selected target for the local preview."""
    reasons = {"full": ("full profile",)} if full else {}
    for path in sorted(set(paths)):
        for node in inputs(path, path in deleted):
            reasons.setdefault(node, (path, node))
    pending = deque(reasons)
    while pending:
        node = pending.popleft()
        for child in DEPENDENTS.get(node, GROUPS.get(node, ())):
            if child not in reasons:
                reasons[child] = (*reasons[node], child)
                pending.append(child)

    full = "full" in reasons
    areas = [area for area in TIDY if full or "tidy-" + area in reasons]
    outputs = {flag: full or flag in reasons for flag in FLAGS}
    multiarch = full or "multiarch" in reasons
    outputs["windows"] = list(windows_cells(full, multiarch)) if full or "windows" in reasons else []
    outputs["rhel"] = list(rhel_cells(full)) if full or "rhel" in reasons else []
    outputs["tidy-linux"] = list(tidy_cells(areas))
    outputs["tidy-windows"] = list(tidy_cells(areas, windows=True))
    return outputs, reasons


def plan(paths, full=False, deleted=()):
    return resolve(paths, full, deleted)[0]


def git_paths(*args):
    return os.fsdecode(subprocess.check_output(["git", *args])).split("\0")[:-1]


def changes(*revisions):
    # A rename affects consumers of both the old and new paths.
    fields = git_paths("diff", "--name-status", "--no-renames", "-z", *revisions, "--")
    paths = fields[1::2]
    deleted = {path for status, path in zip(fields[::2], paths) if status == "D"}
    return paths, deleted


if __name__ == "__main__":
    full = os.environ["GITHUB_EVENT_NAME"] == "push" or os.getenv("FULL_CI") == "true"
    paths, deleted = [], set()
    if not full:
        # The first parent of GitHub's PR merge commit is the tested base.
        paths, deleted = changes("HEAD^", "HEAD")
    with Path(os.environ["GITHUB_OUTPUT"]).open("a") as output:
        for key, value in plan(paths, full, deleted).items():
            print(f"{key}={json.dumps(value, separators=(',', ':'))}", file=output)
