#!/usr/bin/env python3
"""Run transport-benchmark behind an emulated link, optionally with a choking bottleneck.

Loopback has no delay and no bottleneck, so it cannot show window limits or congestion
control. This script runs a host-built transport-benchmark in a Docker container that has
its own network namespace. netem on that namespace's loopback adds delay, and optionally a
rate limit and loss; the loopback MTU is an Ethernet-sized 1500 bytes by default. The
container mounts the host's root read-only and chroots into it, so the benchmark runs with
the host's libraries and the invoking user's uid; only the link setup (and perf, with
--perf) runs as root, and only inside the container.

    transport-link.py BENCHMARK [--rtt-ms N] [--rate-mbit N [--queue-ms N]] [--loss-percent N]
                      [--reorder-percent N] [--perf] [-- BENCHMARK-ARGS...]
    transport-link.py BENCHMARK --choke short|long [--transport utp|tcp|both] [--rtt-ms N] [--queue-ms N]
                      [--csv FILE]
    transport-link.py BENCHMARK --choke short|long --utp-connections N [--tcp-alongside] [--rtt-ms N]
                      [--queue-ms N]

--loss-percent N drops N% of packets each way. --reorder-percent N sends N% of packets without
netem's delay, so they overtake the packets queued ahead of them. netem drops and reorders whole
packets, and loopback hands it GSO super-packets of up to 64 KiB, so with either option a tbf in
front first splits them into MTU-sized datagrams, as a network card would. That tbf also carries
--rate-mbit, unless --queue-ms puts the rate in a tbf after netem; otherwise it runs at
SPLIT_RATE_MBIT.

--perf records a CPU profile of the run and prints the most expensive binaries and
functions. The host's perf_event_paranoid usually keeps an unprivileged user from
profiling; the container gets CAP_PERFMON and the host's PID namespace for this run.

--choke steps the bottleneck rate through phases during one timed transfer, and pings
across the same queue. Each phase passes when, after settling:
  - the rate is at least half the bottleneck (the transport keeps using the link)
  - the rate stays within the bottleneck (a check on the harness)
  - no sample is zero (no stall)
  - µTP only: queueing delay stays near LEDBAT's 100 ms target. A transport without
    working congestion control fills the netem queue instead.
The exit status is 0 when every phase passes.

The bottleneck queue holds 1000 packets: seconds of data at these rates, like a bufferbloated
home router, so congestion shows as delay and nothing is dropped. --queue-ms N sizes it to N ms
at each phase's rate instead, like a shallow router buffer, so a transport that overfills it
loses packets. Only the data crosses the bottleneck: the receiving end binds 127.0.0.2, and the ACKs
back to the sender take a return path with only the delay, as each direction of a real link has its
own queue. --csv writes the run second by second, or every --csv-interval seconds: link rate,
transfer rate, queueing delay, and the netem queue's drops and length (support/choke-chart.py draws it).

--utp-connections N runs N µTP transfers through the same bottleneck at once, and --tcp-alongside
adds one TCP transfer next to them: how much of the link many µTP connections leave to a TCP
upload. Each transfer is its own benchmark process with its own two sessions. Such a run prints
each phase's TCP and total µTP rate and its queueing delay; it has no verdicts, and its exit
status is 0 when every transfer completed. With --csv it writes the same figures per interval.
"""

from __future__ import annotations

import argparse
import csv
import math
import os
import re
import shlex
import statistics
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

# (bottleneck Mbit/s, seconds). Rates stay below what a µTP window allows at the default
# RTT, so a phase measures congestion control, not the window.
CHOKE_SCHEDULES = {
    "short": [(60, 4), (15, 4), (60, 4)],
    "long": [(60, 30), (15, 30), (4, 30), (60, 30), (15, 30)],
}
SETTLE_SECONDS = {"short": 1.5, "long": 5.0}
SAMPLE_MS = {"short": 250, "long": 1000}

MIN_UTILIZATION = 0.5
MAX_UTILIZATION = 1.1
# LEDBAT's target is 100 ms of queueing delay; allow for its overshoot while it adapts.
MAX_UTP_QUEUE_DELAY_MS = 150.0
# netem's queue, in packets, unless --queue-ms sizes it. At the slowest long phase this holds
# about 3 s of MTU-sized packets: a deep buffer, in which congestion shows as delay, not loss.
# TCP's GSO super-packets count as one packet each, so for TCP the queue holds more bytes.
# netem's limit also counts the packets waiting out their delay; netem_limit() adds room for them.
NETEM_LIMIT = 1000

# The split-only tbf in front of a dropping or reordering netem, when it doesn't carry the link's rate.
# Far above what one µTP or TCP connection on loopback reaches.
SPLIT_RATE_MBIT = 100_000

# The benchmark's receiving end binds this address. Packets to it, the data, cross the bottleneck; packets
# back to the sender, the ACKs, take a return path with only the delay, as on a real link, where each
# direction has its own queue.
RECEIVER_ADDRESS = "127.0.0.2"
# A netem that only delays, such as the return path's, holds just the packets waiting out half the RTT.
# ACKs, or µTP's MTU-sized datagrams, at the fastest loopback rates fill a few thousand of its slots.
DELAY_ONLY_LIMIT = 100_000

