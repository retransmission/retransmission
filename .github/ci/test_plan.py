import unittest

from plan import plan


def toolkits(jobs, platform):
    return [cell["toolkit"] for cell in jobs[f"tidy-{platform}"]]


class PlanTest(unittest.TestCase):
    def test_full_build(self):
        jobs = plan([], full=True)
        self.assertTrue(all(jobs.values()))
        self.assertEqual(toolkits(jobs, "linux"), ["core", "daemon", "gtk3", "gtk4", "qt5", "qt6", "utils"])
        self.assertEqual(toolkits(jobs, "windows"), ["core", "daemon", "qt6", "utils"])
        self.assertEqual([cell["arch"] for cell in jobs["windows"] if cell.get("publish")], ["x86", "x64", "arm64"])
        self.assertEqual(len(jobs["windows"]), 4)
        self.assertEqual(len(jobs["rhel"]), 3)
        for path in (
            ".github/ci/plan.py", ".github/workflows/actions.yml", ".github/actions/a/action.yml",
            "release/a", "CMakeLists.txt", "cmake/a", "tests/a.cmake",
            "third-party/libutp", ".gitmodules",
        ):
            with self.subTest(path=path):
                self.assertEqual(plan([path]), jobs)

    def test_regular_pr(self):
        jobs = plan(["daemon/main.cc"])
        self.assertFalse(jobs["full"])
        self.assertEqual([(cell["arch"], cell["ipo"]) for cell in jobs["windows"]], [("x64", "ON")])
        self.assertEqual([(cell["docker-image"], cell["version"]) for cell in jobs["rhel"]], [("almalinux", 9)])
        self.assertTrue(jobs["build-headless"] and jobs["build-desktop"])
        self.assertFalse(jobs["test-s390x"] or jobs["test-core"] or jobs["test-core-or-qt"])

    def test_windows_architectures(self):
        for path in ("daemon/daemon-win32.cc", "dist/inno/setup.iss", "libtransmission/session.cc"):
            jobs = plan([path])
            self.assertFalse(jobs["full"])
            self.assertEqual([cell["arch"] for cell in jobs["windows"]], ["x86", "x64", "arm64"])

    def test_platform_tests(self):
        for path in ("libtransmission/session.cc", "tests/libtransmission/test.cc", "tests/assets/a"):
            jobs = plan([path])
            self.assertTrue(jobs["test-s390x"] and jobs["test-core"] and jobs["test-core-or-qt"])
        jobs = plan(["utils/show.cc"])
        self.assertFalse(jobs["test-s390x"])
        self.assertTrue(jobs["test-core"] and jobs["test-core-or-qt"])

    def test_mac_pr(self):
        for path in ("macosx/App/AppController.mm", "Retransmission.xcodeproj/project.pbxproj"):
            with self.subTest(path=path):
                jobs = plan([path])
                self.assertTrue(jobs["make-mac"])
                self.assertFalse(jobs["build-desktop"] or jobs["make-source-tarball"])
                self.assertFalse(jobs["full"] or jobs["windows"] or jobs["rhel"])

    def test_docs(self):
        self.assertFalse(any(plan(["docs/README.md"]).values()))

    def test_core(self):
        jobs = plan(["libtransmission/session.cc"])
        self.assertTrue(jobs["build-headless"] and jobs["make-gtk"] and jobs["make-qt"])
        for platform in ("linux", "windows"):
            self.assertEqual(toolkits(jobs, platform), ["core"])

    def test_gui(self):
        for client, versions in (("gtk", ["gtk3", "gtk4"]), ("qt", ["qt5", "qt6"])):
            for path in (f"{client}/client.cc", f"tests/{client}/test.cc"):
                with self.subTest(path=path):
                    jobs = plan([path])
                    self.assertTrue(jobs[f"make-{client}"] and jobs["test-desktop"])
                    self.assertTrue(jobs["build-desktop"] and jobs["make-source-tarball"])
                    self.assertFalse(jobs["build-headless"] or jobs["test-core"])
                    self.assertEqual(bool(jobs["windows"]), client == "qt")
                    self.assertEqual(jobs["test-core-or-qt"], client == "qt")
                    self.assertFalse(jobs["test-s390x"])
                    self.assertEqual(toolkits(jobs, "linux"), versions)
                    self.assertEqual(toolkits(jobs, "windows"), ["qt6"] if client == "qt" else [])

    def test_shared_gui_tests(self):
        for path in ("tests/interop/test.py", "tests/desktop-file-test.cmake", "tests/CMakeLists.txt"):
            jobs = plan([path])
            self.assertTrue(jobs["make-gtk"] and jobs["make-qt"] and jobs["test-desktop"])

    def test_mixed_changes(self):
        jobs = plan(["daemon/main.cc", "tests/gtk/a.cc", "tests/utils/b.cc"])
        self.assertTrue(jobs["make-daemon"] and jobs["make-utils"] and jobs["test-core"])
        self.assertEqual(toolkits(jobs, "linux"), ["daemon", "gtk3", "gtk4", "utils"])
        self.assertEqual(toolkits(jobs, "windows"), ["daemon", "utils"])

    def test_tidy_config(self):
        for path in (".clang-tidy", "qt/.clang-tidy"):
            for platform in ("linux", "windows"):
                self.assertEqual(toolkits(plan([path]), platform), toolkits(plan([], full=True), platform))

    def test_application_library(self):
        jobs = plan(["libtransmission-app/torrent.cc"])
        self.assertTrue(jobs["make-gtk"] and jobs["make-qt"] and jobs["test-core"])
        for flag in ("make-android", "make-cli", "make-daemon", "make-utils", "make-mac", "test-tsan"):
            self.assertFalse(jobs[flag], flag)

    def test_local_cmake(self):
        for client in ("gtk", "qt"):
            jobs = plan([f"{client}/CMakeLists.txt"])
            self.assertTrue(jobs[f"make-{client}"] and jobs["test-desktop"])
            self.assertFalse(jobs["full"] or jobs["make-android"] or jobs["build-headless"])
            self.assertEqual(bool(jobs["windows"]), client == "qt")

    def test_translation_only(self):
        for path in ("qt/translations/transmission_it.ts", "po/it.po"):
            self.assertEqual([key for key, value in plan([path]).items() if value], ["test-translations"])
        jobs = plan(["po/it.po", "qt/main.cc"])
        self.assertTrue(jobs["test-translations"] and jobs["make-qt"])

    def test_test_dependencies(self):
        jobs = plan(["tests/libtransmission/assets/a.torrent"])
        self.assertTrue(jobs["make-gtk"] and jobs["test-tsan"])
        self.assertFalse(jobs["make-utils"])
        jobs = plan(["tests/utils/remote-test.cc"])
        self.assertTrue(jobs["make-utils"] and jobs["test-desktop"])
        self.assertFalse(jobs["test-tsan"] or jobs["test-s390x"])

    def test_web(self):
        self.assertFalse(any(plan(["web/src/main.js"]).values()))
        self.assertTrue(plan(["web/public_html/app.js"])["make-source-tarball"])
