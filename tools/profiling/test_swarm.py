"""Check the swarm rig's orchestrator and runner without Docker.

Usage (from the repository root)
-------------------------------
    python3 -m unittest discover -s tools/profiling -v
    PYTHONPATH=tools/profiling python3 -m unittest test_swarm -v

Feeds swarm_benchmark.py's aggregation and failure checks made-up leecher
reports, and runs run-swarm.sh against a stub docker that records its calls.
Also runs swarm/test_peer.py, which skips when libtorrent is not installed.
"""

import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest

from filesystem_benchmark import disk_target_eligible, filesystem_info
from swarm_benchmark import (LIBTORRENT_UPLOAD_TOLERANCE, MIB, aggregate, bytes_at, check_room, check_run,
                             disk_counters, evict, finish, memory_available, percentile, ram_copies, record_failure,
                             resident_bytes, round_trips, setup, swarm_report, wait_for_reports, wait_for_setup)

SEED = "172.18.0.2"


def load_tests(loader, tests, pattern):
    # swarm/ is not a package, so discovery from here does not reach its tests.
    sys.path.insert(0, str(Path(__file__).with_name("swarm")))
    tests.addTests(loader.loadTestsFromName("test_peer"))
    return tests


def leecher(name, first_byte, finished, size=100 * MIB, **changes):
    """A leecher report whose times are seconds after a starting line at 1000."""
    report = {"name": name, "outcome": "finished", "error": None, "hash_failures": 0,
              "times": {"added": 1000.1, "connected": 1000.2, "first_byte": 1000 + first_byte,
                        "finished": 1000 + finished},
              "seconds": {}, "payload_bytes": size, "total_bytes": size, "done_bytes": size,
              "failed_bytes": 0, "redundant_bytes": 0, "mib_per_second": size / MIB / (finished - first_byte),
              "peers": [f"{SEED}:51413"], "encryption": ["rc4"], "cpu": {},
              "samples": [{"time": 1000 + first_byte, "payload_bytes": 0},
                          {"time": 1000 + finished, "payload_bytes": size}]}
    report.update(changes)
    return report


class AggregateTest(unittest.TestCase):
    def test_times_are_seconds_after_the_starting_line(self):
        result = aggregate([leecher("b", 10, 20), leecher("a", 12, 32)], 1000)
        self.assertEqual([row["name"] for row in result["leechers"]], ["a", "b"])
        self.assertAlmostEqual(result["leechers"][0]["connected_seconds"], 0.2)
        self.assertEqual(result["leechers"][0]["first_byte_seconds"], 12)
        swarm = result["swarm"]
        self.assertEqual((swarm["reported"], swarm["finished"]), (2, 2))
        self.assertEqual(swarm["last_finish_seconds"], 32)
        self.assertEqual(swarm["mib_per_second"], 200 / 32)
        self.assertEqual(swarm["finished_seconds"], {"first": 20, "median": 26, "last": 32, "spread": 12})
        self.assertEqual(swarm["first_byte_seconds"]["spread"], 2)

    def test_window_after_the_last_first_byte_interpolates_samples(self):
        # At 12 s, b is a fifth of its way from 10 s to 20 s; a has not started.
        window = aggregate([leecher("b", 10, 20), leecher("a", 12, 32)], 1000)["swarm"]["after_last_first_byte"]
        self.assertEqual(window["start_seconds"], 12)
        self.assertEqual(window["seconds"], 20)
        self.assertAlmostEqual(window["payload_bytes"], 180 * MIB)
        self.assertAlmostEqual(window["mib_per_second"], 9)

    def test_a_window_under_a_second_has_no_rate(self):
        window = aggregate([leecher("a", 10, 20), leecher("b", 19.5, 20)], 1000)["swarm"]["after_last_first_byte"]
        self.assertIsNone(window["mib_per_second"])

    def test_an_unfinished_leecher_leaves_the_swarm_without_rates(self):
        late = leecher("b", 10, 20, outcome="timeout")
        del late["times"]["finished"]
        swarm = aggregate([leecher("a", 10, 20), late], 1000)["swarm"]
        self.assertEqual(swarm, {"reported": 2, "finished": 1})

    def test_bytes_at_clamps_outside_the_samples(self):
        samples = [{"time": 10, "payload_bytes": 100}, {"time": 20, "payload_bytes": 300}]
        self.assertEqual(bytes_at(samples, 5), 0)
        self.assertEqual(bytes_at(samples, 10), 100)
        self.assertEqual(bytes_at(samples, 15), 200)
        self.assertEqual(bytes_at(samples, 25), 300)
        self.assertEqual(bytes_at([], 25), 0)