DEFAULT_IMAGE = "debian:trixie-slim"


@dataclass
class Phase:
    rate_mbit: float
    seconds: float
    start: float = 0.0  # seconds after the benchmark started


def netem_limit(rtt_ms: float, rate_mbit: float | None, mtu: int) -> int:
    """NETEM_LIMIT for the queue, plus half an RTT, netem's delay, of MTU-sized packets at rate_mbit for
    those waiting out their delay. Without a rate the netem isn't the bottleneck and only delays."""
    if not rate_mbit:
        return DELAY_ONLY_LIMIT
    return NETEM_LIMIT + math.ceil(rate_mbit * 1e6 / 8 * rtt_ms / 2 / 1000 / mtu)


def netem_args(rtt_ms: float, rate_mbit: float | None, loss_percent: float = 0.0,
               reorder_percent: float = 0.0, limit: int = DELAY_ONLY_LIMIT) -> str:
    # Every packet crosses loopback's egress once each way, so half the RTT per crossing.
    args = f"delay {int(rtt_ms * 500)}us limit {limit}"
    if loss_percent:
        args += f" loss {loss_percent}%"
    if reorder_percent:
        args += f" reorder {reorder_percent}%"
    if rate_mbit:
        args += f" rate {rate_mbit}mbit"
    return args


def tbf_args(rate_mbit: float, queue_ms: float, mtu: int) -> str:
    """A bottleneck whose queue holds queue_ms of data at its rate.

    netem limits its queue in packets, and loopback hands it whole GSO super-packets of up to
    64 KiB, so only a byte limit holds. tbf limits bytes, and splits GSO packets larger than its
    burst into MTU-sized ones, as a real link does.
    """
    limit = max(2 * mtu, math.ceil(rate_mbit * 1e6 / 8 * queue_ms / 1000))
    return f"rate {rate_mbit}mbit burst {2 * mtu} limit {limit}"


def link_setup(rtt_ms: float, rate_mbit: float | None, loss_percent: float, queue_ms: float | None,
               mtu: int, reorder_percent: float = 0.0) -> list[str]:
    """A prio root with two paths: band 1:1, the data path to RECEIVER_ADDRESS, and band 1:2 for
    everything else, the return path. Everything starts in 1:2; a filter moves the data to 1:1."""
    paths = [
        "tc qdisc add dev lo root handle 1: prio bands 2 priomap " + " ".join(["1"] * 16),
        f"tc qdisc add dev lo parent 1:2 handle 2: netem "
        f"{netem_args(rtt_ms, None, loss_percent, reorder_percent)}",
        f"tc filter add dev lo parent 1: protocol ip u32 match ip dst {RECEIVER_ADDRESS}/32 flowid 1:1",
    ]
    return paths + data_path(rtt_ms, rate_mbit, loss_percent, queue_ms, mtu, reorder_percent)


def data_path(rtt_ms: float, rate_mbit: float | None, loss_percent: float, queue_ms: float | None,
              mtu: int, reorder_percent: float) -> list[str]:
    if loss_percent or reorder_percent:
        # tbf splits GSO packets into datagrams, then netem delays, drops and reorders them,
        # and with --queue-ms a second tbf rate-limits them into a byte-limited queue.
        split_rate = rate_mbit if rate_mbit and not queue_ms else SPLIT_RATE_MBIT
        limit = netem_limit(rtt_ms, split_rate, mtu)
        setup = [f"tc qdisc add dev lo parent 1:1 handle 10: tbf rate {split_rate}mbit burst {2 * mtu} "
                 f"limit {NETEM_LIMIT * mtu}",
                 f"tc qdisc add dev lo parent 10:1 handle 20: netem "
                 f"{netem_args(rtt_ms, None, loss_percent, reorder_percent, limit)}"]
        if queue_ms:
            setup.append(f"tc qdisc add dev lo parent 20:1 handle 30: tbf {tbf_args(rate_mbit, queue_ms, mtu)}")
        return setup
    if not queue_ms:
        netem = netem_args(rtt_ms, rate_mbit, limit=netem_limit(rtt_ms, rate_mbit, mtu))
        return [f"tc qdisc add dev lo parent 1:1 handle 10: netem {netem}"]
    # netem delays, then tbf rate-limits into a byte-limited queue.
    return [f"tc qdisc add dev lo parent 1:1 handle 10: netem {netem_args(rtt_ms, None)}",
            f"tc qdisc add dev lo parent 10:1 handle 20: tbf {tbf_args(rate_mbit, queue_ms, mtu)}"]


def link_change(rtt_ms: float, rate_mbit: float, queue_ms: float | None, mtu: int) -> str:
    if not queue_ms:
        netem = netem_args(rtt_ms, rate_mbit, limit=netem_limit(rtt_ms, rate_mbit, mtu))
        return f"tc qdisc change dev lo parent 1:1 handle 10: netem {netem}"
    return f"tc qdisc change dev lo parent 10:1 handle 20: tbf {tbf_args(rate_mbit, queue_ms, mtu)}"


