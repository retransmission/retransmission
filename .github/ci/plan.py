"""Select Sanity jobs for a PR merge commit or a full main build."""

import json
import os
import subprocess
from pathlib import Path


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


def plan(paths, full=False):
    paths = set(paths)
    touched = paths | {str(parent) for path in paths for parent in Path(path).parents}
    build_inputs = {
        "release", ".github/actions", ".github/ci", ".github/workflows/actions.yml",
        "cmake", "third-party", ".gitmodules",
    }
    full = full or not touched.isdisjoint(build_inputs) or any(
        Path(path).name == "CMakeLists.txt" or path.endswith((".cmake", ".cmake.in"))
        for path in paths
    )

    def changed(*names):
        return full or not touched.isdisjoint(names)

    base = changed("libtransmission")
    core = base or changed("libtransmission-app")
    mac = base or changed("Transmission.xcodeproj", "macosx")

    # Client tests need the corresponding client enabled in the same build.
    shared_gui = changed("tests/interop")
    gtk = core or shared_gui or changed("gtk", "tests/gtk")
    qt = core or shared_gui or changed("qt", "tests/qt")
    tests = core or changed("utils") or any(
        path.startswith("tests/") and not path.startswith(("tests/gtk/", "tests/qt/", "tests/interop/"))
        for path in paths
    )
    headless = tests or changed("cli", "daemon")
    desktop = headless or gtk or qt
    style = changed("Transmission.xcodeproj", "libtransmission",
                    "libtransmission-app", "cli", "daemon", "gtk", "macosx", "qt", "utils",
                    "tests", "web")

    # s390x runs the core tests under big-endian emulation without clients or utils.
    core_tests = core or changed("tests/libtransmission", "tests/libtransmission-app", "tests/assets")
    multiarch = core or changed("dist/inno") or any("win32" in Path(path).name for path in paths)
    windows = headless or qt or changed("dist")

    # Only translation units in the selected area are passed to clang-tidy.
    tidy_all = full or any(path.endswith("/.clang-tidy") for path in paths)
    areas = [area for area, (sources, _, _) in TIDY.items() if tidy_all or changed(*sources)]

    return {
        "make-core": core,
        "make-android": base or changed("android"),
        "make-cli": base or changed("cli"),
        "make-daemon": base or changed("daemon"),
        "make-dist": changed("dist"),
        "make-gtk": gtk,
        "make-mac": mac,
        "make-qt": qt,
        "make-source-tarball": style,
        "make-utils": tests,
        "test-core": tests,
        "test-desktop": tests or gtk or qt,
        "test-core-or-qt": tests or qt,
        "test-style": style,
        "test-translations": changed("po", "qt"),
        "build-headless": headless,
        "build-desktop": desktop,
        "full": full,
        "windows": list(windows_cells(full, multiarch)) if windows else [],
        "rhel": list(rhel_cells(full)) if desktop else [],
        "test-s390x": core_tests,
        "build-mac-arm": desktop or mac,
        "tidy-linux": list(tidy_cells(areas)),
        "tidy-windows": list(tidy_cells(areas, windows=True)),
    }


if __name__ == "__main__":
    full = os.environ["GITHUB_EVENT_NAME"] == "push" or os.getenv("FULL_CI") == "true"
    paths = []
    if not full:
        # The first parent of GitHub's PR merge commit is the tested base.
        diff = subprocess.check_output(
            ["git", "diff", "--name-only", "--no-renames", "-z", "HEAD^", "HEAD"]
        )
        paths = os.fsdecode(diff).split("\0")[:-1]
    with Path(os.environ["GITHUB_OUTPUT"]).open("a") as output:
        for key, value in plan(paths, full).items():
            print(f"{key}={json.dumps(value, separators=(',', ':'))}", file=output)
