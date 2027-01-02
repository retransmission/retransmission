"""Check the swarm rig's orchestrator and runner without Docker.

Usage (from the repository root)
-------------------------------
    python3 -m unittest discover -s tools/profiling/swarm -v
    PYTHONPATH=tools/profiling/swarm python3 -m unittest test_swarm -v

Feeds swarm_benchmark.py's aggregation and failure checks made-up leecher
reports, and runs run-swarm.sh against a stub docker that records its calls.
Also runs peer/test_peer.py, which skips when libtorrent is not installed.
"""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

# filesystem_benchmark.py is one directory up.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import cgroup_v2
from filesystem_benchmark import disk_target_eligible, filesystem_info
from swarm_benchmark import (LIBTORRENT_UPLOAD_TOLERANCE, MIB, SHIM_COUNTERS, add_default_route, add_delay, aggregate, bytes_at,
                             check_download, check_room, check_run, connection_rows, daemon_connections, daemon_transports, disk_counters,
                             download_limit_problems, download_report, evict, expected_upload_limits, finish, generate_payload, memory_available,
                             memory_summary, oom_kills, payload_layout, percentile, process_memory, ram_copies,
                             record_failure, resident_bytes, round_trips, seed_rows, setup, shim_delta, shim_report,
                             source_address_problems, swarm_report, transport_counts, transport_problems, udp_buffer_max, wait_for_reports,
                             wait_for_setup, Shim)
import swarm_leecher
from swarm_leecher import leech_report

SEED = "172.18.0.2"


def load_tests(loader, tests, pattern):
    # peer/ is not a package, so discovery from here does not reach its tests.
    sys.path.insert(0, str(Path(__file__).with_name("peer")))
    tests.addTests(loader.loadTestsFromName("test_peer"))
    return tests


def leecher(name, first_byte, finished, size=100 * MIB, **changes):
    """A leecher report whose times are seconds after a starting line at 1000."""
    report = {"name": name, "outcome": "finished", "error": None, "hash_failures": 0,
              "times": {"added": 1000.1, "connected": 1000.2, "first_byte": 1000 + first_byte,
                        "finished": 1000 + finished},
              "seconds": {}, "payload_bytes": size, "total_bytes": size, "done_bytes": size,
              "failed_bytes": 0, "redundant_bytes": 0, "mib_per_second": size / MIB / (finished - first_byte),
              "peers": [f"{SEED}:51413"], "encryption": ["rc4"],
              "connections": [{"peer": f"{SEED}:51413", "transport": "tcp", "incoming": False}], "cpu": {},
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

    def test_report_shows_daemon_leechers(self):
        metrics = {"settings": {"leechers": 1, "seed_client": "retransmission", "leech_client": "retransmission"},
                   **aggregate([leecher("a", 10, 20)], 1000)}
        self.assertEqual(swarm_report(metrics).splitlines()[0],
                         "1 leechers running retransmission, seed: retransmission")

    def test_report_shows_the_round_trip_delay(self):
        metrics = {"settings": {"leechers": 1, "seed_client": "retransmission", "rtt_ms": 100},
                   **aggregate([leecher("a", 10, 20)], 1000)}
        self.assertEqual(swarm_report(metrics).splitlines()[0],
                         "1 leechers, seed: retransmission, round-trip delay 100 ms")

    def test_report_shows_the_piece_order(self):
        reports = [leecher("a", 10, 20, piece_order_displacement=0.01), leecher("b", 10, 20, piece_order_displacement=0.03),
                   leecher("c", 10, 20)]
        metrics = {"settings": {"leechers": 3, "seed_client": "retransmission"}, **aggregate(reports, 1000)}
        self.assertEqual(metrics["leechers"][0]["piece_order_displacement"], 0.01)
        self.assertIn("Piece order displacement, median of leechers: 0.020", swarm_report(metrics))

    def test_report_shows_a_leecher_without_a_rate(self):
        # A download that finishes between two polls has its first byte and finish at one time.
        reports = [leecher("a", 10, 20), leecher("b", 10, 10.0001, mib_per_second=None)]
        metrics = {"settings": {"leechers": 2, "seed_client": "libtorrent"}, **aggregate(reports, 1000)}
        lines = swarm_report(metrics).splitlines()
        self.assertRegex(lines[3], r"^b +10\.00 +10\.00 +- +0$")

    def test_leechers_must_report_the_download_limit_asked_for(self):
        reports = [leecher("a", 10, 20, download_limit_bytes_per_second=7_500_000),
                   leecher("b", 10, 20, download_limit_bytes_per_second=0),
                   {"name": "c", "outcome": "error", "error": "boom"}]
        rows = aggregate(reports, 1000)["leechers"]
        self.assertEqual(rows[0]["download_limit_bytes_per_second"], 7_500_000)
        self.assertEqual(download_limit_problems(rows, 60),
                         ["b: download limit 0 bytes per second; the settings ask for 7500000"])
        metrics = {"settings": {"leechers": 1, "seed_client": "retransmission", "leecher_download_mbit": 60},
                   **aggregate(reports[:1], 1000)}
        self.assertEqual(swarm_report(metrics).splitlines()[0],
                         "1 leechers, each downloading at up to 60 Mbit/s, seed: retransmission")


class TransportTest(unittest.TestCase):
    def test_the_daemons_peers_become_connections(self):
        rpc_peers = [{"address": "172.18.0.5", "port": 6881, "is_utp": True, "is_incoming": True},
                     {"address": "172.18.0.4", "port": 40000, "is_utp": False, "is_incoming": True}]
        self.assertEqual(connection_rows(daemon_connections(rpc_peers)),
                         [{"peer": "172.18.0.4:40000", "transport": "tcp", "incoming": True},
                          {"peer": "172.18.0.5:6881", "transport": "utp", "incoming": True}])

    def test_a_run_over_one_transport_fails_on_any_connection_over_the_other(self):
        utp = [{"peer": "172.18.0.5:6881", "transport": "utp", "incoming": True}]
        mixed = utp + [{"peer": "172.18.0.4:40000", "transport": "tcp", "incoming": True}]
        sides = [("The seed", mixed), ("a", utp)]
        self.assertEqual(transport_problems("utp", sides), ["The seed: connections not over utp: 172.18.0.4:40000"])
        self.assertEqual(transport_problems("tcp", sides), ["The seed: connections not over tcp: 172.18.0.5:6881",
                                                            "a: connections not over tcp: 172.18.0.5:6881"])
        self.assertEqual(transport_problems("both", sides), [])
        self.assertEqual(transport_counts(mixed), {"tcp": 1, "utp": 1})
        self.assertEqual(transport_counts([]), {"tcp": 0, "utp": 0})

    def test_the_daemon_must_allow_utp_when_asked(self):
        class Rpc:
            def __init__(self, utp):
                self.utp = utp

            def call(self, method, **arguments):
                return {"tcp_enabled": True, "utp_enabled": self.utp}

        self.assertEqual(daemon_transports(Rpc(False), utp=False), {"tcp_enabled": True, "utp_enabled": False})
        transports = daemon_transports(Rpc(True), utp=True, route="eth0")
        self.assertIn("udp_buffer_max_bytes", transports)
        self.assertEqual(transports["added_default_route"], "eth0")
        with self.assertRaisesRegex(RuntimeError, "ENABLE_UTP"):
            daemon_transports(Rpc(False), utp=True)

    ROUTES = ("Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
              "eth0\t000012AC\t00000000\t0001\t0\t0\t0\t0000FFFF\t0\t0\t0\n")
    DEFAULT = "eth0\t00000000\t00000000\t0001\t0\t0\t0\t00000000\t0\t0\t0\n"

    def route_fixture(self, helper_body):
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        routes, helper = directory / "route", directory / "swarm-route"
        routes.write_text(self.ROUTES)
        helper.write_text(f"#!/bin/sh\n{helper_body}\n")
        helper.chmod(0o755)
        return routes, helper

    def test_the_route_goes_through_the_one_interface(self):
        routes, helper = self.route_fixture(f"echo \"$1\" > \"$(dirname \"$0\")/interface\"; "
                                            f"printf '{self.DEFAULT}' >> \"$(dirname \"$0\")/route\"")
        self.assertEqual(add_default_route(helper, routes), "eth0")
        self.assertEqual((helper.parent / "interface").read_text(), "eth0\n")

    def test_a_route_that_fails_or_is_missing_stops_the_run(self):
        routes, helper = self.route_fixture("echo 'Operation not permitted' >&2; exit 1")
        with self.assertRaisesRegex(RuntimeError, "Operation not permitted.*CAP_NET_ADMIN"):
            add_default_route(helper, routes)
        routes, helper = self.route_fixture("true")
        with self.assertRaisesRegex(RuntimeError, "no default route"):
            add_default_route(helper, routes)
        helper.chmod(0o644)
        with self.assertRaisesRegex(RuntimeError, "Permission denied.*CAP_NET_ADMIN"):
            add_default_route(helper, routes)

    def test_a_network_with_a_way_out_gets_no_route(self):
        routes, helper = self.route_fixture("exit 1")
        routes.write_text(self.ROUTES + self.DEFAULT)
        with self.assertRaisesRegex(RuntimeError, "must be internal"):
            add_default_route(helper, routes)
        routes.write_text(self.ROUTES + self.ROUTES.splitlines()[1].replace("eth0", "eth1") + "\n")
        with self.assertRaisesRegex(RuntimeError, "one network interface"):
            add_default_route(helper, routes)

    def test_no_source_address_is_a_named_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "seed.log"
            log.write_text("[2026-11-27 00:00:00.000] ERR ip-cache.cc:275 Couldn't obtain source address in any IP "
                           "protocol, no network connections possible\n")
            self.assertEqual(source_address_problems(log), [
                "Our daemon has no source address, so it sends no µTP: seed.log has \"Couldn't obtain source address\""])
            log.write_text("[2026-11-27 00:00:00.000] INF session.cc:1 Transmission started\n")
            self.assertEqual(source_address_problems(log), [])

    def test_udp_buffer_caps_are_bytes_or_none(self):
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "rmem_max").write_text("7340032\n")
            self.assertEqual(udp_buffer_max(Path(directory)), {"receive": 7340032, "send": None})

    def test_reports_count_connections_by_transport(self):
        reports = [leecher("a", 10, 20)]
        metrics = {"settings": {"leechers": 1, "seed_client": "retransmission"}, **aggregate(reports, 1000),
                   "connections": {"seed": {"tcp": 0, "utp": 1}, "leechers": {"tcp": 0, "utp": 1}}}
        self.assertEqual(metrics["leechers"][0]["connections"], reports[0]["connections"])
        self.assertIn("Connections by transport: seed tcp 0, utp 1; leechers tcp 0, utp 1", swarm_report(metrics))