def link_mib_s(rate_mbit: float) -> float:
    return rate_mbit * 1e6 / 8 / (1024 * 1024)


# Once a second, the counters of this namespace's netem queue, UDP and TCP, the TCP sockets, and
# the benchmark's CPU time. The container's /proc is the host's, so the benchmark's pid is a host pid.
STATS_LOGGER = """set +e
while :; do
    T=$(date +%s.%N)
    echo "qdisc $T $(tc -s qdisc show dev lo | tr '\\n' ' ')"
    echo "snmp $T $(awk '/^(Tcp|Udp):/ {
        if (seen[$1]) { for (i = 2; i <= NF; i++) printf "%s%s=%s ", $1, key[$1, i], $i }
        else { seen[$1] = 1; for (i = 2; i <= NF; i++) key[$1, i] = $i } }' /proc/net/snmp)"
    echo "ss $T $(ss -tinH | tr '\\n' ' ')"
    [ -s /tmp/link/bench.pid ] && echo "cpu $T $(cut -d' ' -f14,15 /proc/$(cat /tmp/link/bench.pid)/stat)"
    sleep $STATS_INTERVAL
done"""


def record_pid(run: str) -> str:
    """Run a command line so that it writes its (host) pid to /tmp/link/bench.pid first."""
    return ("sh -c 'read pid _ < /proc/self/stat; echo $pid > /tmp/link/bench.pid; exec \"$@\"' sh "
            + run)


def container_script(benchmark_cmd: list[str], rtt_ms: float, phases: list[Phase] | None,
                     rate_mbit: float | None, mtu: int, loss_percent: float = 0.0, perf: bool = False,
                     queue_ms: float | None = None, reorder_percent: float = 0.0,
                     alongside: list[list[str]] = (), stats_interval: float = 1.0) -> str:
    """alongside: with phases, more benchmark commands that run next to the first one.
    stats_interval: with phases, seconds between readings of the link's and the benchmark's counters."""
    uid, gid = os.getuid(), os.getgid()
    first_rate = phases[0].rate_mbit if phases else rate_mbit
    lines = [
        "set -e",
        f"ip link set lo up mtu {mtu}",
        *link_setup(rtt_ms, first_rate, loss_percent, queue_ms, mtu, reorder_percent),
        "mkdir -m 1777 -p /tmp/link",
    ]
    as_caller = f"setpriv --reuid={uid} --regid={gid} --clear-groups env HOME=/tmp TMPDIR=/tmp "
    run = as_caller + shlex.join([*benchmark_cmd, "--receiver-address", RECEIVER_ADDRESS])
    if not phases and perf:
        report = "perf report -i /tmp/link/perf.data --stdio -g none --percent-limit 1"
        lines += [
            # A failed run still gets its profile.
            "STATUS=0",
            f"perf record -q -g -o /tmp/link/perf.data -- {run} || STATUS=$?",
            "set +e",
            "echo '== CPU by binary'",
            f"{report} --no-children --sort dso 2>/dev/null | grep -v '^#' | grep -v '^$'",
            "echo '== CPU by function, self'",
            f"{report} --no-children --sort sym 2>/dev/null | grep -v '^#' | grep -v '^$' | head -25",
            "exit $STATUS",
        ]
        return "\n".join(lines)
    if not phases:
        lines.append(f"exec {run}")
        return "\n".join(lines)

    lines += [
        # base RTT before any load
        f"ping -n -q -c 5 -i 0.2 {RECEIVER_ADDRESS}"
        " | sed -n 's/^rtt .* = [0-9.]*\\/\\([0-9.]*\\)\\/.*/base_rtt_ms \\1/p'",
        f"ping -n -D -i 0.2 {RECEIVER_ADDRESS} > /tmp/link/ping.txt 2>&1 &",
        "PING=$!",
        f"STATS_INTERVAL={stats_interval:g}",
        f"( {STATS_LOGGER} ) > /tmp/link/stats.txt &",
        "STATS=$!",
        "echo start $(date +%s.%N)",
        f"{record_pid(run)} > /tmp/link/bench.txt 2>&1 &",
        "BENCH=$!",
        "ALONGSIDE=",
    ]
    for i, cmd in enumerate(alongside, 1):
        lines += [f"{as_caller + shlex.join([*cmd, '--receiver-address', RECEIVER_ADDRESS])} "
                  f"> /tmp/link/bench-{i}.txt 2>&1 &",
                  'ALONGSIDE="$ALONGSIDE $!"']
    for previous, phase in zip(phases, phases[1:]):
        lines += [
            f"sleep {previous.seconds}",
            link_change(rtt_ms, phase.rate_mbit, queue_ms, mtu),
        ]
    lines += [
        "set +e",
        "STATUS=0",
        # "failed N CODE": transfer N (0 is the first) exited with CODE; the others still report.
        "wait $BENCH || { STATUS=$?; echo failed 0 $STATUS; }",
        "N=0",
        "for P in $ALONGSIDE; do N=$((N + 1)); wait $P || { STATUS=$?; echo failed $N $STATUS; }; done",
        "kill $PING $STATS",
        "cat /tmp/link/bench.txt",
        *(f"echo flow {i}; cat /tmp/link/bench-{i}.txt" for i in range(1, len(alongside) + 1)),
        "cat /tmp/link/stats.txt",
        "sed -n 's/^\\[\\([0-9.]*\\)\\].*time=\\([0-9.]*\\) ms/ping \\1 \\2/p' /tmp/link/ping.txt",
        "exit $STATUS",
    ]
    return "\n".join(lines)


