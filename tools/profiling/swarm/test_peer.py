"""Check the swarm rig's libtorrent peer.

Usage (from this directory)
---------------------------
    python3 -m unittest -v

tools/profiling/test_swarm.py runs these too. Every test skips when the
libtorrent Python bindings cannot be imported. The end-to-end tests run the
seed role and the leech role as two processes on loopback with a small
torrent, over TCP and over µTP, and play the orchestrator's part in the
rendezvous.
"""

import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import unittest

try:
    import libtorrent as lt
    import peer
except ImportError:
    lt = peer = None

PEER = Path(__file__).with_name("peer.py")


@unittest.skipIf(peer is None, "libtorrent's Python bindings are not installed")
class PeerTest(unittest.TestCase):
    def test_settings_find_no_peers(self):
        settings = peer.session_settings("127.0.0.1:0", "preferred")
        for key in ("enable_dht", "enable_lsd", "enable_upnp", "enable_natpmp"):
            self.assertIs(settings[key], False, key)

    def test_each_transport_is_on_in_both_directions_or_off(self):
        for transport, tcp, utp in (("tcp", True, False), ("utp", False, True), ("both", True, True)):
            with self.subTest(transport=transport):
                settings = peer.session_settings("", "preferred", transport)
                self.assertEqual((settings["enable_incoming_tcp"], settings["enable_outgoing_tcp"]), (tcp, tcp))
                self.assertEqual((settings["enable_incoming_utp"], settings["enable_outgoing_utp"]), (utp, utp))
        self.assertIs(peer.session_settings("", "preferred")["enable_outgoing_utp"], False)

    def test_encryption_modes_match_transmissions(self):
        required = peer.session_settings("", "required")
        self.assertEqual(required["out_enc_policy"], int(lt.enc_policy.forced))
        self.assertEqual(required["in_enc_policy"], int(lt.enc_policy.forced))
        self.assertEqual(required["allowed_enc_level"], int(lt.enc_level.rc4))
        allowed = peer.session_settings("", "allowed")
        self.assertEqual(allowed["out_enc_policy"], int(lt.enc_policy.disabled))
        self.assertEqual(allowed["in_enc_policy"], int(lt.enc_policy.enabled))
        self.assertFalse(allowed["prefer_rc4"])
        self.assertTrue(peer.session_settings("", "preferred")["prefer_rc4"])

    def test_piece_order_displacement_is_zero_in_index_order(self):
        self.assertEqual(peer.piece_order_displacement([0, 1, 2, 3]), 0)
        self.assertEqual(peer.piece_order_displacement([3, 2, 1, 0]), 0.5)
        self.assertIsNone(peer.piece_order_displacement([]))

    def test_rate_limits_are_bytes_per_second(self):
        self.assertEqual(peer.rate_limit(8), 1_000_000)
        self.assertEqual(peer.rate_limit(0.5), 62_500)
        self.assertEqual(peer.rate_limit(0), 0)

    def test_a_cap_reports_what_libtorrent_holds(self):
        session = peer.new_session("127.0.0.1:0", "preferred")
        self.assertEqual(peer.limit_rate(session, "download_rate_limit", 7_500_000), 7_500_000)
        self.assertEqual(peer.limit_rate(session, "upload_rate_limit", 0), 0)
        # One past the largest int leaves no cap at all.
        self.assertEqual(peer.limit_rate(session, "download_rate_limit", 2**31), 0)

    def test_durations_use_the_monotonic_clock(self):
        events = {"added": (1000.0, 5.0), "connected": (999.0, 5.5), "first_byte": (1010.0, 15.5),
                  "finished": (1020.0, 25.5)}
        self.assertEqual(peer.durations(events), {"added_to_connected": 0.5, "connected_to_first_byte": 10.0,
                                                  "first_byte_to_finished": 10.0, "connected_to_finished": 20.0})
        self.assertIsNone(peer.durations({"added": (1, 1)})["first_byte_to_finished"])

    def test_report_rate_spans_first_byte_to_finish(self):
        counters = {"payload_bytes": 20 * peer.MIB, "done_bytes": 20 * peer.MIB}
        events = {"added": (100.0, 0.0), "first_byte": (101.0, 1.0), "finished": (111.0, 11.0)}
        report = peer.leech_report("a", {"address": "192.0.2.1", "port": 51413}, events, counters, 0,
                                   {"192.0.2.1:51413"}, {"rc4"}, [], "finished", None, {}, True, [1, 0],
                                   {("192.0.2.1:51413", "utp", False)}, 7_500_000)
        self.assertEqual(report["mib_per_second"], 2)
        self.assertEqual(report["seed"], "192.0.2.1:51413")
        self.assertEqual(report["times"]["finished"], 111.0)
        self.assertEqual((report["sequential"], report["piece_order_displacement"]), (True, 0.5))
        self.assertEqual(report["connections"], [{"peer": "192.0.2.1:51413", "transport": "utp", "incoming": False}])
        self.assertEqual(report["download_limit_bytes_per_second"], 7_500_000)
        events.pop("finished")
        self.assertIsNone(peer.leech_report("a", {"address": "192.0.2.1", "port": 1}, events, counters, 0, set(), set(),
                                            [], "timeout", None, {})["mib_per_second"])

    def test_write_json_replaces_whole_files(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "seed.json"
            peer.write_json(path, {"port": 1})
            peer.write_json(path, {"port": 2})
            self.assertEqual(json.loads(path.read_text()), {"port": 2})
            self.assertEqual(os.listdir(directory), ["seed.json"])

    def test_waiting_ends_when_the_run_is_done(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "done").touch()
            self.assertIsNone(peer.wait_for_json(root / "seed.json", root))
            (root / "done").unlink()
            peer.write_json(root / "seed.json", {"port": 3})
            self.assertEqual(peer.wait_for_json(root / "seed.json", root), {"port": 3})


@unittest.skipIf(peer is None, "libtorrent's Python bindings are not installed")
class LoopbackTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.fresh("first")

    def fresh(self, name):
        """A directory of its own for one run of the peers."""
        self.root = Path(self.temp.name) / name
        self.results = self.root / "results"
        self.results.mkdir(parents=True)

    def start(self, *args):
        process = subprocess.Popen([sys.executable, str(PEER), "--results", str(self.results), *args],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.addCleanup(process.stdout.close)
        self.addCleanup(process.wait)
        self.addCleanup(lambda: process.poll() is None and process.kill())
        return process

    def wait_for(self, path, processes, timeout=60):
        deadline = time.monotonic() + timeout
        while not path.exists():
            for process in processes:
                if process.poll() is not None:
                    self.fail(f"peer exited ({process.returncode}): {process.stdout.read()}")
            if time.monotonic() > deadline:
                self.fail(f"no {path.name} after {timeout}s")
            time.sleep(0.1)
        return json.loads(path.read_text())

    def test_leech_ends_quietly_when_the_run_ends_before_the_starting_line(self):
        leech = self.start("--role", "leech", "--download-dir", str(self.root), "--listen", "127.0.0.1:0")
        (self.results / "done").touch()
        self.assertEqual(leech.wait(timeout=15), 0)
        self.assertFalse((self.results / "peers").exists())

    def make_payload(self, size):
        library = self.root / "library"
        library.mkdir()
        payload = library / "payload.bin"
        payload.write_bytes(os.urandom(size))
        files = lt.file_storage()
        lt.add_files(files, str(payload))
        torrent = lt.create_torrent(files, 32 * 1024)
        lt.set_piece_hashes(torrent, str(library))
        (self.results / "payload.torrent").write_bytes(lt.bencode(torrent.generate()))
        return library, payload

    @staticmethod
    def free_port():
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            return probe.getsockname()[1]

    def test_a_connecting_seed_serves_the_downloader_at_its_upload_limit(self):
        for transport in ("tcp", "utp"):
            with self.subTest(transport=transport):
                self.fresh(f"capped-{transport}")
                self.serve_at_the_upload_limit(transport)

    def serve_at_the_upload_limit(self, transport):
        # Loopback counts as a private network, which libtorrent's default peer classes exempt from limits.
        library, payload = self.make_payload(4 * peer.MIB)
        payload.chmod(0o444)
        library.chmod(0o555)
        self.addCleanup(library.chmod, 0o755)
        seed = self.start("--role", "seed", "--address", "127.0.0.1", "--port", str(self.free_port()),
                          "--payload-dir", str(library), "--name", "capped", "--connect", "--upload-mbit", "8",
                          "--transport", transport)
        ready = self.wait_for(self.results / "seeds/capped.json", [seed])
        self.assertEqual(ready["upload_limit_bytes_per_second"], 1_000_000)
        downloads = self.root / "downloads"
        downloads.mkdir()
        session = peer.new_session("127.0.0.1:0", "preferred", transport)
        params = lt.add_torrent_params()
        params.ti = lt.torrent_info(str(self.results / "payload.torrent"))
        params.save_path = str(downloads)
        handle = session.add_torrent(params)
        started = time.monotonic()
        peer.write_json(self.results / "downloader.json", {"address": "127.0.0.1", "port": session.listen_port(),
                                                           "time": time.time(), "timeout_seconds": 60})
        while not handle.status(0).is_finished:
            self.assertLess(time.monotonic() - started, 30)
            self.assertIsNone(seed.poll())
            session.pop_alerts()
            time.sleep(0.1)
        elapsed = time.monotonic() - started
        # 4 MiB at 1 MB/s; on loopback the seed sends it in about a second without the limit.
        self.assertGreater(elapsed, 3.5)
        self.assertEqual((downloads / "payload.bin").read_bytes(), payload.read_bytes())
        (self.results / "done").touch()
        self.assertEqual(seed.wait(timeout=15), 0)
        stats = json.loads((self.results / "seeds/capped.json").read_text())
        self.assertTrue(stats["final"])
        self.assertIsNone(stats["error"])
        self.assertGreaterEqual(stats["uploaded_payload_bytes"], 4 * peer.MIB)
        self.assertEqual({address.rpartition(":")[0] for address in stats["peers"]}, {"127.0.0.1"})
        # The seed opened the connection.
        self.assertEqual({(row["transport"], row["incoming"]) for row in stats["connections"]}, {(transport, False)})

    def test_leech_downloads_every_byte_from_the_seed_at_its_download_limit(self):
        for transport in ("tcp", "utp"):
            with self.subTest(transport=transport):
                self.fresh(f"leech-{transport}")
                self.download_every_byte(transport)

    def download_every_byte(self, transport):
        library, payload = self.make_payload(2 * peer.MIB)
        port = self.free_port()
        downloads = self.root / "downloads"
        downloads.mkdir()
        seed = self.start("--role", "seed", "--address", "127.0.0.1", "--port", str(port), "--payload-dir", str(library),
                          "--name", "seed", "--transport", transport)
        # 2 MiB at 2 MB/s; on loopback the seed sends it in a fraction of that without the limit. That also outlasts
        # several of the seed's looks at its connections, 0.1 s apart.
        leech = self.start("--role", "leech", "--download-dir", str(downloads), "--listen", "127.0.0.1:0",
                           "--name", "loopback", "--sequential", "1", "--transport", transport, "--download-mbit", "16")
        seed_report = self.results / "seeds/seed.json"
        ready = self.wait_for(seed_report, [seed, leech])
        self.assertEqual((ready["port"], ready["error"], ready["final"]), (port, None, False))
        peer.write_json(self.results / "seed.json", {"address": ready["address"], "port": ready["port"],
                                                     "time": time.time(), "timeout_seconds": 60})

        report = self.wait_for(self.results / "peers/loopback.json", [seed, leech])
        self.assertEqual(report["outcome"], "finished")
        self.assertEqual(report["hash_failures"], 0)
        self.assertEqual(report["download_limit_bytes_per_second"], 2_000_000)
        self.assertGreater(report["seconds"]["first_byte_to_finished"], 0.8)
        # 64 pieces in index order but for the few in flight at once.
        self.assertTrue(report["sequential"])
        self.assertLess(report["piece_order_displacement"], 0.1)
        self.assertEqual(report["done_bytes"], 2 * peer.MIB)
        self.assertEqual(report["seed"], f"127.0.0.1:{port}")
        self.assertEqual(report["connections"], [{"peer": f"127.0.0.1:{port}", "transport": transport, "incoming": False}])
        self.assertTrue(report["peers"])
        self.assertEqual({address.rpartition(":")[0] for address in report["peers"]}, {"127.0.0.1"})
        self.assertLessEqual(json.loads((self.results / "seed.json").read_text())["time"], report["times"]["connected"])
        self.assertLessEqual(report["times"]["connected"], report["times"]["first_byte"])
        self.assertLessEqual(report["times"]["first_byte"], report["times"]["finished"])
        self.assertEqual((downloads / "payload.bin").read_bytes(), payload.read_bytes())

        deadline = time.monotonic() + 10
        while (stats := json.loads(seed_report.read_text())).get("uploaded_payload_bytes", 0) < 2 * peer.MIB:
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.2)
        self.assertFalse(stats["final"])
        (self.results / "done").touch()
        self.assertEqual(seed.wait(timeout=15), 0)
        self.assertEqual(leech.wait(timeout=15), 0)
        stats = json.loads(seed_report.read_text())
        self.assertTrue(stats["final"])
        self.assertGreaterEqual(stats["uploaded_payload_bytes"], 2 * peer.MIB)
        self.assertEqual({address.rpartition(":")[0] for address in stats["peers"]}, {"127.0.0.1"})
        self.assertEqual({(row["transport"], row["incoming"]) for row in stats["connections"]}, {(transport, True)})
        self.assertIsNone(stats["error"])


if __name__ == "__main__":
    unittest.main()