class HelperTest(unittest.TestCase):
    def test_percentiles_use_nearest_rank(self):
        values = list(range(1, 101))
        self.assertEqual(percentile(values, 50), 50)
        self.assertEqual(percentile(values, 99), 99)
        self.assertEqual(percentile([7.0], 99), 7.0)
        self.assertEqual(round_trips([3, 1, 2]), {"count": 3, "p50_ms": 2, "p99_ms": 3, "max_ms": 3})
        self.assertEqual(round_trips([])["count"], 0)

    def test_disk_counters_are_deltas(self):
        before = dict(blocks_read=10, read_runs=5, blocks_written=4, hashes_from_buffers=1)
        after = dict(blocks_read=410, read_runs=105, blocks_written=4, hashes_from_buffers=31,
                     hashes_from_disk=10)
        result = disk_counters(before, after)
        self.assertEqual(result["delta"]["blocks_read"], 400)
        self.assertEqual(result["delta"]["blocks_written"], 0)
        self.assertEqual(result["blocks_per_read_run"], 4)
        self.assertEqual(result["hashes_from_buffers_share"], 0.75)
        self.assertEqual(disk_counters({}, {}), {"delta": dict.fromkeys(result["delta"], 0),
                                                 "blocks_per_read_run": None,
                                                 "hashes_from_buffers_share": None})

    def test_room_for_every_copy(self):
        # tmpfs holds the library's copy too; bind storage keeps it on disk.
        self.assertEqual(ram_copies("upload", 4, "bind"), 4)
        self.assertEqual(ram_copies("upload", 4, "tmpfs"), 5)
        # The seeds share one copy.
        self.assertEqual(ram_copies("download", 4, "tmpfs"), 2)
        check_room(4, MIB, 4.4 * MIB, {"library": MIB})
        with self.assertRaisesRegex(RuntimeError, "5 copies"):
            check_room(5, MIB, 4.4 * MIB, {"library": MIB})
        with self.assertRaisesRegex(RuntimeError, "The seeds' copy has 1.0 MiB free; the payload needs 1.0"):
            check_room(1, MIB, 100 * MIB, {"library": MIB, "seeds' copy": MIB - 1})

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

    def test_process_memory_reads_status_in_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            proc = Path(directory)
            (proc / "42").mkdir()
            (proc / "42" / "status").write_text("Name:\ttransmission-da\nVmHWM:\t  2048 kB\nVmRSS:\t  1024 kB\n"
                                                "RssAnon:\t   512 kB\nRssFile:\t   256 kB\nRssShmem:\t     0 kB\n")
            self.assertEqual(process_memory(42, proc), {"vm_hwm_bytes": 2 * MIB, "rss_bytes": MIB,
                                                        "rss_anon_bytes": MIB // 2, "rss_file_bytes": MIB // 4,
                                                        "rss_shmem_bytes": 0})

    def test_memory_peaks_include_the_final_reading(self):
        samples = [{"seconds": 0, "rss_bytes": 5, "rss_anon_bytes": 3, "rss_file_bytes": 2},
                   {"seconds": 1, "rss_bytes": 9, "rss_anon_bytes": 2, "rss_file_bytes": 7}]
        final = {"vm_hwm_bytes": 20, "rss_bytes": 6, "rss_anon_bytes": 4, "rss_file_bytes": 2}
        self.assertEqual(memory_summary(samples, final), {"vm_hwm_bytes": 20, "rss_anon_max_bytes": 4,
                                                          "rss_file_max_bytes": 7, "samples": samples})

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
        work = Path(__file__).parent.with_name("work")
        work.mkdir(exist_ok=True)
        if not disk_target_eligible(filesystem_info(work), "bind"):
            self.skipTest(f"{work} is not on a disk")
        with tempfile.TemporaryDirectory(dir=work) as directory:
            path = Path(directory) / "payload.bin"
            path.write_bytes(os.urandom(MIB))
            os.sync()
            self.assertEqual(resident_bytes(path), MIB)
            result = evict([path])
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
                evict([path])

    def test_the_first_failure_is_kept(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            record_failure(root, RuntimeError("the setup failed"))
            record_failure(root, TimeoutError("stopped by SIGTERM"))
            self.assertEqual((root / "failure.txt").read_text(), "RuntimeError: the setup failed\n")

    def test_a_failure_names_the_containers_oom_kills(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertEqual(oom_kills(root), 0)
            (root / "memory.events").write_text("low 0\nhigh 0\nmax 40\noom 1\noom_kill 1\n")
            self.assertEqual(oom_kills(root), 1)
            record_failure(root, RuntimeError("Daemon exited with status -9"), oom_kills(root))
            self.assertEqual((root / "failure.txt").read_text(),
                             "RuntimeError: Daemon exited with status -9\n"
                             "The container's memory limit killed 1 of its processes (memory.events oom_kill)\n")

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

    def test_a_refused_argument_ends_the_run_before_any_work(self):
        script = Path(__file__).with_name("swarm_benchmark.py")
        with tempfile.TemporaryDirectory() as directory:
            for arguments, message in ((["--leechers", "51"], "between 1 and 50"),
                                       (["--seeds", "0"], "between 1 and 50"),
                                       (["--files", "10001"], "between 1 and 10000"),
                                       (["--sync-on-close", "1"], "download direction"),
                                       (["--direction", "download", "--sequential", "1"], "upload direction"),
                                       (["--write-pace-mib-per-second", "30"], "download direction"),
                                       (["--io-delay-ms", "-1"], "cannot be negative"),
                                       (["--io-delay-ms", "1", "--seed-client", "libtorrent"], "not to the baseline"),
                                       (["--direction", "download", "--io-device", "259:0", "--write-iops", "5"],
                                        "need --sync-on-close 1"),
                                       (["--files", "0"], "between 1 and 10000"),
                                       (["--transport", "quic"], "invalid choice"),
                                       (["--seed-upload-mbit", "-1"], "rate limits must be 0"),
                                       (["--leecher-download-mbit", "-1"], "rate limits must be 0"),
                                       (["--leecher-download-mbit", "17180"], "(17179 Mbit/s), as libtorrent holds them"),
                                       (["--leecher-download-mbit", "0.000001"], "rate limits must be 0"),
                                       (["--direction", "download", "--fast-seed-upload-mbit", "20000"],
                                        "as libtorrent holds them"),
                                       (["--direction", "download", "--leecher-download-mbit", "60"],
                                        "upload direction"),
                                       (["--direction", "download", "--seed-client", "libtorrent"], "upload direction"),
                                       (["--direction", "download", "--evict-cache", "1", "--storage", "bind",
                                         "--seed-verify-mode", "full"], "upload direction"),
                                       (["--evict-cache", "1"], "needs bind storage"),
                                       (["--evict-cache", "1", "--storage", "bind"], "needs full verify mode"),
                                       (["--io-device", "259:0", "--read-iops", "5", "--storage", "bind"],
                                        "need --evict-cache 1 to upload"),
                                       (["--direction", "download", "--io-device", "259:0", "--read-mib-per-second",
                                         "5", "--storage", "bind"], "need --memory-mib to download"),
                                       (["--direction", "download", "--io-device", "259:0", "--write-iops", "5",
                                         "--sync-on-close", "1", "--files", "64"], "need --files above 64"),
                                       (["--expect-block-profiling", "OFF"], "image profiling mode differs")):
                with self.subTest(arguments=arguments):
                    result = subprocess.run([sys.executable, str(script), "--results", directory, *arguments],
                                            env=dict(os.environ, TR_PROFILE_BUILD_ENABLED="ON"),
                                            capture_output=True, text=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(message, result.stderr)
                    self.assertEqual(sorted(os.listdir(directory)), ["done", "failure.txt"])
                    reason = Path(directory, "failure.txt").read_text()
                    self.assertTrue(reason.startswith("Refused: "), reason)
                    self.assertIn(message, reason)
                    for name in ("done", "failure.txt"):
                        os.unlink(os.path.join(directory, name))
            for arguments in (["--results", directory, "--help"], [f"--results={directory}", "--help"]):
                with self.subTest(arguments=arguments):
                    result = subprocess.run([sys.executable, str(script), *arguments], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0)
                    self.assertEqual(os.listdir(directory), [])
            result = subprocess.run([sys.executable, str(script), f"--results={directory}", "--leechers", "51"],
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(sorted(os.listdir(directory)), ["done", "failure.txt"])


def seed(name, uploaded, limit=0, **changes):
    report = {"name": name, "address": f"172.18.0.{len(name) + 10}", "libtorrent": "2.0.11.0", "port": 51413,
              "upload_limit_bytes_per_second": limit, "uploaded_payload_bytes": uploaded, "cpu": {},
              "peers": [f"{SEED}:51413"], "connections": [{"peer": f"{SEED}:51413", "transport": "tcp", "incoming": False}],
              "error": None, "final": True}
    report.update(changes)
    return report


class DownloadTest(unittest.TestCase):
    def test_one_seed_gets_the_fast_limit(self):
        self.assertEqual(expected_upload_limits(3, 8, None), [1_000_000] * 3)
        self.assertEqual(expected_upload_limits(3, 8, 80), [1_000_000, 1_000_000, 10_000_000])
        # 0 is no limit: an uncapped fast seed among capped ones, or every seed uncapped.
        self.assertEqual(expected_upload_limits(2, 8, 0), [0, 1_000_000])
        self.assertEqual(expected_upload_limits(2, 0, None), [0, 0])

    def test_seed_rows_show_each_seeds_share(self):
        rows = seed_rows([seed("b", 75 * MIB), seed("a", 25 * MIB, limit=1_000_000)], 100 * MIB, 10)
        self.assertEqual([row["name"] for row in rows], ["a", "b"])
        self.assertEqual((rows[0]["share_of_payload"], rows[0]["mib_per_second"]), (0.25, 2.5))
        self.assertEqual(rows[0]["upload_limit_bytes_per_second"], 1_000_000)
        self.assertEqual(rows[0]["connections"], [{"peer": f"{SEED}:51413", "transport": "tcp", "incoming": False}])

    def test_a_clean_download_passes(self):
        seeds = [seed("a", 60 * MIB), seed("b", 40 * MIB)]
        addresses = {report["address"] for report in seeds}
        self.assertEqual(check_download(seeds, 2, 100 * MIB, SEED, addresses, addresses, 0), [])

    def test_each_download_failure_is_named(self):
        seeds = [seed("a", 50 * MIB, error="file error"), seed("b", 49 * MIB, peers=[f"{SEED}:51413", "172.18.0.9:6881"])]
        addresses = {report["address"] for report in seeds}
        problems = check_download(seeds, 3, 100 * MIB, SEED, addresses, addresses | {"172.18.0.99"}, 16384)
        self.assertEqual(problems, ["1 of 3 seeds did not report", "a: file error",
                                    f"b: had peers other than the downloader {SEED}: 172.18.0.9:6881",
                                    "The downloader had peers other than the seeds: 172.18.0.99",
                                    f"The seeds uploaded {99 * MIB} bytes between them, less than 99.9% of {100 * MIB}",
                                    "The downloader discarded 16384 bytes that failed their hash check"])

    def test_download_report_lists_every_seed(self):
        memory = {"vm_hwm_bytes": 64 * MIB, "rss_anon_max_bytes": 32 * MIB, "rss_file_max_bytes": 8 * MIB}
        metrics = {"settings": {"size_mib": 100},
                   "download": {"seconds": 10, "mib_per_second": 10, "verify_seconds": 1.5,
                                "after_first_piece": {"start_seconds": 2, "seconds": 8, "mib_per_second": None}},
                   "downloader": {"transfer_cpu": {"seconds_per_gib": 4.0, "percent_of_one_core": 40},
                                  "memory": memory, "disk_stats": {"hashes_from_buffers_share": None},
                                  "disk_write_budget_mib": None},
                   "seeds": seed_rows([seed("a", 100 * MIB, limit=1_000_000), seed("b", 0)], 100 * MIB, 10),
                   "connections": {"downloader": {"tcp": 2, "utp": 0}, "seeds": {"tcp": 2, "utp": 0}},
                   "session_stats_round_trip": round_trips([1, 2])}
        lines = download_report(metrics).splitlines()
        self.assertEqual(lines[2], "After the first piece at 2.00 s: - MiB/s over 8.00 s")
        self.assertIn("4.00 s per GiB", lines[3])
        self.assertIn("Hashes from buffers: -; write budget: not reported", lines)
        self.assertRegex(lines[7], r"^a +8\.0 +100\.0 +1\.000 +10\.00$")
        self.assertRegex(lines[8], r"^b +- +0\.0 +0\.000 +0\.00$")
        self.assertEqual(lines[9], "Connections by transport: downloader tcp 2, utp 0; seeds tcp 2, utp 0")


class ShimTest(unittest.TestCase):
    LIBRARY = Path("/build/swarm-shim.so")

    def test_the_shim_loads_only_when_a_setting_asks(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            idle = Shim(self.LIBRARY, root, data_directory=Path("/library/payload"))
            self.assertEqual((idle.env, idle.counters, idle.read()), ({}, None, None))
            syncs = Shim(self.LIBRARY, root, sync_on_close=True)
            self.assertEqual(syncs.env, {"LD_PRELOAD": str(self.LIBRARY), "SWARM_SHIM_COUNTERS": str(root / "shim.counters"),
                                         "SWARM_SHIM_SYNC_ON_CLOSE": "1"})
            shaped = Shim(self.LIBRARY, root, write_pace_mib_per_second=30, io_delay_ms=0.5,
                          data_directory=Path("/library/leech/data"))
            self.assertEqual({key: shaped.env[key] for key in shaped.env if key.startswith("SWARM_SHIM_")
                              and key != "SWARM_SHIM_COUNTERS"},
                             {"SWARM_SHIM_WRITE_PACE_BYTES_PER_SECOND": str(30 * MIB),
                              "SWARM_SHIM_IO_DELAY_NANOSECONDS": "500000",
                              "SWARM_SHIM_DIRECTORY": "/library/leech/data"})

    def test_the_daemon_must_map_the_shim_exactly_when_asked(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            maps = root / "maps"
            maps.write_text("7f00-7f01 r-xp 00000000 00:2a 12 /build/swarm-shim.so\n")
            self.assertTrue(Shim(self.LIBRARY, root, sync_on_close=True).check(1, maps))
            with self.assertRaisesRegex(RuntimeError, "has /build/swarm-shim.so"):
                Shim(self.LIBRARY, root).check(1, maps)
            maps.write_text("7f00-7f01 r-xp 00000000 00:2a 12 /usr/lib/libc.so.6\n")
            self.assertFalse(Shim(self.LIBRARY, root).check(1, maps))
            with self.assertRaisesRegex(RuntimeError, "lacks"):
                Shim(self.LIBRARY, root, io_delay_ms=1).check(1, maps)

    def test_counts_are_deltas_in_seconds(self):
        with tempfile.TemporaryDirectory() as directory:
            shim = Shim(self.LIBRARY, Path(directory), sync_on_close=True)
            shim.counters.write_bytes(SHIM_COUNTERS.pack(2, 500_000_000, 1, MIB, 250_000_000, 3, 500_000_000))
            before = shim.read()
            shim.counters.write_bytes(SHIM_COUNTERS.pack(12, 3_000_000_000, 5, 5 * MIB, 1_250_000_000, 13,
                                                  1_000_000_000))
            delta = shim_delta(before, shim.read())
            self.assertEqual(delta, {"syncs": 10, "sync_seconds": 2.5, "paced_writes": 4,
                                     "paced_bytes": 4 * MIB, "pace_wait_seconds": 1.0, "delayed_calls": 10,
                                     "delay_seconds": 0.5})
            self.assertIsNone(shim_delta(None, None))
            self.assertEqual(shim_report({"loaded": True, "transfer": delta}),
                             "Shim over the transfer: 10 fdatasync calls on close taking "
                             "2.50 s, 4 writes paced (4.0 MiB) waiting 1.00 s, 10 calls delayed 0.50 s")


class CgroupTest(unittest.TestCase):
    def write(self, root, files):
        for name, text in files.items():
            (root / name).write_text(text)

    def test_limits_match_what_was_asked_for(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.write(root, {"memory.max": "268435456\n", "memory.swap.max": "0\n", "cpu.max": "150000 100000\n",
                              "io.max": "259:0 rbps=31457280 wbps=max riops=max wiops=500\n"})
            held = cgroup_v2.limits(root)
            self.assertEqual(held["io.max"], {"259:0": {"rbps": 31457280, "wbps": "max", "riops": "max", "wiops": 500}})
            io = {"rbps": 30 * MIB, "riops": 0, "wbps": 0, "wiops": 500}
            self.assertEqual(cgroup_v2.limit_problems(held, 256 * MIB, 1.5, "259:0", io), [])
            self.assertEqual(cgroup_v2.limit_problems(held), [])
            self.assertEqual(cgroup_v2.limit_problems(held, 128 * MIB, 2, "259:1", {"rbps": 30 * MIB}),
                             ["memory.max is 268435456, not 134217728", "cpu.max is 150000 100000, not 200000 100000",
                              "io.max rbps for 259:1 is None, not 31457280"])
            (root / "memory.swap.max").write_text("max\n")
            self.assertEqual(cgroup_v2.limit_problems(cgroup_v2.limits(root), 256 * MIB),
                             ["memory.swap.max is max, not 0"])

    def test_a_missing_file_is_not_a_limit(self):
        with tempfile.TemporaryDirectory() as directory:
            held = cgroup_v2.limits(Path(directory))
            self.assertEqual(held, {"memory.max": None, "memory.swap.max": None, "cpu.max": None, "io.max": {}})
            self.assertEqual(len(cgroup_v2.limit_problems(held, MIB, 1)), 3)

    def test_counters_change_over_a_transfer(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.write(root, {"memory.peak": "1000\n", "memory.events": "low 0\nhigh 0\nmax 1\noom 0\noom_kill 0\n",
                              "memory.stat": "anon 10\nfile 20\nfile_dirty 3\nsock 0\n",
                              "cpu.stat": "usage_usec 100\nuser_usec 60\nsystem_usec 40\nnr_periods 10\n"
                                          "nr_throttled 1\nthrottled_usec 5\n",
                              "io.stat": "259:0 rbytes=0 wbytes=0 rios=0 wios=0 dbytes=0 dios=0\n"})
            before = cgroup_v2.counters(root)
            self.write(root, {"memory.peak": "4000\n", "memory.events": "low 0\nhigh 0\nmax 7\noom 0\noom_kill 0\n",
                              "memory.stat": "anon 11\nfile 2000\nfile_dirty 0\nsock 0\n",
                              "cpu.stat": "usage_usec 2100\nuser_usec 1060\nsystem_usec 1040\nnr_periods 30\n"
                                          "nr_throttled 11\nthrottled_usec 905\n",
                              "io.stat": "259:0 rbytes=20971520 wbytes=1048576 rios=200 wios=8 dbytes=0 dios=0\n"
                                         "8:0 rbytes=1 wbytes=0 rios=1 wios=0 dbytes=0 dios=0\n"})
            change = cgroup_v2.delta(before, cgroup_v2.counters(root), 2, "259:0")
            self.assertEqual(change["cpu"]["usage_usec"], 2000)
            self.assertEqual(change["cpu_throttled_share"], 0.5)
            self.assertEqual(change["memory_events"]["max"], 6)
            self.assertEqual(change["memory_peak_bytes"], 4000)
            self.assertEqual(change["memory_stat"], {"anon": 11, "file": 2000, "file_dirty": 0})
            self.assertEqual(change["io"], {"device": "259:0", "rbytes": 20 * MIB, "wbytes": MIB, "rios": 200,
                                            "wios": 8, "read_mib_per_second": 10, "write_mib_per_second": 0.5,
                                            "read_iops": 100, "write_iops": 4})
            self.assertIsNone(cgroup_v2.delta(before, before, 1)["io"])


class SetupTest(unittest.TestCase):
    def test_a_payload_of_many_files_splits_it_evenly(self):
        self.assertEqual(payload_layout(MIB, 1), [("payload.bin", MIB)])
        layout = payload_layout(10, 4)
        self.assertEqual(layout, [("payload/file-0.bin", 3), ("payload/file-1.bin", 3), ("payload/file-2.bin", 2),
                                  ("payload/file-3.bin", 2)])
        self.assertEqual(payload_layout(MIB, 1000)[-1][0], "payload/file-999.bin")

    def test_the_payload_bytes_do_not_depend_on_the_number_of_files(self):
        with tempfile.TemporaryDirectory() as directory:
            one, many = Path(directory) / "one", Path(directory) / "many"
            one.mkdir()
            many.mkdir()
            [single] = generate_payload(one, 3)
            files = generate_payload(many, 3, 7)
            self.assertEqual([path.relative_to(many).as_posix() for path in files],
                             [name for name, _ in payload_layout(3 * MIB, 7)])
            self.assertEqual(b"".join(path.read_bytes() for path in files), single.read_bytes())

    def test_generated_payload_mtime_precedes_torrent_add(self):
        with tempfile.TemporaryDirectory() as directory:
            before = time.time()
            files = generate_payload(Path(directory), 1, 2)
            for path in files:
                self.assertLess(path.stat().st_mtime, before - 1)

    def test_setup_writes_the_payload_and_the_torrent(self):
        previous = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
        self.addCleanup(signal.signal, signal.SIGTERM, previous[0])
        self.addCleanup(signal.signal, signal.SIGINT, previous[1])
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            create = root / "create"
            # Stands in for retransmission-create: writes the --outfile it is given.
            create.write_text("#!/bin/sh\nwhile [ $# -gt 1 ]; do [ \"$1\" = --outfile ] && echo torrent > \"$2\"; shift; done\n")
            create.chmod(0o755)
            results = root / "results"
            results.mkdir()
            args = argparse.Namespace(library=root / "library" / "swarm-1", direction="upload", leechers=1,
                                      storage="bind", size_mib=2, files=1, piece_size_kib=16, timeout=10,
                                      create=create)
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
            # The download direction writes the seeds' copy instead, and leaves the library to the daemon.
            args.direction, args.library, args.seed_payload = "download", root / "library" / "swarm-2", root / "seeds"
            args.seed_payload.mkdir()
            setup(args, results)
            self.assertEqual(json.loads((results / "setup.json").read_text())["content_root"], str(root / "seeds"))
            self.assertEqual((root / "seeds" / "payload.bin").stat().st_size, 2 * MIB)
            self.assertEqual(os.listdir(args.library), [])
            # retransmission-create gets the directory of files.
            create.write_text(f"#!/bin/sh\necho \"$@\" > {root}/arguments\n" + create.read_text().partition("\n")[2])
            args.library, args.seed_payload, args.files = root / "library" / "swarm-3", root / "more-seeds", 3
            args.seed_payload.mkdir()
            setup(args, results)
            self.assertEqual(json.loads((results / "setup.json").read_text())["files"],
                             ["payload/file-0.bin", "payload/file-1.bin", "payload/file-2.bin"])
            self.assertTrue((root / "arguments").read_text().strip().endswith(f"{root}/more-seeds/payload"))


class DaemonLeecherTest(unittest.TestCase):
    def test_the_daemon_runs_without_preallocation_and_has_until_the_deadline_to_answer(self):
        state = {"total_size": MIB, "downloaded_ever": MIB, "corrupt_ever": 0, "left_until_done": 0,
                 "piece_size": 256 * 1024, "rate_download": 0, "error": 0, "error_string": "", "peers": []}
        rpc = mock.Mock()
        rpc.call.return_value = {"torrents": [state]}
        with tempfile.TemporaryDirectory() as temp:
            results = Path(temp)
            (results / "peers").mkdir()
            (results / "seed.json").write_text(json.dumps({"address": SEED, "port": 51413, "timeout_seconds": 100}))
            args = argparse.Namespace(results=results, download_dir=results, transport="tcp", daemon=None,
                                      encryption="preferred", route_helper=None)
            with mock.patch.object(swarm_leecher, "start_daemon",
                                   return_value=(mock.Mock(), rpc, results)) as start, \
                    mock.patch.object(swarm_leecher, "process_cpu", return_value={"user": 0}), \
                    mock.patch.object(swarm_leecher, "add_torrent", return_value=1), ExitStack() as stack:
                swarm_leecher.download(args, "a", stack)
        self.assertEqual(start.call_args.kwargs.get("preallocation"), 0)
        poll = next(call for call in rpc.call.call_args_list if call.args == ("torrent_get",))
        self.assertGreater(poll.kwargs.get("timeout", 0), 90)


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
            "'DOWNLOAD_TMPFS_MIB', 'DIRECTION', 'SEEDS', 'SEED_UPLOAD_MBIT', 'FAST_SEED_UPLOAD_MBIT', 'FILES', "
            "'IO_DEVICE_NUMBER', 'DAEMON_MEMORY_MIB', 'DAEMON_CPUS', 'READ_MIB_PER_SECOND', 'READ_IOPS', "
            "'SYNC_ON_CLOSE', 'WRITE_MIB_PER_SECOND', 'WRITE_IOPS', 'SEQUENTIAL', "
            "'WRITE_PACE_MIB_PER_SECOND', 'IO_DELAY_MS', 'PEER_TRANSPORT', 'LEECHER_DOWNLOAD_MBIT', 'LEECH_CLIENT', 'RTT_MS')\n"
            "limits = [open(path).read() for path in sys.argv if path.endswith('compose.limits.yaml')]\n"
            "with open(os.environ['STUB_CALLS'], 'a') as log:\n"
            "    log.write(json.dumps({'command': sys.argv[1:], 'limits': limits,\n"
            "                          **{key: os.environ.get(key) for key in keys}}) + '\\n')\n"
            # As the setup service does, with bind storage.
            "if 'up' in sys.argv and os.environ['WORK_STORAGE'] == 'bind':\n"
            "    os.mkdir(os.path.join(os.environ['WORK_DIRECTORY'], os.environ['RUN_ID']))\n"
            "sys.exit(int(os.environ.get('STUB_UP_STATUS', '0')) if 'up' in sys.argv else 0)\n")
        # A library on the third partition of a disk whose device number is 259:0.
        (root / "findmnt").write_text("#!/bin/sh\nif [ -n \"$STUB_NO_DEVICE\" ]; then echo tmpfs; else echo /dev/fake0p3; fi\n")
        (root / "lsblk").write_text(
            "#!/usr/bin/env python3\nimport sys\n"
            "column, device = sys.argv[sys.argv.index('--output') + 1], sys.argv[-1]\n"
            "rows = {'/dev/fake0p3': {'TYPE': 'part', 'PKNAME': 'fake0', 'MAJ:MIN': '259:3'},\n"
            "        '/dev/fake0': {'TYPE': 'disk', 'PKNAME': '', 'MAJ:MIN': '259:0'}}\n"
            "if device not in rows:\n"
            "    sys.exit(32)\n"
            "print(' ' + rows[device][column])\n")
        for stub in (git, docker, root / "findmnt", root / "lsblk"):
            stub.chmod(0o755)
        self.env = dict(os.environ, PATH=f"{root}{os.pathsep}{os.environ['PATH']}", STUB_CALLS=str(self.calls),
                        WORK_DIRECTORY=str(root / "work"))
        for key in ("BLOCK_PROFILING", "DISK_IO_WORKERS", "PEER_ENCRYPTION", "WORK_STORAGE", "LEECHERS",
                    "SEED_CLIENT", "EVICT_CACHE", "SEED_VERIFY_MODE", "SIZE_MIB", "DIRECTION", "SEEDS",
                    "SEED_UPLOAD_MBIT", "FAST_SEED_UPLOAD_MBIT", "FILES", "DAEMON_MEMORY_MIB", "DAEMON_CPUS",
                    "READ_MIB_PER_SECOND", "READ_IOPS", "SYNC_ON_CLOSE", "WRITE_MIB_PER_SECOND",
                    "WRITE_IOPS", "SEQUENTIAL", "WRITE_PACE_MIB_PER_SECOND", "IO_DELAY_MS", "PEER_TRANSPORT",
                    "LEECHER_DOWNLOAD_MBIT", "LEECH_CLIENT", "RTT_MS"):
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
        swarm = ["compose", "-f", "tools/profiling/swarm/compose.swarm.yaml"]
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
        self.assertEqual((run["SYNC_ON_CLOSE"], run["PEER_TRANSPORT"]), ("0", "tcp"))

    def test_flags_and_environment_reach_compose(self):
        result, calls = self.run_script("--block-profiling", "OFF", "--disk-io-workers", "4", "--encryption", "allowed",
                                        "--storage", "bind", LEECHERS="16", SEED_CLIENT="libtorrent", EVICT_CACHE="1",
                                        SEED_VERIFY_MODE="full", SIZE_MIB="64", BLOCK_PROFILING="ON", FILES="100",
                                        SEQUENTIAL="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        up = next(call for call in calls if "up" in call["command"])
        self.assertEqual(up["command"][:7], ["compose", "-f", "tools/profiling/swarm/compose.swarm.yaml",
                                             "-f", "tools/profiling/swarm/compose.swarm.bind.yaml", "--profile", "baseline"])
        self.assertIn("leecher=16", up["command"])
        self.assertEqual((up["BLOCK_PROFILING"], up["DISK_IO_WORKERS"], up["PEER_ENCRYPTION"]), ("OFF", "4", "allowed"))
        self.assertEqual((up["WORK_STORAGE"], up["EVICT_CACHE"], up["DOWNLOAD_TMPFS_MIB"]), ("bind", "1", "128"))
        self.assertEqual((up["SEED_VERIFY_MODE"], up["FILES"], up["SEQUENTIAL"]), ("full", "100", "1"))

    def test_limits_go_to_the_daemons_container_alone(self):
        result, calls = self.run_script("--storage", "bind", DAEMON_MEMORY_MIB="256", DAEMON_CPUS="1.5",
                                        READ_MIB_PER_SECOND="30", READ_IOPS="500", EVICT_CACHE="1",
                                        SEED_VERIFY_MODE="full")
        self.assertEqual(result.returncode, 0, result.stderr)
        up = calls[2]
        self.assertIn("up", up["command"])
        self.assertEqual(up["command"][5], "-f")
        self.assertTrue(up["command"][6].endswith("/compose.limits.yaml"))
        self.assertEqual(up["IO_DEVICE_NUMBER"], "259:0")
        self.assertEqual((up["DAEMON_MEMORY_MIB"], up["DAEMON_CPUS"], up["READ_MIB_PER_SECOND"], up["READ_IOPS"]),
                         ("256", "1.5", "30", "500"))
        self.assertEqual(up["limits"], ["""# The daemon's limits for this run, from run-swarm.sh.
services:
  benchmark:
    mem_limit: 268435456
    memswap_limit: 268435456
    cpus: 1.5
    blkio_config:
      device_read_bps:
        - path: /dev/fake0
          rate: 31457280
      device_read_iops:
        - path: /dev/fake0
          rate: 500
"""])

    def test_write_caps_come_with_syncs_on_close(self):
        result, calls = self.run_script("--storage", "bind", DIRECTION="download", SYNC_ON_CLOSE="1",
                                        WRITE_MIB_PER_SECOND="20", WRITE_IOPS="300", FILES="65")
        self.assertEqual(result.returncode, 0, result.stderr)
        up = calls[2]
        self.assertEqual((up["WRITE_MIB_PER_SECOND"], up["WRITE_IOPS"]), ("20", "300"))
        self.assertTrue(up["limits"][0].endswith("""    blkio_config:
      device_write_bps:
        - path: /dev/fake0
          rate: 20971520
      device_write_iops:
        - path: /dev/fake0
          rate: 300
"""))

    def test_no_limits_no_override(self):
        result, calls = self.run_script("--storage", "bind")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(all(call["limits"] == [] for call in calls))
        self.assertEqual(calls[-1]["IO_DEVICE_NUMBER"], "259:0")
        result, calls = self.run_script()
        self.assertEqual(calls[-1]["IO_DEVICE_NUMBER"], "none")

    def test_the_download_direction_scales_the_seeds(self):
        result, calls = self.run_script(DIRECTION="download", SEEDS="5", SEED_UPLOAD_MBIT="8",
                                        FAST_SEED_UPLOAD_MBIT="0")
        self.assertEqual(result.returncode, 0, result.stderr)
        up = next(call for call in calls if "up" in call["command"])
        self.assertEqual(up["command"], ["compose", "-f", "tools/profiling/swarm/compose.swarm.yaml", "--profile", "download",
                                         "up", "--scale", "leecher=0", "--scale", "seed=4", "--scale", "fast-seed=1",
                                         "--exit-code-from", "benchmark"])
        self.assertEqual((up["DIRECTION"], up["SEEDS"], up["SEED_UPLOAD_MBIT"], up["FAST_SEED_UPLOAD_MBIT"]),
                         ("download", "5", "8", "0"))
        result, calls = self.run_script(DIRECTION="download")
        up = next(call for call in calls if "up" in call["command"])
        self.assertIn("seed=4", up["command"])
        self.assertIn("fast-seed=0", up["command"])

    def test_the_peer_transport_reaches_compose_in_either_direction(self):
        for direction in ("upload", "download"):
            with self.subTest(direction=direction):
                result, calls = self.run_script(DIRECTION=direction, PEER_TRANSPORT="utp")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls[2]["PEER_TRANSPORT"], "utp")
                self.assertIn("PEER_TRANSPORT=utp", result.stdout)

    def test_the_leecher_download_cap_reaches_compose(self):
        result, calls = self.run_script(LEECHER_DOWNLOAD_MBIT="60")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[2]["LEECHER_DOWNLOAD_MBIT"], "60")
        self.assertIn("LEECHER_DOWNLOAD_MBIT=60", result.stdout)
        self.assertEqual(self.run_script(LEECHER_DOWNLOAD_MBIT="17179")[0].returncode, 0)

    def test_only_our_daemon_over_utp_gets_the_route_override(self):
        route = "tools/profiling/swarm/compose.swarm.route.yaml"
        for settings, wanted in (({"PEER_TRANSPORT": "utp"}, True), ({"PEER_TRANSPORT": "both"}, True),
                                 ({"PEER_TRANSPORT": "both", "DIRECTION": "download"}, True),
                                 ({}, False), ({"DIRECTION": "download"}, False),
                                 ({"PEER_TRANSPORT": "utp", "SEED_CLIENT": "libtorrent"}, False)):
            with self.subTest(**settings):
                result, calls = self.run_script(**settings)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(all((route in call["command"]) == wanted for call in calls[1:]))

    def test_daemon_leechers_take_the_place_of_libtorrent_ones(self):
        for arguments, env in ((["--leech-client", "retransmission"], {}), ([], {"LEECH_CLIENT": "retransmission"})):
            with self.subTest(arguments=arguments, env=env):
                result, calls = self.run_script(*arguments, **env)
                self.assertEqual(result.returncode, 0, result.stderr)
                up = calls[2]["command"]
                self.assertIn("daemon-leech", up)
                self.assertEqual(up[up.index("up"):],
                                 ["up", "--scale", "leecher=0", "--scale", "daemon-leecher=4", "--exit-code-from",
                                  "benchmark"])
        # Our daemon needs the route for µTP, also against the baseline seed.
        result, calls = self.run_script(LEECH_CLIENT="retransmission", SEED_CLIENT="libtorrent", PEER_TRANSPORT="utp")
        self.assertIn("tools/profiling/swarm/compose.swarm.route.yaml", calls[2]["command"])

    def test_a_daemon_leechers_report_passes_the_checks(self):
        times = {event: (1000 + at, at) for event, at in
                 (("added", 0.1), ("connected", 0.2), ("first_byte", 2), ("finished", 12))}
        state = {"total_size": 100 * MIB, "downloaded_ever": 100 * MIB, "corrupt_ever": 0, "left_until_done": 0,
                 "piece_size": 256 * 1024}
        seen = {(f"{SEED}:51413", "utp", False)}
        report = leech_report("a", {"address": SEED, "port": 51413}, times, state, "finished", None, {},
                              [{"time": 1002, "payload_bytes": 0}], seen, {"plaintext"})
        self.assertEqual(check_run([report], 1, 100 * MIB, SEED, 100 * MIB, 0), [])
        self.assertEqual(aggregate([report], 1000)["swarm"]["mib_per_second"], 100 / 12)
        self.assertEqual(report["mib_per_second"], 10)
        # The daemon has no counter for either.
        self.assertEqual((report["total_bytes"], report["redundant_bytes"]), (None, None))
        bad = leech_report("a", {"address": SEED, "port": 51413}, times, dict(state, corrupt_ever=300 * 1024),
                           "finished", None, {}, [], seen, set())
        self.assertEqual((bad["hash_failures"], bad["failed_bytes"]), (2, 300 * 1024))

    def test_the_round_trip_delay_reaches_compose_with_its_capability(self):
        for arguments, env in ((["--rtt-ms", "25"], {}), ([], {"RTT_MS": "25"})):
            with self.subTest(arguments=arguments, env=env):
                result, calls = self.run_script(*arguments, **env)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls[2]["RTT_MS"], "25")
                self.assertIn("RTT_MS=25", result.stdout)
                self.assertIn("tools/profiling/swarm/compose.swarm.route.yaml", calls[2]["command"])

    def test_the_delay_goes_on_the_one_interface(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            routes = root / "route"
            routes.write_text("Iface\tDestination\neth0\t000012AC\n")
            tc = root / "tc"
            tc.write_text(f"#!/bin/sh\necho \"$@\" > {root / 'arguments'}\n")
            tc.chmod(0o755)
            add_delay(tc, 25, routes)
            self.assertEqual((root / "arguments").read_text(),
                             "qdisc add dev eth0 root netem delay 25ms limit 100000\n")
            tc.write_text("#!/bin/sh\necho refused >&2\nexit 1\n")
            with self.assertRaisesRegex(RuntimeError, "could not add the delay to eth0: refused"):
                add_delay(tc, 25, routes)

    def test_the_pace_and_the_delay_reach_compose(self):
        result, calls = self.run_script(DIRECTION="download", WRITE_PACE_MIB_PER_SECOND="30", IO_DELAY_MS="0.5")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((calls[2]["WRITE_PACE_MIB_PER_SECOND"], calls[2]["IO_DELAY_MS"]), ("30", "0.5"))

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
                                        ([], {"LEECH_CLIENT": "qbittorrent"}, "libtorrent or retransmission"),
                                        ([], {"LEECH_CLIENT": "retransmission", "SEQUENTIAL": "1"},
                                         "apply to libtorrent leechers"),
                                        ([], {"LEECH_CLIENT": "retransmission", "LEECHER_DOWNLOAD_MBIT": "60"},
                                         "apply to libtorrent leechers"),
                                        ([], {"DIRECTION": "download", "LEECH_CLIENT": "retransmission"},
                                         "LEECH_CLIENT does not apply"),
                                        (["--leech-client", "retransmission"], {"DIRECTION": "download"},
                                         "LEECH_CLIENT does not apply"),
                                        ([], {"EVICT_CACHE": "1", "SEED_VERIFY_MODE": "full"}, "needs bind storage"),
                                        (["--storage", "bind"], {"EVICT_CACHE": "1"}, "needs full verify mode"),
                                        ([], {"SEED_VERIFY_MODE": "slow"}, "fast or full"),
                                        ([], {"EVICT_CACHE": "yes"}, "0 or 1"),
                                        ([], {"SIZE_MIB": "0"}, "positive"),
                                        ([], {"FILES": "0"}, "between 1 and 10000"),
                                        ([], {"FILES": "10001"}, "between 1 and 10000"),
                                        (["--storage", "container-layer"], {}, "tmpfs or bind"),
                                        (["--disk-io-workers", "65"], {}, "between 0 and 64"),
                                        (["--leechers", "4"], {}, "Unknown option"),
                                        ([], {"DIRECTION": "sideways"}, "upload or download"),
                                        ([], {"DIRECTION": "download", "LEECHERS": "4"}, "LEECHERS does not apply"),
                                        ([], {"DIRECTION": "download", "EVICT_CACHE": "0"}, "EVICT_CACHE does not apply"),
                                        ([], {"SEEDS": "2"}, "SEEDS does not apply to the upload"),
                                        ([], {"DIRECTION": "download", "SEEDS": "51"}, "between 1 and 50"),
                                        ([], {"DIRECTION": "download", "SEED_UPLOAD_MBIT": "0"}, "positive number"),
                                        ([], {"DIRECTION": "download", "SEED_UPLOAD_MBIT": "1e3"}, "positive number"),
                                        ([], {"DIRECTION": "download", "FAST_SEED_UPLOAD_MBIT": "-1"}, "or 0 for none"),
                                        ([], {"DAEMON_MEMORY_MIB": "0"}, "positive whole number"),
                                        ([], {"READ_IOPS": "1.5"}, "positive whole number"),
                                        ([], {"DAEMON_CPUS": "0"}, "DAEMON_CPUS must be a positive number"),
                                        ([], {"READ_MIB_PER_SECOND": "30"}, "needs bind storage"),
                                        ([], {"SEED_CLIENT": "libtorrent", "DAEMON_CPUS": "2"}, "not to the baseline"),
                                        ([], {"DIRECTION": "download", "DAEMON_MEMORY_MIB": "256"},
                                         "needs bind storage to download"),
                                        (["--storage", "bind"], {"READ_MIB_PER_SECOND": "30"},
                                         "needs EVICT_CACHE=1 to upload"),
                                        (["--storage", "bind"], {"DIRECTION": "download", "READ_IOPS": "100"},
                                         "needs DAEMON_MEMORY_MIB to download"),
                                        (["--storage", "bind"], {"DIRECTION": "download", "SYNC_ON_CLOSE": "1",
                                                                 "WRITE_IOPS": "100", "FILES": "64"},
                                         "needs FILES above 64"),
                                        (["--storage", "bind"], {"READ_IOPS": "100", "STUB_NO_DEVICE": "1"},
                                         "on a block device"),
                                        ([], {"SYNC_ON_CLOSE": "1"}, "SYNC_ON_CLOSE does not apply to the upload"),
                                        ([], {"DIRECTION": "download", "SYNC_ON_CLOSE": "2"}, "0 or 1"),
                                        ([], {"SEQUENTIAL": "yes"}, "0 or 1"),
                                        ([], {"PEER_TRANSPORT": "quic"}, "tcp, utp, or both"),
                                        ([], {"LEECHER_DOWNLOAD_MBIT": "0"}, "positive number"),
                                        ([], {"LEECHER_DOWNLOAD_MBIT": "17180"}, "17179 Mbit/s"),
                                        ([], {"LEECHER_DOWNLOAD_MBIT": "0.000001"}, "from 1 to 2147483647 bytes"),
                                        ([], {"DIRECTION": "download", "SEED_UPLOAD_MBIT": "20000"}, "17179 Mbit/s"),
                                        ([], {"DIRECTION": "download", "FAST_SEED_UPLOAD_MBIT": "20000"},
                                         "17179 Mbit/s"),
                                        ([], {"DIRECTION": "download", "LEECHER_DOWNLOAD_MBIT": "60"},
                                         "LEECHER_DOWNLOAD_MBIT does not apply"),
                                        ([], {"WRITE_PACE_MIB_PER_SECOND": "30"}, "does not apply to the upload"),
                                        ([], {"DIRECTION": "download", "WRITE_PACE_MIB_PER_SECOND": "0"},
                                         "positive number"),
                                        ([], {"IO_DELAY_MS": "-1"}, "positive number"),
                                        ([], {"RTT_MS": "0"}, "positive number"),
                                        ([], {"RTT_MS": "25", "SEED_CLIENT": "libtorrent"}, "not to the baseline"),
                                        ([], {"IO_DELAY_MS": "1", "SEED_CLIENT": "libtorrent"}, "not to the baseline"),
                                        ([], {"DIRECTION": "download", "SEQUENTIAL": "1"}, "SEQUENTIAL does not apply"),
                                        (["--storage", "bind"], {"DIRECTION": "download", "WRITE_MIB_PER_SECOND": "20"},
                                         "needs SYNC_ON_CLOSE=1"),
                                        ([], {"DIRECTION": "download", "SYNC_ON_CLOSE": "1", "WRITE_IOPS": "100",
                                              "FILES": "65"}, "needs bind storage")):
            with self.subTest(arguments=arguments, env=env):
                result, calls = self.run_script(*arguments, **env)
                self.assertEqual(result.returncode, 1)
                self.assertIn(message, result.stderr)
                self.assertEqual(calls, [])


if __name__ == "__main__":
    unittest.main()