def docker_command(script: str, image: str, perf: bool = False) -> list[str]:
    cmd = [
        "docker", "run", "--rm", "--network", "none",
        "--cap-add", "NET_ADMIN", "--cap-add", "NET_RAW", "--cap-add", "SYS_CHROOT",
        "--cap-add", "SETUID", "--cap-add", "SETGID",
    ]
    if perf:
        # perf resolves samples through /proc, so it needs the PID namespace it reads, and
        # CAP_SYSLOG to read kernel symbol addresses where kptr_restrict hides them.
        cmd += ["--cap-add", "PERFMON", "--cap-add", "SYS_ADMIN", "--cap-add", "SYSLOG", "--pid", "host",
                "--security-opt", "seccomp=unconfined"]
    cmd += [
        "-v", "/:/host:ro", "--tmpfs", "/host/tmp:exec,mode=1777",
        "--entrypoint", "chroot", image, "/host", "sh", "-c", script,
    ]
    return cmd


def run_in_container(script: str, image: str, perf: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(docker_command(script, image, perf), capture_output=True, text=True, check=False)


@dataclass
class ChokeOutput:
    start: float | None  # epoch seconds when the benchmark was launched; every time below counts from it
    base_rtt_ms: float | None
    samples: list[tuple[float, float]]  # (seconds since start, MiB/s) of the first transfer
    pings: list[tuple[float, float]]  # (seconds since start, RTT ms)
    other: list[str]
    # per kind of stats line, (seconds since start, values); counters are totals since the namespace began
    stats: dict[str, list[tuple[float, dict[str, float]]]] = field(default_factory=dict)
    # every transfer's samples, by transport and then by transfer, the first transfer included
    flows: dict[str, dict[int, list[tuple[float, float]]]] = field(default_factory=dict)
    failed: dict[int, int] = field(default_factory=dict)  # exit status of each transfer that failed


def parse_stats(kind: str, text: str) -> dict[str, float]:
    values: dict[str, float] = {}
    if kind == "qdisc":
        # The data path only: the prio root (1:) adds up both paths, and 2: is the return path.
        text = "".join(q for q in re.split(r"(?=\bqdisc \w+ )", text) if not re.match(r"qdisc \w+ [12]: ", q))
        # With --queue-ms, a netem with a tbf below it. The netem's sent, drops and backlog include the
        # tbf's, so they come from the first qdisc; overlimits are each qdisc's own and add up.
        # Each qdisc repeats "requeues N" after its backlog; count the one in parentheses.
        for name, pattern in (("overlimits", r"\boverlimits (\d+)"), ("requeues", r"\brequeues (\d+)\)")):
            values[name] = float(sum(int(n) for n in re.findall(pattern, text)))
        if m := re.search(r"Sent (\d+) bytes (\d+) pkt \(dropped (\d+)", text):
            values["sent_bytes"], values["sent_pkts"], values["dropped"] = float(m[1]), float(m[2]), float(m[3])
        if m := re.search(r"backlog (\d+(?:\.\d+)?)([KMG]?)b (\d+)p", text):
            scale = {"": 1, "K": 1024, "M": 1024**2, "G": 1024**3}
            values["backlog_bytes"], values["backlog_pkts"] = float(m[1]) * scale[m[2]], float(m[3])
    elif kind == "snmp":
        for key, value in re.findall(r"(\w+:\w+)=(-?\d+)", text):
            values[key] = float(value)
    elif kind == "ss":
        # The sending socket has the largest congestion window.
        sockets = re.findall(r"\brtt:([\d.]+)/.*?\bcwnd:(\d+)", text)
        if sockets:
            rtt, cwnd = max(sockets, key=lambda rtt_cwnd: int(rtt_cwnd[1]))
            values["cwnd"], values["rtt_ms"] = float(cwnd), float(rtt)
    elif kind == "cpu":
        ticks = text.split()
        if len(ticks) == 2:
            values["cpu_ticks"] = float(ticks[0]) + float(ticks[1])
    return values


def parse_choke_output(stdout: str) -> ChokeOutput:
    out = ChokeOutput(None, None, [], [], [])
    # The benchmark times its samples from its own start, after its sessions are up.
    sample_offset = 0.0
    flow = 0  # the transfer whose output this is; "flow N" starts transfer N's
    for line in stdout.splitlines():
        fields = line.split()
        if fields[:1] == ["flow"]:
            flow, sample_offset = int(fields[1]), 0.0
        elif fields[:1] == ["start"]:
            out.start = float(fields[1])
        elif fields[:1] == ["failed"]:
            out.failed[int(fields[1])] = int(fields[2])
        elif fields[:1] == ["base_rtt_ms"]:
            out.base_rtt_ms = float(fields[1])
        elif fields[:1] == ["started"] and out.start is not None:
            sample_offset = float(fields[2]) - out.start
        elif fields[:1] == ["sample"]:
            sample = (float(fields[2]) + sample_offset, float(fields[3]))
            out.flows.setdefault(fields[1], {}).setdefault(flow, []).append(sample)
            if flow == 0:
                out.samples.append(sample)
        elif fields[:1] == ["ping"] and out.start is not None:
            out.pings.append((float(fields[1]) - out.start, float(fields[2])))
        elif fields[:1] in (["qdisc"], ["snmp"], ["ss"], ["cpu"]) and out.start is not None:
            kind, t = fields[0], float(fields[1]) - out.start
            text = line.split(None, 2)[2] if len(fields) > 2 else ""
            out.stats.setdefault(kind, []).append((t, parse_stats(kind, text)))
        elif fields:
            out.other.append(line)
    return out


def queue_delays(pings: list[tuple[float, float]], base_rtt_ms: float, lo: float, hi: float) -> list[float]:
    """Queueing delay of each ping in (lo, hi]. The ping waits in the bottleneck queue; its reply comes
    back on the return path. A ping faster than the base RTT measured no queue."""
    return [max(0.0, rtt - base_rtt_ms) for t, rtt in pings if lo < t <= hi]


@dataclass
class PhaseResult:
    phase: Phase
    rate_mib: float
    min_sample_mib: float
    queue_delay_ms: float | None
    failures: list[str]


def evaluate(transport: str, phases: list[Phase], settle: float, samples: list[tuple[float, float]],
             pings: list[tuple[float, float]], base_rtt_ms: float) -> list[PhaseResult]:
    results = []
    for phase in phases:
        lo, hi = phase.start + settle, phase.start + phase.seconds
        rates = [mib for t, mib in samples if lo < t <= hi]
        delays = queue_delays(pings, base_rtt_ms, lo, hi)
        link_mib = link_mib_s(phase.rate_mbit)
        failures = []
        rate = statistics.fmean(rates) if rates else 0.0
        delay = statistics.median(delays) if delays else None
        if not rates:
            failures.append("no samples")
        else:
            if rate < MIN_UTILIZATION * link_mib:
                failures.append(f"rate {rate:.2f} MiB/s < {MIN_UTILIZATION:.0%} of {link_mib:.2f}")
            if rate > MAX_UTILIZATION * link_mib:
                failures.append(f"rate {rate:.2f} MiB/s > link {link_mib:.2f}")
            if min(rates) <= 0.0:
                failures.append("stalled")
        if transport == "utp":
            if delay is None:
                failures.append("no pings")
            elif delay > MAX_UTP_QUEUE_DELAY_MS:
                failures.append(f"queue delay {delay:.0f} ms > {MAX_UTP_QUEUE_DELAY_MS:.0f}")
        results.append(PhaseResult(phase, rate, min(rates, default=0.0), delay, failures))
    return results


# One row per --csv-interval of the run. Counters become differences over the row: the rates in
# PER_SECOND are divided by its length, the other counters are events in the row (drops, errors,
# retransmissions). Gauges keep the row's maximum.
CSV_FIELDS = [
    "transport", "second", "link_mib_s", "rate_mib_s",
    "queue_delay_ms", "queue_delay_max_ms", "pings",
    "netem_mib_s", "netem_pkts", "dropped", "overlimits", "requeues",
    "queued_pkts", "queued_kib", "queue_limit_kib",
    "udp_in", "udp_out", "udp_rcvbuf_errors", "udp_sndbuf_errors", "udp_in_errors",
    "tcp_out_segs", "tcp_retrans_segs", "tcp_cwnd", "tcp_rtt_ms",
    "cpu_pct",
]
COUNTERS = {  # CSV column: (stats kind, counter, scale)
    "netem_mib_s": ("qdisc", "sent_bytes", 1 / (1024 * 1024)),
    "netem_pkts": ("qdisc", "sent_pkts", 1),
    "dropped": ("qdisc", "dropped", 1),
    "overlimits": ("qdisc", "overlimits", 1),
    "requeues": ("qdisc", "requeues", 1),
    "udp_in": ("snmp", "Udp:InDatagrams", 1),
    "udp_out": ("snmp", "Udp:OutDatagrams", 1),
    "udp_rcvbuf_errors": ("snmp", "Udp:RcvbufErrors", 1),
    "udp_sndbuf_errors": ("snmp", "Udp:SndbufErrors", 1),
    "udp_in_errors": ("snmp", "Udp:InErrors", 1),
    "tcp_out_segs": ("snmp", "Tcp:OutSegs", 1),
    "tcp_retrans_segs": ("snmp", "Tcp:RetransSegs", 1),
    "cpu_pct": ("cpu", "cpu_ticks", 100 / os.sysconf("SC_CLK_TCK")),
}
PER_SECOND = {"netem_mib_s", "netem_pkts", "udp_in", "udp_out", "tcp_out_segs", "cpu_pct"}
GAUGES = {  # CSV column: (stats kind, value, scale)
    "queued_pkts": ("qdisc", "backlog_pkts", 1),
    "queued_kib": ("qdisc", "backlog_bytes", 1 / 1024),
    "tcp_cwnd": ("ss", "cwnd", 1),
    "tcp_rtt_ms": ("ss", "rtt_ms", 1),
}


def number(value: float) -> str:
    return f"{value:.2f}".rstrip("0").rstrip(".")


Series = list[tuple[float, dict[str, float]]]


def counter_at(series: Series, key: str, t: float) -> float | None:
    """The counter at time t, interpolated between the readings around it.

    Readings come about once a second, not on the second, so a second's growth is taken between
    interpolated values at its edges. Before the first reading, the counter is at that reading.
    """
    readings = [(rt, v[key]) for rt, v in series if key in v]
    if not readings or t > readings[-1][0]:
        return None
    if t <= readings[0][0]:
        return readings[0][1]
    for (t0, v0), (t1, v1) in zip(readings, readings[1:]):
        if t0 <= t <= t1:
            return v0 + (v1 - v0) * (t - t0) / (t1 - t0) if t1 > t0 else v1
    return None


def counter_delta(series: Series, key: str, lo: float, hi: float) -> float | None:
    """The counter's growth from lo to hi."""
    before, after = counter_at(series, key, lo), counter_at(series, key, hi)
    if before is None or after is None:
        return None
    return max(0.0, after - before)  # a counter that went back was reset


def intervals(phases: list[Phase], interval: float) -> list[tuple[float, float]]:
    """The run cut into (lo, hi] spans of `interval` seconds; a last partial one is left out."""
    end = phases[-1].start + phases[-1].seconds
    return [(k * interval, (k + 1) * interval) for k in range(int(end / interval + 1e-9))]


def timeline(transport: str, phases: list[Phase], out: ChokeOutput, base_rtt_ms: float,
             queue_ms: float | None = None, interval: float = 1.0) -> list[dict]:
    """One row per `interval` seconds of the run, labelled with its start; an empty cell where that
    interval has no measurement."""
    rows = []
    for lo, hi in intervals(phases, interval):
        phase = next((p for p in phases if p.start <= lo < p.start + p.seconds), phases[-1])
        rates = [mib for t, mib in out.samples if lo < t <= hi]
        delays = queue_delays(out.pings, base_rtt_ms, lo, hi)
        row = {field_name: "" for field_name in CSV_FIELDS}
        row.update(transport=transport, second=number(lo), link_mib_s=number(link_mib_s(phase.rate_mbit)),
                   pings=len(delays))  # replies received; ping sends 5 a second
        if queue_ms:
            row["queue_limit_kib"] = number(phase.rate_mbit * 1e6 / 8 * queue_ms / 1000 / 1024)
        if rates:
            row["rate_mib_s"] = number(statistics.fmean(rates))
        if delays:
            row["queue_delay_ms"] = number(statistics.median(delays))
            row["queue_delay_max_ms"] = number(max(delays))
        for column, (kind, key, scale) in COUNTERS.items():
            delta = counter_delta(out.stats.get(kind, []), key, lo, hi)
            if delta is not None and column in PER_SECOND:
                row[column] = number(delta * scale / (hi - lo))
            elif delta is not None:
                row[column] = str(round(delta))
        for column, (kind, key, scale) in GAUGES.items():
            values = [v[key] for t, v in out.stats.get(kind, []) if lo < t <= hi and key in v]
            if values:
                row[column] = number(max(values) * scale)
        rows.append(row)
    return rows


def write_csv(path: Path, rows: list[dict]) -> None:
    with path.open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=CSV_FIELDS)
        writer.writeheader()
        writer.writerows(rows)