class CheckTest(unittest.TestCase):
    def test_a_clean_run_passes(self):
        reports = [leecher("a", 10, 20), leecher("b", 10, 20)]
        self.assertEqual(check_run(reports, 2, 100 * MIB, SEED, 200 * MIB, 0), [])

    def test_each_failure_is_named(self):
        reports = [leecher("a", 10, 20, hash_failures=2),
                   leecher("b", 10, 20, outcome="timeout", done_bytes=5),
                   leecher("c", 10, 20, peers=[f"{SEED}:51413", "172.18.0.9:6881"]),
                   leecher("d", 10, 20, outcome="error", error="disk full")]
        problems = check_run(reports, 5, 100 * MIB, SEED, 500 * MIB, 0)
        self.assertEqual(len(problems), 6)
        self.assertIn("1 of 5 leechers did not report", problems)
        self.assertIn("a: 2 hash failures", problems)
        self.assertTrue(any(problem.startswith("b: did not finish (timeout), 5 of") for problem in problems))
        self.assertIn(f"c: had peers other than the seed {SEED}: 172.18.0.9:6881", problems)
        self.assertIn("d: disk full", problems)

    def test_the_seed_must_upload_every_copy(self):
        reports = [leecher("a", 10, 20), leecher("b", 10, 20)]
        self.assertEqual(len(check_run(reports, 2, 100 * MIB, SEED, 200 * MIB - 1, 0)), 1)
        self.assertEqual(len(check_run(reports, 2, 100 * MIB, SEED, None, 0)), 1)

    def test_libtorrent_may_count_a_little_short(self):
        reports = [leecher("a", 10, 20), leecher("b", 10, 20)]
        tolerance = LIBTORRENT_UPLOAD_TOLERANCE
        self.assertEqual(check_run(reports, 2, 100 * MIB, SEED, 200 * MIB * 0.999, tolerance), [])
        self.assertEqual(len(check_run(reports, 2, 100 * MIB, SEED, 200 * MIB * 0.998, tolerance)), 1)

    def test_report_shows_a_leecher_without_a_rate(self):
        # A download that finishes between two polls has its first byte and finish at one time.
        reports = [leecher("a", 10, 20), leecher("b", 10, 10.0001, mib_per_second=None)]
        metrics = {"settings": {"leechers": 2, "seed_client": "libtorrent"}, **aggregate(reports, 1000)}
        lines = swarm_report(metrics).splitlines()
        self.assertRegex(lines[3], r"^b +10\.00 +10\.00 +- +0$")


