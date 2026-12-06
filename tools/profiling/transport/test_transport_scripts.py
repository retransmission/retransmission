"""Check transport-link.py's link setup and choke verdicts, choke-chart.py's charts, and
transport-compare.py's parsing.

Usage (from the repository root)
-------------------------------
    python3 -m unittest discover -s tools/profiling/transport -p 'test_transport_scripts.py' -v

Uses only the standard library; no Docker, netem or benchmark build is needed. These are
checks of the scripts' own logic: run the scripts for real transfers.
"""

import argparse
import importlib.util
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent


def load(path: str):
    spec = importlib.util.spec_from_file_location(Path(path).name.replace("-", "_"), HERE / f"{path}.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module  # dataclasses look their module up while it loads
    spec.loader.exec_module(module)
    return module


link = load("transport-link")
compare = load("transport-compare")
chart = load("support/choke-chart")

# 60 Mbit/s in MiB/s
LINK_60 = 60e6 / 8 / (1024 * 1024)


class NetemArgsTest(unittest.TestCase):
    def test_delay_is_half_the_rtt_per_crossing(self):
        self.assertTrue(link.netem_args(25, None).startswith("delay 12500us "))

    def test_rate_and_loss_are_optional(self):
        self.assertNotIn("rate", link.netem_args(10, None))
        self.assertNotIn("loss", link.netem_args(10, None))
        self.assertIn("rate 15mbit", link.netem_args(10, 15))
        self.assertIn("loss 1%", link.netem_args(10, None, 1))


class QueueTest(unittest.TestCase):
    def test_data_and_return_paths(self):
        setup = link.link_setup(10, 15, 0.0, None, 1500)
        self.assertEqual("tc qdisc add dev lo root handle 1: prio bands 2 priomap " + " ".join(["1"] * 16), setup[0])
        # The return path only delays, half the RTT, as the data path does.
        self.assertEqual("tc qdisc add dev lo parent 1:2 handle 2: netem delay 5000us limit 100000", setup[1])
        self.assertEqual("tc filter add dev lo parent 1: protocol ip u32 match ip dst 127.0.0.2/32 flowid 1:1",
                         setup[2])

    def test_loss_and_reorder_apply_to_both_paths(self):
        setup = link.link_setup(10, 15, 1.0, None, 1500, reorder_percent=5)
        self.assertIn("loss 1.0% reorder 5%", setup[1])
        self.assertIn("loss 1.0% reorder 5%", setup[4])

    def test_default_is_netem_alone_with_a_deep_queue(self):
        self.assertEqual(["tc qdisc add dev lo parent 1:1 handle 10: netem delay 5000us limit 1013 rate 15mbit"],
                         link.link_setup(10, 15, 0.0, None, 1500)[3:])

    def test_queue_ms_is_a_byte_limit_at_the_link_rate(self):
        # 15 Mbit/s for 50 ms is 93750 bytes
        setup = link.link_setup(10, 15, 0.0, 50, 1500)[3:]
        self.assertEqual("tc qdisc add dev lo parent 1:1 handle 10: netem delay 5000us limit 100000", setup[0])
        self.assertEqual("tc qdisc add dev lo parent 10:1 handle 20: tbf rate 15mbit burst 3000 limit 93750",
                         setup[1])

    def test_reorder_splits_gso_packets_before_netem(self):
        setup = link.link_setup(10, None, 0.0, None, 1500, reorder_percent=5)[3:]
        self.assertEqual("tc qdisc add dev lo parent 1:1 handle 10: tbf rate 100000mbit burst 3000 limit 1500000",
                         setup[0])
        # 1000 plus the delay line: 100 Gbit/s for 10 ms is 83334 datagrams of 1500 bytes
        self.assertEqual("tc qdisc add dev lo parent 10:1 handle 20: netem delay 5000us limit 84334 reorder 5%",
                         setup[1])

    def test_loss_splits_gso_packets_before_netem(self):
        setup = link.link_setup(10, 15, 1.0, None, 1500)[3:]
        self.assertEqual("tc qdisc add dev lo parent 1:1 handle 10: tbf rate 15mbit burst 3000 limit 1500000", setup[0])
        # 1000 plus the delay line: 15 Mbit/s for 10 ms is 13 datagrams of 1500 bytes
        self.assertEqual("tc qdisc add dev lo parent 10:1 handle 20: netem delay 5000us limit 1013 loss 1.0%",
                         setup[1])

    def test_loss_with_queue_ms_queues_after_netem(self):
        setup = link.link_setup(10, 15, 1.0, 50, 1500)[3:]
        self.assertEqual("tc qdisc add dev lo parent 1:1 handle 10: tbf rate 100000mbit burst 3000 limit 1500000",
                         setup[0])
        self.assertIn("netem delay 5000us limit 84334 loss 1.0%", setup[1])
        self.assertEqual("tc qdisc add dev lo parent 20:1 handle 30: tbf rate 15mbit burst 3000 limit 93750",
                         setup[2])

    def test_reorder_moves_the_rate_to_the_splitting_tbf(self):
        setup = link.link_setup(10, 15, 1.0, None, 1500, reorder_percent=5)[3:]
        self.assertIn("tbf rate 15mbit ", setup[0])
        self.assertNotIn("rate", setup[1])
        self.assertIn("loss 1.0% reorder 5%", setup[1])

    def test_choke_resizes_the_queue_with_each_rate(self):
        phases = [link.Phase(60, 4), link.Phase(15, 4)]
        script = link.container_script(["/b"], 10, phases, None, 1500, queue_ms=50)
        self.assertIn("tbf rate 60mbit burst 3000 limit 375000", script)
        self.assertIn("tc qdisc change dev lo parent 10:1 handle 20: tbf rate 15mbit burst 3000 limit 93750",
                      script)

    def test_root_and_return_path_are_left_out(self):
        text = ("qdisc prio 1: root refcnt 2 bands 2  Sent 9999 bytes 99 pkt (dropped 50, overlimits 0 requeues 7)  "
                "backlog 9999b 99p requeues 7 "
                "qdisc netem 2: parent 1:2 limit 100000 delay 5ms  Sent 500 bytes 9 pkt "
                "(dropped 40, overlimits 0 requeues 0)  backlog 100b 2p requeues 0 " + QDISC)
        self.assertEqual(link.parse_stats("qdisc", QDISC), link.parse_stats("qdisc", text))

    def test_the_netem_counts_its_tbfs_drops_and_backlog(self):
        text = (QDISC + "qdisc tbf 20: parent 10:1 rate 15Mbit burst 3000b lat 50ms  Sent 1048576 bytes 700 pkt "
                "(dropped 3, overlimits 9 requeues 0)  backlog 15140b 10p requeues 0 ")
        values = link.parse_stats("qdisc", text)
        self.assertEqual(3, values["dropped"])
        self.assertEqual(9, values["overlimits"])
        self.assertEqual(1, values["requeues"])
        self.assertEqual(15140, values["backlog_bytes"])
        self.assertEqual(10, values["backlog_pkts"])
        self.assertEqual(1048576, values["sent_bytes"])


class ContainerTest(unittest.TestCase):
    def test_plain_run_execs_benchmark_as_caller(self):
        script = link.container_script(["/b", "--transport", "tcp"], 10, None, None, 1500)
        self.assertIn("ip link set lo up mtu 1500", script)
        self.assertIn(f"setpriv --reuid={os.getuid()}", script)
        self.assertTrue(script.splitlines()[-1].startswith("exec setpriv"))
        self.assertNotIn("perf", script)

    def test_perf_run_records_and_reports(self):
        script = link.container_script(["/b"], 10, None, None, 1500, perf=True)
        self.assertIn("perf record -q -g -o /tmp/link/perf.data -- setpriv", script)
        self.assertIn("--sort dso", script)
        self.assertIn("--sort sym", script)

    def test_perf_reports_a_failed_run_and_keeps_its_status(self):
        script = link.container_script(["/bin/false"], 10, None, None, 1500, perf=True)
        record = next(line for line in script.splitlines() if line.startswith("perf record"))
        self.assertTrue(record.endswith("|| STATUS=$?"))  # set -e would end the script here
        self.assertEqual("exit $STATUS", script.splitlines()[-1])

    def test_choke_changes_rate_after_each_phase(self):
        phases = [link.Phase(60, 4), link.Phase(15, 4), link.Phase(60, 4)]
        lines = link.container_script(["/b"], 10, phases, None, 1500).splitlines()
        changes = [line for line in lines if line.startswith(("sleep", "tc qdisc change"))]
        self.assertEqual(["sleep 4", "tc qdisc change", "sleep 4", "tc qdisc change"],
                         [line[:15] if line.startswith("tc") else line for line in changes])
        # The limit follows the rate: 1000 queued plus 10 ms of 1500-byte packets at 15 Mbit/s.
        self.assertIn("limit 1013 rate 15mbit", changes[1])
        self.assertIn("rate 60mbit", changes[3])
        self.assertIn("tc qdisc add dev lo parent 1:1 handle 10: netem delay 5000us limit 1050 rate 60mbit", lines)

    def test_alongside_transfers_run_at_once_and_count_in_the_status(self):
        phases = [link.Phase(60, 4)]
        script = link.container_script(["/b", "1"], 10, phases, None, 1500, alongside=[["/b", "2"], ["/b", "3"]])
        lines = script.splitlines()
        launches = [line for line in lines if "/b " in line]
        self.assertEqual(3, len(launches))
        self.assertIn("/b 1 --receiver-address 127.0.0.2 > /tmp/link/bench.txt", launches[0])
        self.assertIn("/b 3 --receiver-address 127.0.0.2 > /tmp/link/bench-2.txt", launches[2])
        self.assertIn("wait $BENCH || { STATUS=$?; echo failed 0 $STATUS; }", lines)
        loop = "for P in $ALONGSIDE; do N=$((N + 1)); wait $P || { STATUS=$?; echo failed $N $STATUS; }; done"
        self.assertIn(loop, lines)
        self.assertLess(lines.index("cat /tmp/link/bench.txt"), lines.index("echo flow 2; cat /tmp/link/bench-2.txt"))

    def test_perf_privileges_only_with_perf(self):
        plain = link.docker_command("true", "image")
        perf = link.docker_command("true", "image", perf=True)
        self.assertNotIn("PERFMON", plain)
        self.assertNotIn("host", plain[plain.index("--network"):plain.index("-v")])
        self.assertIn("PERFMON", perf)
        self.assertIn("--pid", perf)


class ChokeOutputTest(unittest.TestCase):
    def test_times_are_relative_to_the_benchmark_start(self):
        out = link.parse_choke_output(
            "base_rtt_ms 10.2\n"
            "start 1000.5\n"
            "sample utp 0.250 6.1\n"
            "transport  size_mib\n"
            "ping 1001.0 30.2\n")
        self.assertEqual(1000.5, out.start)
        self.assertEqual(10.2, out.base_rtt_ms)
        self.assertEqual([(0.25, 6.1)], out.samples)
        self.assertEqual([(0.5, 30.2)], out.pings)
        self.assertEqual(["transport  size_mib"], out.other)

    def test_samples_move_by_the_benchmark_startup(self):
        # The benchmark's own clock starts 0.4 s after the launch, once its sessions are up.
        out = link.parse_choke_output("start 1000.0\nstarted utp 1000.4\nsample utp 0.250 6.1\n")
        self.assertEqual(1, len(out.samples))
        self.assertAlmostEqual(0.65, out.samples[0][0])

    def test_each_flow_has_its_own_startup_and_samples(self):
        out = link.parse_choke_output(
            "start 1000.0\n"
            "started utp 1000.4\nsample utp 0.250 6.0\n"
            "flow 1\nstarted utp 1000.1\nsample utp 0.250 2.0\n"
            "flow 2\nsample tcp 0.250 3.0\n")
        self.assertEqual([(0.65, 6.0)], [(round(t, 2), mib) for t, mib in out.samples])  # the first flow's
        self.assertEqual([0, 1], sorted(out.flows["utp"]))
        self.assertAlmostEqual(0.35, out.flows["utp"][1][0][0])
        self.assertEqual({2: [(0.25, 3.0)]}, out.flows["tcp"])  # no "started": no offset

    def test_total_rate_adds_each_flows_mean(self):
        flows = {0: [(1.0, 2.0), (2.0, 4.0)], 1: [(1.0, 1.0)], 2: [(9.0, 5.0)]}
        self.assertEqual(4.0, link.total_rate(flows, 0.5, 2.0))  # 3 + 1; flow 2 is outside

    def test_a_failed_transfer_is_named_with_its_exit_status(self):
        out = link.parse_choke_output("start 1000.0\nfailed 2 1\nsample utp 0.5 2.0\n")
        self.assertEqual({2: 1}, out.failed)
        self.assertEqual([(0.5, 2.0)], out.samples)

    def test_shared_choke_reports_the_others_when_one_transfer_fails(self):
        stdout = ("start 1000.0\nbase_rtt_ms 10.0\nfailed 1 1\n"
                  "sample utp 0.5 2.0\nsample utp 5.0 1.0\nflow 1\nsample utp 0.5 1.0\nError: timed out\n")
        with tempfile.TemporaryDirectory() as tmp:
            args = argparse.Namespace(benchmark=Path("/b"), choke="short", csv=Path(tmp) / "run.csv",
                                      csv_interval=1.0, rtt_ms=10.0, mtu=1500, queue_ms=None, image="i",
                                      utp_connections=2, tcp_alongside=False, verbose=False)
            done = subprocess.CompletedProcess([], 1, stdout, "")
            with patch.object(link, "run_in_container", lambda *_: done), patch("sys.stderr"), \
                    patch("sys.stdout", new_callable=io.StringIO) as printed:
                self.assertFalse(link.shared_choke(args))
            self.assertEqual(13, len(args.csv.read_text().splitlines()))  # a header and 12 seconds
        self.assertIn("  FAIL: transfer 1 (utp) exited 1, last sample at 0.5 s", printed.getvalue())
        self.assertIn("      0         60", printed.getvalue())  # the phase table

    def test_shared_timeline_gives_each_seconds_rates_senders_and_delay(self):
        out = link.parse_choke_output(
            "start 1000.0\n"
            "sample utp 0.5 2.0\nsample utp 1.5 0.0\n"
            "flow 1\nsample utp 0.5 1.0\n"
            "flow 2\nsample tcp 0.5 3.0\nsample tcp 1.5 4.0\n"
            "ping 1000.5 30.0\nping 1000.6 50.0\n")
        phases = [link.Phase(60, 1, start=0.0), link.Phase(4, 1, start=1.0)]
        rows = link.shared_timeline(phases, out, base_rtt_ms=10.0)
        self.assertEqual(
            [{"second": "0", "link_mbit": 60, "tcp_mib_s": 3.0, "utp_mib_s": 3.0, "utp_sending": 2,
              "queue_delay_ms": 30},
             {"second": "1", "link_mbit": 4, "tcp_mib_s": 4.0, "utp_mib_s": 0.0, "utp_sending": 0,
              "queue_delay_ms": ""}],
            rows)
        self.assertEqual(link.SHARED_CSV_FIELDS, list(rows[0]))
        halves = link.shared_timeline(phases, out, base_rtt_ms=10.0, interval=0.5)
        self.assertEqual(["0", "0.5", "1", "1.5"], [r["second"] for r in halves])
        self.assertEqual([2, 0, 0, 0], [r["utp_sending"] for r in halves])  # both µTP samples are at 0.5

    def test_pings_before_the_start_are_ignored(self):
        out = link.parse_choke_output("ping 999.0 10.0\nstart 1000.0\n")
        self.assertEqual([], out.pings)


class EvaluateTest(unittest.TestCase):
    phase = link.Phase(60, 4, start=0)

    def evaluate(self, transport, rates, ping_rtts=(), base=10.0):
        samples = [(1.0 + i * 0.5, r) for i, r in enumerate(rates)]
        pings = [(1.0 + i * 0.5, rtt) for i, rtt in enumerate(ping_rtts)]
        return link.evaluate(transport, [self.phase], 0.5, samples, pings, base)[0]

    def test_steady_rate_within_the_link_passes(self):
        result = self.evaluate("utp", [LINK_60 * 0.9] * 5, [30.0] * 5)
        self.assertEqual([], result.failures)
        self.assertAlmostEqual(20.0, result.queue_delay_ms)  # 30 - 10: only the ping waits in the queue

    def test_a_zero_sample_is_a_stall(self):
        result = self.evaluate("utp", [LINK_60 * 0.9, 0.0, LINK_60 * 0.9])
        self.assertIn("stalled", result.failures)

    def test_under_half_the_link_fails(self):
        result = self.evaluate("tcp", [LINK_60 * 0.3] * 5)
        self.assertTrue(any(f.startswith("rate") for f in result.failures))

    def test_more_than_the_link_fails(self):
        result = self.evaluate("tcp", [LINK_60 * 1.5] * 5)
        self.assertTrue(any("> link" in f for f in result.failures))

    def test_queue_delay_limit_applies_to_utp_only(self):
        rtts = [10.0 + 2 * 200.0] * 5  # 200 ms of queueing
        utp = self.evaluate("utp", [LINK_60] * 5, rtts)
        self.assertTrue(any(f.startswith("queue delay") for f in utp.failures))
        self.assertEqual([], self.evaluate("tcp", [LINK_60] * 5, rtts).failures)

    def test_a_ping_faster_than_the_base_rtt_is_no_delay(self):
        result = self.evaluate("utp", [LINK_60] * 3, [10.0, 8.0, 9.0], base=10.0)
        self.assertEqual(0.0, result.queue_delay_ms)

    def test_samples_before_settling_are_ignored(self):
        samples = [(0.25, 0.0), (1.0, LINK_60), (2.0, LINK_60)]
        result = link.evaluate("utp", [self.phase], 0.5, samples, [(1.0, 10.0)], 10.0)[0]
        self.assertEqual([], result.failures)

    def test_utp_without_pings_fails(self):
        self.assertIn("no pings", self.evaluate("utp", [LINK_60] * 5).failures)
        self.assertEqual([], self.evaluate("tcp", [LINK_60] * 5).failures)


QDISC = ("qdisc netem 8001: root refcnt 2 limit 1000 delay 5ms rate 60Mbit  Sent 1048576 bytes 700 pkt "
         "(dropped 3, overlimits 0 requeues 1)  backlog 15140b 10p requeues 1 ")


class StatsTest(unittest.TestCase):
    def test_qdisc_counters_and_backlog(self):
        values = link.parse_stats("qdisc", QDISC)
        self.assertEqual(1048576, values["sent_bytes"])
        self.assertEqual(3, values["dropped"])
        self.assertEqual(1, values["requeues"])
        self.assertEqual(10, values["backlog_pkts"])
        self.assertEqual(15140, values["backlog_bytes"])

    def test_snmp_pairs(self):
        values = link.parse_stats("snmp", "Udp:InDatagrams=12 Udp:RcvbufErrors=0 Tcp:RetransSegs=4 ")
        self.assertEqual({"Udp:InDatagrams": 12, "Udp:RcvbufErrors": 0, "Tcp:RetransSegs": 4}, values)

    def test_ss_takes_the_sending_socket(self):
        text = ("ESTAB 0 0 127.0.0.1:1 127.0.0.1:2 \t cubic rtt:0.1/0.05 mss:1448 cwnd:10 "
                "ESTAB 0 0 127.0.0.1:2 127.0.0.1:1 \t cubic rtt:85.5/3 mss:1448 cwnd:700 ")
        self.assertEqual({"cwnd": 700, "rtt_ms": 85.5}, link.parse_stats("ss", text))

    def test_stats_lines_are_relative_to_the_start(self):
        out = link.parse_choke_output(f"start 100.0\nqdisc 100.5 {QDISC}\ncpu 101.0 30 12\n")
        self.assertEqual(0.5, out.stats["qdisc"][0][0])
        self.assertEqual({"cpu_ticks": 42}, out.stats["cpu"][0][1])


class TimelineTest(unittest.TestCase):
    def test_counters_are_interpolated_at_each_second(self):
        series = [(0.5, {"n": 100.0}), (1.5, {"n": 200.0}), (2.5, {"n": 400.0})]
        self.assertEqual(150.0, link.counter_delta(series, "n", 1.0, 2.0))  # 150 -> 300
        self.assertEqual(0.0, link.counter_delta(series, "n", 0.0, 0.5))  # before the first reading
        self.assertIsNone(link.counter_delta(series, "n", 2.0, 3.0))  # after the last

    def test_one_row_per_second_with_rates_and_drops(self):
        phases = [link.Phase(60, 1, start=0), link.Phase(15, 1, start=1)]
        out = link.ChokeOutput(0.0, 10.0, [(0.5, 6.0), (1.5, 1.5)], [(0.5, 30.0), (1.5, 50.0)], [])
        out.stats["qdisc"] = [(0.0, {"dropped": 0.0, "backlog_pkts": 2.0}),
                              (1.0, {"dropped": 0.0, "backlog_pkts": 40.0}),
                              (2.0, {"dropped": 5.0, "backlog_pkts": 90.0})]
        rows = link.timeline("utp", phases, out, 10.0)
        self.assertEqual(["0", "1"], [str(r["second"]) for r in rows])
        self.assertEqual("7.15", rows[0]["link_mib_s"])
        self.assertEqual("20", rows[0]["queue_delay_ms"])  # 30 - 10
        self.assertEqual("5", rows[1]["dropped"])
        self.assertEqual("90", rows[1]["queued_pkts"])
        self.assertEqual(1, rows[1]["pings"])

    def test_an_interval_sets_the_rows_and_a_partial_last_one_is_left_out(self):
        phases = [link.Phase(60, 1, start=0), link.Phase(15, 1.2, start=1)]
        self.assertEqual([(0.0, 0.5), (0.5, 1.0), (1.0, 1.5), (1.5, 2.0)], link.intervals(phases, 0.5))
        self.assertEqual(2, len(link.intervals(phases, 1.0)))
        self.assertEqual(22, len(link.intervals(phases, 0.1)))  # 2.2 s: no float shortfall
        out = link.ChokeOutput(0.0, 10.0, [(0.25, 6.0), (0.75, 2.0)], [], [])
        rows = link.timeline("utp", phases, out, 10.0, interval=0.5)
        self.assertEqual(["0", "0.5", "1", "1.5"], [r["second"] for r in rows])
        self.assertEqual(["6", "2", "", ""], [r["rate_mib_s"] for r in rows])

    def test_rates_are_per_second_and_events_per_row(self):
        phases = [link.Phase(60, 1, start=0)]
        out = link.ChokeOutput(0.0, 10.0, [], [], [])
        ticks = os.sysconf("SC_CLK_TCK")
        out.stats["qdisc"] = [(0.0, {"sent_pkts": 0.0, "dropped": 0.0}),
                              (1.0, {"sent_pkts": 100.0, "dropped": 4.0})]
        out.stats["cpu"] = [(0.0, {"cpu_ticks": 0.0}), (1.0, {"cpu_ticks": float(ticks)})]  # one whole CPU
        rows = link.timeline("utp", phases, out, 10.0, interval=0.5)
        self.assertEqual(["100", "100"], [r["netem_pkts"] for r in rows])
        self.assertEqual(["100", "100"], [r["cpu_pct"] for r in rows])
        self.assertEqual(["2", "2"], [r["dropped"] for r in rows])

    def test_counters_are_read_once_per_row_below_a_second(self):
        phases = [link.Phase(60, 1)]
        script = link.container_script(["/b"], 10, phases, None, 1500, stats_interval=0.25)
        self.assertIn("STATS_INTERVAL=0.25", script)
        self.assertIn("STATS_INTERVAL=1", link.container_script(["/b"], 10, phases, None, 1500))


def chart_rows(schedule, transport="utp", step=1.0):
    """Rows like a --csv run with --csv-interval step: (link Mbit/s, seconds) phases, rate at 90% of link."""
    rows, k = [], 0
    for mbit, seconds in schedule:
        for _ in range(round(seconds / step)):
            mib = mbit * 1e6 / 8 / (1024 * 1024)
            rows.append({"transport": transport, "second": link.number(k * step), "link_mib_s": f"{mib:.2f}",
                         "rate_mib_s": f"{mib * 0.9:.2f}", "queue_delay_ms": "20", "queue_delay_max_ms": "30",
                         "dropped": "0", "tcp_cwnd": ""})
            k += 1
    return rows


class ChokeChartTest(unittest.TestCase):
    def test_every_second_near_a_change_is_a_point(self):
        rows = chart_rows([(60, 30), (15, 30)])
        groups = chart.buckets(rows, 30)
        self.assertLessEqual(len(groups), 30)
        singles = {g.start for g in groups if len(g) == 1}
        self.assertTrue(set(range(28, 38)) <= singles)  # 2 s before to 8 s after the change at 30
        self.assertEqual(list(range(60)), [i for g in groups for i in g])  # every second, once

    def test_short_rows_keep_the_window_in_seconds(self):
        rows = chart_rows([(60, 30), (15, 30)], step=0.25)
        singles = {g.start for g in chart.buckets(rows, 200) if len(g) == 1}
        self.assertTrue(set(range(112, 152)) <= singles)  # 2 s before to 8 s after the change at 30 s
        self.assertNotIn(111, singles)

    def test_settling_is_in_seconds_with_short_rows(self):
        rows = chart_rows([(60, 3), (15, 4)], step=0.25)
        for row in rows[12:16]:  # the first second after the change
            row["queue_delay_ms"] = row["queue_delay_max_ms"] = "300"
        markdown = chart.render(rows, 200, show_all=False)
        self.assertIn("| 3 | 60 → 15 | µTP | 0 | 300 | 1 | 0 |", markdown)
        self.assertIn("One point per 0.25 s around each link change", markdown)

    def test_many_changes_narrow_the_window(self):
        rows = chart_rows([(60, 30), (15, 30), (4, 30), (60, 30), (15, 30)])
        groups = chart.buckets(rows, 30)
        self.assertLessEqual(len(groups), 30)
        self.assertTrue({30, 60, 90, 120} <= {g.start for g in groups if len(g) == 1})

    def test_labels_mark_changes_and_ranges(self):
        rows = chart_rows([(60, 20), (15, 20)])
        labels = chart.labels_for(rows, chart.buckets(rows, 15))
        self.assertIn('"↓20 15M"', labels)
        self.assertTrue(any("–" in label for label in labels))

    def test_all_zero_charts_are_left_out(self):
        markdown = chart.render(chart_rows([(60, 5), (15, 5)]), 30, show_all=False)
        self.assertIn("rate vs link", markdown)
        self.assertNotIn("Drops and errors", markdown.split("Left out")[0])
        self.assertIn("Left out, all zero: µTP: Drops and errors, per bucket.", markdown)  # not TCP's
        self.assertIn("Drops and errors", chart.render(chart_rows([(60, 5), (15, 5)]), 30, show_all=True)
                      .split("Left out")[0])

    def test_transition_table_measures_each_change(self):
        markdown = chart.render(chart_rows([(60, 5), (15, 5)]), 30, show_all=False)
        self.assertIn("| 5 | 60 → 15 | µTP | 0 | 30 | 0 | 0 |", markdown)

    def test_a_zero_delay_counts_as_settled(self):
        rows = chart_rows([(60, 3), (15, 4)])
        for row, delay in zip(rows[3:], ["300", "0", "0", "5"]):
            row["queue_delay_ms"] = row["queue_delay_max_ms"] = delay
        self.assertIn("| 3 | 60 → 15 | µTP | 0 | 300 | 1 | 0 |", chart.render(rows, 30, show_all=False))

    def test_both_transports_get_a_comparison(self):
        rows = chart_rows([(60, 5)], "tcp") + chart_rows([(60, 5)], "utp")
        self.assertIn("### TCP vs µTP", chart.render(rows, 30, show_all=False))


BENCHMARK_OUTPUT = """\
[2026-11-08T09:48:42.915+0100] ip-cache.cc:275: Couldn't obtain source address
sample utp 0.500 12.0
transport  size_mib  connect_s  transfer_s    MiB/s  Gbit/s   cpu_s  cpu_s/GiB
tcp              64      0.500       0.014   4518.7   37.91    0.03       0.48
utp              16      0.499      28.992      0.6    0.00    0.19      12.16
utp              16      0.007       0.091    176.4    1.48    0.17      10.88
"""


class CompareTest(unittest.TestCase):
    def test_parse_runs_reads_only_the_result_table(self):
        runs = compare.parse_runs(BENCHMARK_OUTPUT)
        self.assertEqual(["tcp", "utp", "utp"], [r.transport for r in runs])
        self.assertEqual(176.4, runs[2].mib_per_s)
        self.assertEqual(10.88, runs[2].cpu_s_per_gib)

    def test_table_counts_stalls_and_leaves_them_out_of_the_rates(self):
        utp = [r for r in compare.parse_runs(BENCHMARK_OUTPUT) if r.transport == "utp"]
        result = compare.RefResult("main", "abc", loopback_utp=utp, choke_ok=True)
        row = compare.format_table([result]).splitlines()[1].split()
        self.assertEqual(["main", "abc", "176.4", "10.88", "1/2"], row[:5])
        self.assertEqual(["ok", "-"], row[-2:])

    def test_stall_threshold_scales_with_the_run_size(self):
        # 256 MiB in 30 s is 8.5 MiB/s, above 16 MiB per 5 s; 16 MiB in 6 s is below it
        self.assertFalse(compare.is_stall(compare.Run("utp", 256, 0.0, 30.0, 8.5, 1.0)))
        self.assertTrue(compare.is_stall(compare.Run("utp", 16, 0.0, 6.0, 2.7, 1.0)))

    def test_loopback_size_applies_to_both_transports(self):
        utp, tcp = compare.loopback_commands("tb", 256, 6)
        self.assertEqual("256", utp[utp.index("--size-mib") + 1])
        self.assertEqual("256", tcp[tcp.index("--size-mib") + 1])
        # 16 MiB of TCP lasts about 4 ms, so TCP keeps its floor
        _, tcp = compare.loopback_commands("tb", 16, 6)
        self.assertEqual("64", tcp[tcp.index("--size-mib") + 1])

    def test_missing_utp_runs_count_as_stalls(self):
        utp = [r for r in compare.parse_runs(BENCHMARK_OUTPUT) if r.transport == "utp"]
        result = compare.RefResult("main", "abc", loopback_utp=utp, utp_missing=4, choke_ok=True,
                                   failed=["loopback-utp"])
        row = compare.format_table([result]).splitlines()[1].split()
        self.assertEqual("5/6", row[4])
        self.assertEqual("loopback-utp", row[-1])

    def test_only_tool_paths_may_change(self):
        self.assertEqual([], compare.outside_tools(["tools/profiling/transport/support/choke-chart.py",
                                                    "tests/libtransmission/transport-benchmark.cc"]))
        self.assertEqual(["libtransmission/peer-io.cc", "tests/libtransmission/peer-io-test.cc"],
                         compare.outside_tools(["libtransmission/peer-io.cc", "tools/profiling/README.md",
                                                "tests/libtransmission/peer-io-test.cc"]))

    def test_has_benchmark_reads_the_checked_out_commit(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            # No global or system config: the caller's settings, such as commit signing, don't apply.
            env = dict(os.environ, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                       GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@t", GIT_COMMITTER_NAME="t",
                       GIT_COMMITTER_EMAIL="t@t")
            for cmd in (["init", "-q"], ["commit", "-q", "--allow-empty", "-m", "base"]):
                subprocess.run(["git", "-C", tmp, *cmd], env=env, check=True)
            self.assertFalse(compare.has_benchmark(repo))
            (repo / compare.BENCHMARK_SOURCE).parent.mkdir(parents=True)
            (repo / compare.BENCHMARK_SOURCE).write_text("")
            for cmd in (["add", "."], ["commit", "-q", "-m", "tools"]):
                subprocess.run(["git", "-C", tmp, *cmd], env=env, check=True)
            self.assertTrue(compare.has_benchmark(repo))

    def test_table_shows_a_failed_ref(self):
        table = compare.format_table([compare.RefResult("x", error="git merge failed")])
        self.assertIn("git merge failed", table)

    def test_waits_until_few_cpus_are_busy(self):
        readings = iter([9.0, 6.0, 3.5])
        intervals = []

        def measure(interval_s):
            intervals.append(interval_s)
            return next(readings)

        with patch("sys.stderr") as stderr:
            self.assertEqual(3.5, compare.wait_for_quiet(4.0, measure))
        self.assertEqual([5.0, 20.0, 20.0], intervals)
        printed = "".join(call.args[0] for call in stderr.write.call_args_list)
        self.assertEqual("9.0 CPUs busy > 4, waiting.. 3.5\n", printed)

    def test_does_not_wait_when_quiet(self):
        with patch("sys.stderr") as stderr:
            self.assertEqual(1.0, compare.wait_for_quiet(4.0, lambda _: 1.0))
        stderr.write.assert_not_called()

    def test_busy_cpus_counts_all_but_idle_and_iowait(self):
        jiffies = iter([(100, 1000), (900, 2000)])  # 800 of 1000 jiffies busy
        with patch.object(compare, "cpu_jiffies", lambda: next(jiffies)), patch("time.sleep"), \
                patch("os.cpu_count", lambda: 16):
            self.assertAlmostEqual(12.8, compare.busy_cpus(20.0))

    def test_refuses_its_own_checkout(self):
        argv = ["transport-compare.py", "--worktree", str(HERE.parent.parent.parent), "main"]
        with patch("sys.argv", argv), self.assertRaises(SystemExit), patch("sys.stderr"):
            compare.main()

    def test_refuses_a_build_dir_under_tmp(self):
        argv = ["transport-compare.py", "--worktree", str(HERE), "--build-dir", "/tmp/build", "main"]
        with patch("sys.argv", argv), self.assertRaises(SystemExit), \
                patch("sys.stderr", new_callable=io.StringIO) as stderr:
            compare.main()
        self.assertIn("can't be under /tmp", stderr.getvalue())

    def test_a_failed_configure_leaves_no_cmake_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = Path(tmp)
            cache = build_dir / "CMakeCache.txt"

            def configure(cmd, **_kwargs):  # CMake saves its cache even when configuring fails
                cache.write_text("")
                raise subprocess.CalledProcessError(1, cmd)

            with patch.object(compare.subprocess, "run", configure), \
                    self.assertRaises(subprocess.CalledProcessError):
                compare.build(build_dir, build_dir, build_dir / "log")
            self.assertFalse(cache.exists())


if __name__ == "__main__":
    unittest.main()