def run_choke(args: argparse.Namespace, transports: list[str],
              name: str) -> tuple[list[Phase], ChokeOutput, float] | None:
    """One choke run with a transfer per entry of transports, all at once through the bottleneck.

    Prints the run's heading, and why it failed. A run where only some transfers failed still has the
    others' output; ChokeOutput.failed names the ones that did."""
    phases = [Phase(rate, secs) for rate, secs in CHOKE_SCHEDULES[args.choke]]
    t = 0.0
    for phase in phases:
        phase.start = t
        t += phase.seconds
    # A CSV row needs at least one sample per interval.
    sample_ms = min(SAMPLE_MS[args.choke], round(args.csv_interval * 1000)) if args.csv else SAMPLE_MS[args.choke]
    benchmark_cmds = [[str(args.benchmark), "--transport", transport, "--seconds", str(int(t)),
                       "--sample-ms", str(sample_ms)] for transport in transports]
    # A CSV row shorter than a second needs counters read at least once in it.
    stats_interval = min(1.0, args.csv_interval) if args.csv else 1.0
    script = container_script(benchmark_cmds[0], args.rtt_ms, phases, None, args.mtu, queue_ms=args.queue_ms,
                              alongside=benchmark_cmds[1:], stats_interval=stats_interval)
    proc = run_in_container(script, args.image)

    out = parse_choke_output(proc.stdout)
    base_rtt_ms = out.base_rtt_ms if out.base_rtt_ms is not None else args.rtt_ms
    if proc.returncode != 0 or out.start is None:
        sys.stderr.write(proc.stdout + proc.stderr)
        print(f"{name}: benchmark failed (exit {proc.returncode})")
        if out.start is None or not out.failed:
            return None

    queue = f"{args.queue_ms:g} ms queue" if args.queue_ms else f"{NETEM_LIMIT}-packet queue"
    print(f"{name}: choke {args.choke}, RTT {args.rtt_ms:g} ms (measured {base_rtt_ms:.1f} ms), {queue}")
    return phases, out, base_rtt_ms


