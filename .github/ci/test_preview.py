import re
import unittest
from pathlib import Path

from plan import plan
from preview import CHECKS, STATIC, preview


class PreviewTest(unittest.TestCase):
    workflow = (Path(__file__).parent.parent / "workflows/actions.yml").read_text()

    def test_pr_triggers(self):
        triggers = self.workflow.split("  pull_request:\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("types: [opened, synchronize, reopened]", triggers)

    def test_workflow(self):
        workflow = self.workflow
        jobs = re.split(r"^  ([\w-]+):$", workflow.split("\njobs:\n")[1], flags=re.M)
        blocks = dict(zip(jobs[1::2], jobs[2::2]))
        outputs = re.findall(r"steps\.plan\.outputs\.([\w-]+)", blocks.pop("what-to-make"))
        self.assertEqual(set(outputs), set(plan([])))
        self.assertIn("github.event_name == 'push'", blocks.pop("prune-caches"))
        expected = {name: flag for flag, names in CHECKS.items() for name in names}
        self.assertEqual(set(blocks), set(expected))
        for name, block in blocks.items():
            guard = re.search(r"^    if: (.+)$", block, re.M).group(1).strip("$ {}")
            flag = expected[name]
            condition = "!= '[]'" if isinstance(plan([])[flag], list) else "== 'true'"
            self.assertEqual(guard, f"needs.what-to-make.outputs.{flag} {condition}", name)
            if name in STATIC:
                cells = re.findall(r"^          - (?:version|cmake): (\S+)", block, re.M)
                self.assertEqual(cells, list(STATIC[name]))
            elif "    strategy:" in block:
                self.assertIn(f"fromJSON(needs.what-to-make.outputs.{flag})", block)

    def test_explanation(self):
        result = preview(["libtransmission-app/a.cc"])
        self.assertIn("libtransmission-app -> qt", result["jobs"]["sanitizer-tests-windows"])
        self.assertIn("clang-tidy-linux (core)", result["jobs"])
        self.assertNotIn("clang-tidy-linux (qt6)", result["jobs"])

    def test_profiles(self):
        self.assertEqual(list(preview([])["jobs"]), ["what-to-make"])
        full = preview([], full=True)
        main = preview([], main=True)
        self.assertEqual(full["outputs"], main["outputs"])
        self.assertEqual(set(main["jobs"]), set(full["jobs"]) | {"prune-caches"})

    def test_rename(self):
        from unittest.mock import patch
        from plan import changes

        diff = b"D\0qt/translations/a.ts\0A\0gtk/a new file.cc\0"
        with patch("plan.subprocess.check_output", return_value=diff):
            paths, deleted = changes("HEAD")
        jobs = plan(paths, deleted=deleted)
        self.assertTrue(jobs["make-gtk"] and jobs["make-qt"] and jobs["test-translations"])
