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
        for path in (".github/ci/plan.py", ".github/workflows/actions.yml", ".github/actions/a/action.yml", "release/a"):
            self.assertEqual(plan([path]), jobs)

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
                    self.assertEqual(jobs["build-windows"], client == "qt")
                    self.assertEqual(jobs["test-core-or-qt"], client == "qt")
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
        jobs = plan(["qt/.clang-tidy"])
        for platform in ("linux", "windows"):
            self.assertEqual(toolkits(jobs, platform), toolkits(plan([], full=True), platform))