def choke(args: argparse.Namespace, transport: str) -> tuple[bool, list[dict]]:
    run = run_choke(args, [transport], transport)
    if run is None:
        return False, []
    phases, out, base_rtt_ms = run
    if out.failed:
        return False, []

    results = evaluate(transport, phases, SETTLE_SECONDS[args.choke], out.samples, out.pings, base_rtt_ms)
    print("  phase  link_mbit  link_MiB/s  rate_MiB/s  min_sample  queue_delay_ms  result")
    for i, r in enumerate(results):
        link_mib = link_mib_s(r.phase.rate_mbit)
        delay = f"{r.queue_delay_ms:.0f}" if r.queue_delay_ms is not None else "-"
        verdict = "ok" if not r.failures else "FAIL: " + "; ".join(r.failures)
        print(f"  {i:5}  {r.phase.rate_mbit:9g}  {link_mib:10.2f}  {r.rate_mib:10.2f}  "
              f"{r.min_sample_mib:10.2f}  {delay:>14}  {verdict}")
    if args.verbose:
        print("\n".join(out.other))
    return all(not r.failures for r in results), timeline(transport, phases, out, base_rtt_ms, args.queue_ms,
                                                          args.csv_interval)


def total_rate(flows: dict[int, list[tuple[float, float]]], lo: float, hi: float) -> float:
    """The transfers' rates over (lo, hi], each one's mean, added up."""
    return sum(statistics.fmean(rates) for samples in flows.values()
               if (rates := [mib for t, mib in samples if lo < t <= hi]))