class HelperTest(unittest.TestCase):
    def test_percentiles_use_nearest_rank(self):
        values = list(range(1, 101))
        self.assertEqual(percentile(values, 50), 50)
        self.assertEqual(percentile(values, 99), 99)
        self.assertEqual(percentile([7.0], 99), 7.0)
        self.assertEqual(round_trips([3, 1, 2]), {"count": 3, "p50_ms": 2, "p99_ms": 3, "max_ms": 3})
        self.assertEqual(round_trips([])["count"], 0)

    def test_disk_counters_are_deltas(self):
        before = dict(blocks_read=10, read_runs=5, cached_reads=0, blocks_written=4)
        after = dict(blocks_read=410, read_runs=105, cached_reads=100, blocks_written=4)
        result = disk_counters(before, after)
        self.assertEqual(result["delta"]["blocks_read"], 400)
        self.assertEqual(result["delta"]["blocks_written"], 0)
        self.assertEqual(result["blocks_per_read_run"], 4)
        self.assertEqual(result["cached_read_share"], 0.2)
        self.assertEqual(disk_counters({}, {}), {"delta": dict.fromkeys(result["delta"], 0),
                                                 "blocks_per_read_run": None, "cached_read_share": None})

    def test_room_for_every_copy(self):
        # tmpfs holds the library's copy too; bind storage keeps it on disk.
        self.assertEqual(ram_copies(4, "bind"), 4)
        self.assertEqual(ram_copies(4, "tmpfs"), 5)
        check_room(4, MIB, 4.4 * MIB, MIB)
        with self.assertRaisesRegex(RuntimeError, "5 copies"):
            check_room(5, MIB, 4.4 * MIB, MIB)
        with self.assertRaisesRegex(RuntimeError, "library"):
            check_room(1, MIB, 100 * MIB, MIB - 1)

    def test_waiting_for_reports_needs_every_one_ready(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a.json").write_text(json.dumps({"name": "a", "final": True}))
            with self.assertRaisesRegex(TimeoutError, "two seeds"):
                wait_for_reports(root, 2, 0.2, "two seeds")
            (root / "b.json").write_text(json.dumps({"name": "b", "final": False}))
            with self.assertRaisesRegex(TimeoutError, "final totals"):
                wait_for_reports(root, 2, 0.2, "final totals", ready=lambda report: report["final"])
            self.assertEqual([report["name"] for report in wait_for_reports(root, 2, 0.2, "two seeds")], ["a", "b"])
            (root / "b.json").write_text(json.dumps({"name": "b", "error": "disk full"}))
            with self.assertRaisesRegex(RuntimeError, "b: disk full"):
                wait_for_reports(root, 2, 0.2, "two seeds")

    def test_memory_available_reads_meminfo(self):
        with tempfile.TemporaryDirectory() as directory:
            meminfo = Path(directory) / "meminfo"
            meminfo.write_text("MemTotal:  100 kB\nMemAvailable:   2048 kB\n")
            self.assertEqual(memory_available(meminfo), 2 * MIB)
            meminfo.write_text("MemTotal:  100 kB\n")
            with self.assertRaisesRegex(RuntimeError, "MemAvailable"):
                memory_available(meminfo)

    @unittest.skipUnless(sys.platform == "linux", "mincore and posix_fadvise")
    def test_eviction_drops_the_payload_from_the_page_cache(self):
        # The bind library's default directory, which git ignores. A RAM-backed one cannot drop the pages.
        work = Path(__file__).with_name("work")
        work.mkdir(exist_ok=True)
        if not disk_target_eligible(filesystem_info(work), "bind"):
            self.skipTest(f"{work} is not on a disk")
        with tempfile.TemporaryDirectory(dir=work) as directory:
            path = Path(directory) / "payload.bin"
            path.write_bytes(os.urandom(MIB))
            os.sync()
            self.assertEqual(resident_bytes(path), MIB)
            result = evict(path)
            self.assertEqual(result, {"done": True, "resident_bytes_before": MIB})
            (Path(directory) / "empty").touch()
            self.assertEqual(resident_bytes(Path(directory) / "empty"), 0)

    @unittest.skipUnless(Path("/dev/shm").is_dir(), "a tmpfs at /dev/shm")
    def test_eviction_fails_when_the_pages_stay(self):
        # tmpfs pages are the file itself, so they cannot be dropped.
        with tempfile.TemporaryDirectory(dir="/dev/shm") as directory:
            path = Path(directory) / "payload.bin"
            path.write_bytes(os.urandom(MIB))
            with self.assertRaisesRegex(RuntimeError, f"left {MIB} bytes"):
                evict(path)

    def test_the_first_failure_is_kept(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            record_failure(root, RuntimeError("the setup failed"))
            record_failure(root, TimeoutError("stopped by SIGTERM"))
            self.assertEqual((root / "failure.txt").read_text(), "RuntimeError: the setup failed\n")

    def test_the_run_waits_for_the_setup(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with self.assertRaisesRegex(TimeoutError, "the setup"):
                wait_for_setup(root, 0.2)
            (root / "setup.json").write_text('{"files": ["payload.bin"]}')
            self.assertEqual(wait_for_setup(root, 0.2), {"files": ["payload.bin"]})

    def test_finishing_ignores_later_stop_requests(self):
        previous = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
        self.addCleanup(signal.signal, signal.SIGTERM, previous[0])
        self.addCleanup(signal.signal, signal.SIGINT, previous[1])
        with tempfile.TemporaryDirectory() as directory:
            finish(Path(directory))
            self.assertTrue((Path(directory) / "done").exists())
            self.assertIs(signal.getsignal(signal.SIGTERM), signal.SIG_IGN)

    def test_arguments_fail_before_any_work(self):
        script = Path(__file__).with_name("swarm_benchmark.py")
        with tempfile.TemporaryDirectory() as directory:
            for arguments, message in ((["--leechers", "51"], "between 1 and 50"),
                                       (["--evict-cache", "1"], "needs bind storage"),
                                       (["--evict-cache", "1", "--storage", "bind"], "needs full verify mode"),
                                       (["--expect-block-profiling", "OFF"], "image profiling mode differs")):
                with self.subTest(arguments=arguments):
                    result = subprocess.run([sys.executable, str(script), "--results", directory, *arguments],
                                            env=dict(os.environ, TR_PROFILE_BUILD_ENABLED="ON"),
                                            capture_output=True, text=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(message, result.stderr)
                    self.assertEqual(os.listdir(directory), [])


class SetupTest(unittest.TestCase):
    def test_setup_writes_the_payload_and_the_torrent(self):
        previous = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
        self.addCleanup(signal.signal, signal.SIGTERM, previous[0])
        self.addCleanup(signal.signal, signal.SIGINT, previous[1])
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            create = root / "create"
            # Stands in for transmission-create: writes the --outfile it is given.
            create.write_text("#!/bin/sh\nwhile [ $# -gt 1 ]; do [ \"$1\" = --outfile ] && echo torrent > \"$2\"; shift; done\n")
            create.chmod(0o755)
            results = root / "results"
            results.mkdir()
            args = argparse.Namespace(library=root / "library" / "swarm-1", leechers=1, storage="bind", size_mib=2,
                                      piece_size_kib=16, timeout=10, create=create)
            args.library.parent.mkdir()
            # The setup stays up until the run is over.
            (results / "done").touch()
            setup(args, results)
            prepared = json.loads((results / "setup.json").read_text())
            self.assertEqual(prepared["content_root"], str(args.library / "payload"))
            self.assertEqual(prepared["files"], ["payload.bin"])
            self.assertEqual((args.library / "payload" / "payload.bin").stat().st_size, 2 * MIB)
            self.assertEqual((results / "payload.torrent").read_text(), "torrent\n")
            # A second setup into the same directory would mix two runs.
            with self.assertRaises(FileExistsError):
                setup(args, results)


class RunSwarmScriptTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        self.calls = root / "calls.jsonl"
        git = root / "git"
        git.write_text("#!/bin/sh\nif [ \"$1\" = rev-parse ]; then echo test-revision; fi\n")
        docker = root / "docker"
        docker.write_text(
            "#!/usr/bin/env python3\nimport json, os, sys\n"
            "keys = ('BLOCK_PROFILING', 'DISK_IO_WORKERS', 'PEER_ENCRYPTION', 'LEECHERS', 'SEED_CLIENT', "
            "'EVICT_CACHE', 'SEED_VERIFY_MODE', 'WORK_STORAGE', 'SWARM_RESULTS', 'RUN_ID', 'LIBRARY_TMPFS_MIB', "
            "'DOWNLOAD_TMPFS_MIB')\n"
            "with open(os.environ['STUB_CALLS'], 'a') as log:\n"
            "    log.write(json.dumps({'command': sys.argv[1:], **{key: os.environ.get(key) for key in keys}}) + '\\n')\n"
            # As the setup service does, with bind storage.
            "if 'up' in sys.argv and os.environ['WORK_STORAGE'] == 'bind':\n"
            "    os.mkdir(os.path.join(os.environ['WORK_DIRECTORY'], os.environ['RUN_ID']))\n"
            "sys.exit(int(os.environ.get('STUB_UP_STATUS', '0')) if 'up' in sys.argv else 0)\n")
        git.chmod(0o755)
        docker.chmod(0o755)
        self.env = dict(os.environ, PATH=f"{root}{os.pathsep}{os.environ['PATH']}", STUB_CALLS=str(self.calls),
                        WORK_DIRECTORY=str(root / "work"))
        for key in ("BLOCK_PROFILING", "DISK_IO_WORKERS", "PEER_ENCRYPTION", "WORK_STORAGE", "LEECHERS",
                    "SEED_CLIENT", "EVICT_CACHE", "SEED_VERIFY_MODE", "SIZE_MIB"):
            self.env.pop(key, None)

    def run_script(self, *arguments, **env):
        result = subprocess.run(["bash", str(Path(__file__).with_name("run-swarm.sh").resolve()), *arguments],
                                env=dict(self.env, **env), capture_output=True, text=True)
        calls = [json.loads(line) for line in self.calls.read_text().splitlines()] if self.calls.exists() else []
        self.calls.unlink(missing_ok=True)
        for line in result.stdout.splitlines():
            if line.startswith("Results: "):
                shutil.rmtree(line.removeprefix("Results: "), ignore_errors=True)
        return result, [call for call in calls if call["command"][0] == "compose"]

    def test_defaults_build_both_images_then_run_and_clean_up(self):
        result, calls = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        commands = [call["command"] for call in calls]
        self.assertEqual(commands[0], ["compose", "-f", "tools/profiling/compose.yaml", "build"])
        swarm = ["compose", "-f", "tools/profiling/compose.swarm.yaml"]
        self.assertEqual(commands[1], swarm + ["build"])
        self.assertEqual(commands[2], swarm + ["up", "--scale", "leecher=4", "--exit-code-from", "benchmark"])
        self.assertEqual(commands[3], swarm + ["logs", "--no-color"])
        self.assertEqual(commands[4], swarm + ["down", "--volumes", "--remove-orphans", "--timeout", "30"])
        run = calls[2]
        self.assertEqual((run["BLOCK_PROFILING"], run["DISK_IO_WORKERS"], run["PEER_ENCRYPTION"]), ("ON", "2", "preferred"))
        self.assertEqual((run["SEED_CLIENT"], run["WORK_STORAGE"], run["EVICT_CACHE"], run["SEED_VERIFY_MODE"]),
                         ("retransmission", "tmpfs", "0", "fast"))
        self.assertEqual((run["LIBRARY_TMPFS_MIB"], run["DOWNLOAD_TMPFS_MIB"]), ("1088", "1088"))
        self.assertRegex(run["SWARM_RESULTS"], r"tools/profiling/results/swarm-\d{8}T\d{6}Z$")
        self.assertEqual(run["RUN_ID"], Path(run["SWARM_RESULTS"]).name)

    def test_flags_and_environment_reach_compose(self):
        result, calls = self.run_script("--block-profiling", "OFF", "--disk-io-workers", "4", "--encryption", "allowed",
                                        "--storage", "bind", LEECHERS="16", SEED_CLIENT="libtorrent", EVICT_CACHE="1",
                                        SEED_VERIFY_MODE="full", SIZE_MIB="64", BLOCK_PROFILING="ON")
        self.assertEqual(result.returncode, 0, result.stderr)
        up = next(call for call in calls if "up" in call["command"])
        self.assertEqual(up["command"][:7], ["compose", "-f", "tools/profiling/compose.swarm.yaml",
                                             "-f", "tools/profiling/compose.swarm.bind.yaml", "--profile", "baseline"])
        self.assertIn("leecher=16", up["command"])
        self.assertEqual((up["BLOCK_PROFILING"], up["DISK_IO_WORKERS"], up["PEER_ENCRYPTION"]), ("OFF", "4", "allowed"))
        self.assertEqual((up["WORK_STORAGE"], up["EVICT_CACHE"], up["DOWNLOAD_TMPFS_MIB"]), ("bind", "1", "128"))
        self.assertEqual(up["SEED_VERIFY_MODE"], "full")

    def test_the_run_exits_with_the_benchmark_status_and_still_cleans_up(self):
        result, calls = self.run_script(STUB_UP_STATUS="3")
        self.assertEqual(result.returncode, 3)
        self.assertIn("failure.txt", result.stderr)
        self.assertIn("down", calls[-1]["command"])

    def test_a_failed_run_removes_its_library_directory(self):
        work = Path(self.env["WORK_DIRECTORY"])
        result, calls = self.run_script("--storage", "bind", STUB_UP_STATUS="2")
        self.assertEqual(result.returncode, 2)
        self.assertIn("down", calls[-1]["command"])
        self.assertEqual(os.listdir(work), [])

    def test_bad_settings_fail_before_docker(self):
        for arguments, env, message in (([], {"LEECHERS": "0"}, "between 1 and 50"),
                                        ([], {"LEECHERS": "51"}, "between 1 and 50"),
                                        ([], {"SEED_CLIENT": "qbittorrent"}, "retransmission or libtorrent"),
                                        ([], {"EVICT_CACHE": "1", "SEED_VERIFY_MODE": "full"}, "needs bind storage"),
                                        (["--storage", "bind"], {"EVICT_CACHE": "1"}, "needs full verify mode"),
                                        ([], {"SEED_VERIFY_MODE": "slow"}, "fast or full"),
                                        ([], {"EVICT_CACHE": "yes"}, "0 or 1"),
                                        ([], {"SIZE_MIB": "0"}, "positive"),
                                        (["--storage", "container-layer"], {}, "tmpfs or bind"),
                                        (["--disk-io-workers", "65"], {}, "between 0 and 64"),
                                        (["--leechers", "4"], {}, "Unknown option")):
            with self.subTest(arguments=arguments, env=env):
                result, calls = self.run_script(*arguments, **env)
                self.assertEqual(result.returncode, 1)
                self.assertIn(message, result.stderr)
                self.assertEqual(calls, [])


if __name__ == "__main__":
    unittest.main()