SHARED_CSV_FIELDS = ["second", "link_mbit", "tcp_mib_s", "utp_mib_s", "utp_sending", "queue_delay_ms"]


def shared_timeline(phases: list[Phase], out: ChokeOutput, base_rtt_ms: float,
                    interval: float = 1.0) -> list[dict[str, object]]:
    """One row per `interval` seconds of a shared run, labelled with its start: the link's rate, the TCP
    and total µTP rate, how many µTP transfers sent, and the median queueing delay ("" without a ping)."""
    utp = out.flows.get("utp", {})
    rows = []
    for lo, hi in intervals(phases, interval):
        delays = queue_delays(out.pings, base_rtt_ms, lo, hi)
        rows.append({
            "second": number(lo),
            "link_mbit": next(p.rate_mbit for p in phases if lo < p.start + p.seconds),
            "tcp_mib_s": round(total_rate(out.flows.get("tcp", {}), lo, hi), 3),
            "utp_mib_s": round(total_rate(utp, lo, hi), 3),
            "utp_sending": sum(1 for samples in utp.values() if any(lo < t <= hi and mib > 0 for t, mib in samples)),
            "queue_delay_ms": round(statistics.median(delays)) if delays else "",
        })
    return rows


def shared_choke(args: argparse.Namespace) -> bool:
    """--utp-connections N [--tcp-alongside]: how the transfers share each phase's link."""
    transports = ["utp"] * args.utp_connections + (["tcp"] if args.tcp_alongside else [])
    name = f"{args.utp_connections} utp" + (" + 1 tcp" if args.tcp_alongside else "")
    run = run_choke(args, transports, name)
    if run is None:
        return False
    phases, out, base_rtt_ms = run

    settle = SETTLE_SECONDS[args.choke]
    print("  phase  link_mbit  link_MiB/s  tcp_MiB/s  utp_MiB/s  utp_flows  queue_delay_ms")
    for i, phase in enumerate(phases):
        lo, hi = phase.start + settle, phase.start + phase.seconds
        tcp = f"{total_rate(out.flows.get('tcp', {}), lo, hi):9.2f}" if args.tcp_alongside else f"{'-':>9}"
        utp = out.flows.get("utp", {})
        # a µTP transfer without a sample in the phase sent nothing
        sending = sum(1 for samples in utp.values() if any(lo < t <= hi and mib > 0 for t, mib in samples))
        delays = queue_delays(out.pings, base_rtt_ms, lo, hi)
        delay = f"{statistics.median(delays):.0f}" if delays else "-"
        print(f"  {i:5}  {phase.rate_mbit:9g}  {link_mib_s(phase.rate_mbit):10.2f}  {tcp}  "
              f"{total_rate(utp, lo, hi):9.2f}  {sending:4}/{args.utp_connections:<4}  {delay:>14}")
    if args.csv:
        with args.csv.open("w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=SHARED_CSV_FIELDS)
            writer.writeheader()
            writer.writerows(shared_timeline(phases, out, base_rtt_ms, args.csv_interval))
    for i, status in sorted(out.failed.items()):
        samples = out.flows.get(transports[i], {}).get(i, [])
        last = f"last sample at {samples[-1][0]:.1f} s" if samples else "no samples"
        print(f"  FAIL: transfer {i} ({transports[i]}) exited {status}, {last}")
    if args.verbose:
        print("\n".join(out.other))
    return not out.failed


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("benchmark", type=Path, help="host-built transport-benchmark")
    parser.add_argument("--rtt-ms", type=float, default=10.0)
    parser.add_argument("--mtu", type=int, default=1500,
                        help="loopback MTU (loopback's own is 65536, far above any internet path)")
    parser.add_argument("--loss-percent", type=float, default=0.0,
                        help="drop this share of packets each way, for loss recovery (not with --choke)")
    parser.add_argument("--reorder-percent", type=float, default=0.0,
                        help="send this share of packets undelayed, ahead of the queue (not with --choke "
                             "or --queue-ms)")
    parser.add_argument("--perf", action="store_true",
                        help="print a CPU profile of the run (not with --choke)")
    parser.add_argument("--rate-mbit", type=float, help="fixed bottleneck rate (not with --choke)")
    parser.add_argument("--queue-ms", type=float,
                        help="size the bottleneck queue to this many ms at the link rate, so a full queue "
                             "drops packets (default: 1000 packets); needs --rate-mbit or --choke")
    parser.add_argument("--choke", choices=sorted(CHOKE_SCHEDULES),
                        help="step the bottleneck rate during a transfer")
    parser.add_argument("--transport", choices=["utp", "tcp", "both"],
                        help="with --choke, default utp; otherwise passed to the benchmark")
    parser.add_argument("--utp-connections", type=int, default=1, metavar="N",
                        help="with --choke: run N µTP transfers at once through the bottleneck")
    parser.add_argument("--tcp-alongside", action="store_true",
                        help="with --choke: run a TCP transfer next to the µTP ones")
    parser.add_argument("--csv", type=Path, help="with --choke: write the run second by second (see --csv-interval) to this file")
    parser.add_argument("--csv-interval", type=float, default=1.0, metavar="S",
                        help="with --csv: seconds per row, at least 0.1 (default 1); pings are 0.2 s apart, so "
                             "shorter rows can have no queueing delay")
    parser.add_argument("--image", default=DEFAULT_IMAGE, help="any image with sh and chroot")
    parser.add_argument("-v", "--verbose", action="store_true")
    argv = sys.argv[1:]
    extra = argv[argv.index("--") + 1:] if "--" in argv else []
    args = parser.parse_args(argv[:argv.index("--")] if "--" in argv else argv)
    args.benchmark = args.benchmark.resolve()
    if args.benchmark.is_relative_to("/tmp"):
        parser.error("the benchmark can't be under /tmp: the container mounts its own /tmp over the host's")

    if args.csv and not args.choke:
        parser.error("--csv needs --choke")
    if args.csv_interval != 1.0 and not args.csv:
        parser.error("--csv-interval needs --csv")
    if args.csv_interval < 0.1:
        parser.error("--csv-interval: at least 0.1 s")
    if (args.utp_connections != 1 or args.tcp_alongside) and not args.choke:
        parser.error("--utp-connections and --tcp-alongside need --choke")
    if args.queue_ms and not (args.rate_mbit or args.choke):
        parser.error("--queue-ms needs --rate-mbit or --choke: without a rate there is no queue")
    if args.reorder_percent and args.queue_ms:
        parser.error("--reorder-percent can't be combined with --queue-ms")
    if args.choke:
        if args.rate_mbit or args.loss_percent or args.reorder_percent or args.perf or extra:
            parser.error("--choke sets the rate and the benchmark arguments itself")
        if args.utp_connections < 1:
            parser.error("--utp-connections needs at least 1")
        if args.utp_connections > 1 or args.tcp_alongside:
            if args.transport:
                parser.error("--utp-connections and --tcp-alongside choose the transports")
            return 0 if shared_choke(args) else 1
        transport = args.transport or "utp"
        transports = ["tcp", "utp"] if transport == "both" else [transport]
        runs = [choke(args, t) for t in transports]
        if args.csv:
            write_csv(args.csv, [row for _, rows in runs for row in rows])
        return 0 if all(ok for ok, _ in runs) else 1

    if args.transport:
        if "--transport" in extra:
            parser.error("--transport given twice: before and after --")
        extra = ["--transport", args.transport, *extra]
    script = container_script([str(args.benchmark), *extra], args.rtt_ms, None, args.rate_mbit, args.mtu,
                              args.loss_percent, args.perf, args.queue_ms, args.reorder_percent)
    proc = run_in_container(script, args.image, args.perf)
    sys.stdout.write(proc.stdout)
    sys.stderr.write(proc.stderr)
    return proc.returncode


if __name__ == "__main__":
    sys.exit(main())
