"""Run one swarm: leechers download one torrent from a single seed, or
Retransmission's daemon downloads it from libtorrent seeds.

Overview
--------
In the upload direction, the seed under test is Retransmission's daemon,
which this script starts, or libtorrent in the baseline-seed container. Each
leecher is peer/peer.py (libtorrent) or swarm_leecher.py (our daemon) in a
container of its own. In the download
direction, the daemon downloads from seeds that are peer/peer.py, one
container each, all serving one read-only copy of the payload.

Before any of them start, this script runs once with --setup in a container
of its own: it generates a deterministic payload, in the library for the
upload direction and in the seeds' copy for the download direction, and
makes a torrent with no tracker. The run then coordinates through files in
--results; peer/peer.py lists them. Once the seed serves, this script writes
seed.json, the starting line; once the seeds serve, it writes downloader.json
instead, and each seed connects to the daemon.

Peers reach each other through those files alone, so every byte must come
from a peer under test. An upload run fails when a leecher reports a hash
failure or a download limit other than --leecher-download-mbit, has not
finished by the timeout, or saw a peer other than the seed;
when the daemon exits early; or when the seed uploaded less than leechers x
payload (99.9% of it for libtorrent). A download run fails when the daemon
has not finished by the timeout, discarded a piece that failed its hash
check, or had a peer other than the seeds; when a forced verify afterwards
finds a piece missing or bad; when a seed reports an error or saw a peer
other than the daemon; or when the seeds uploaded less than 99.9% of the
payload between them. Either fails when --transport is tcp or utp and any
peer, or our daemon, had a connection over the other transport; or when
--transport is utp or both and our daemon logs that it has no source address.

For µTP, this script first gives our daemon's container an on-link default
route: see add_default_route.

Usage
-----
Start it through run-swarm.sh, which also runs the setup and starts the leechers:
    bash tools/profiling/swarm/run-swarm.sh
    python3 tools/profiling/swarm/swarm_benchmark.py --help

Requires Python 3.11+, Linux, and the daemon image's retransmission-daemon and
retransmission-create. Imports benchmark.py's helpers; no third-party modules.

Outputs
-------
In --results: metrics.json (written only after every check passes),
report.txt, transfer.jsonl (the daemon's or the baseline seed's state during
the transfer, and for our daemon the round trip of each session_stats call),
seed.log or leech.log, create.log, setup.json, seed.csv or leech.csv with
block profiling, and failure.txt when a run fails. Leecher reports stay in
peers/, and seed reports in seeds/, either way.
"""

import argparse
import base64
from contextlib import ExitStack
import ctypes
from datetime import datetime, timezone
import json
import math
import mmap
import os
from pathlib import Path
import platform
import random
import resource
import signal
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time

# benchmark.py and filesystem_benchmark.py are one directory up.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import cgroup_v2
from benchmark import (RPC_TIMEOUT_SECONDS, complete, is_complete, process_cpu, start_daemon, thread_cpu,
                       thread_cpu_delta, thread_report, thread_roles, torrent_state, wait_for)
from filesystem_benchmark import filesystem_info
from report import summarize

LIBC = ctypes.CDLL(None, use_errno=True)
# mincore(2) sets the low bit of a page's byte when the page is resident.
RESIDENT = bytes(byte & 1 for byte in range(256))
MIB = 1024 * 1024
GIB = 1024 * MIB
PEER_PORT = 51413
RPC_PORT = 19091
POLL_SECONDS = 0.1
# The daemon's default per-torrent peer limit.
MAX_PEERS = 50
MAX_FILES = 10000
# The daemon's open-file limit, tr_open_files::MaxOpenFiles: it closes a file once more than this many are open,
# or once the file completes.
DAEMON_OPEN_FILES = 64
# libtorrent's own upload counter can fall a little short of what the
# leechers received: it has missed up to 61 blocks in 16 GiB. Our seed's
# counter gets no margin. A leecher with a peer other than the seed fails the
# peer check whatever the shortfall.
LIBTORRENT_UPLOAD_TOLERANCE = 0.001
# How long to wait for a leecher's report past its timeout, and for the
# baseline seed's final totals once the run is over.
REPORT_GRACE_SECONDS = 15
DISK_COUNTERS = ("blocks_read", "blocks_written", "hashes_from_buffers", "hashes_from_disk", "read_runs",
                 "write_runs")
PEER_TRANSPORTS = ("tcp", "utp", "both")
# What our daemon logs when it cannot route to a public address, after which it sends no UDP to other hosts.
SOURCE_ADDRESS_ERROR = "Couldn't obtain source address"
# What our daemon logs once its session has started, after it looks for its source address.
SESSION_STARTED = "Loading settings from"
# swarm_shim.c's struct counters, in order.
SHIM_COUNTER_NAMES = ("syncs", "sync_nanoseconds", "paced_writes", "paced_bytes", "pace_wait_nanoseconds",
                      "delayed_calls", "delay_nanoseconds")
SHIM_COUNTERS = struct.Struct(f"={len(SHIM_COUNTER_NAMES)}Q")
# /proc/<pid>/status lines, which give kB, and their names in the metrics.
MEMORY_FIELDS = {"VmHWM": "vm_hwm_bytes", "VmRSS": "rss_bytes", "RssAnon": "rss_anon_bytes",
                 "RssFile": "rss_file_bytes", "RssShmem": "rss_shmem_bytes"}


class RunFailed(Exception):
    pass


class Shim:
    """swarm_shim.c in the daemon: loaded only when a setting asks for it."""

    def __init__(self, library, counters_directory, sync_on_close=False, write_pace_mib_per_second=0, io_delay_ms=0,
                 data_directory=None):
        """data_directory: where the torrent's files are, the only files that pacing and delays apply to."""
        self.library = library
        settings = {}
        if sync_on_close:
            settings["SWARM_SHIM_SYNC_ON_CLOSE"] = "1"
        if write_pace_mib_per_second > 0:
            settings["SWARM_SHIM_WRITE_PACE_BYTES_PER_SECOND"] = str(round(write_pace_mib_per_second * MIB))
        if io_delay_ms > 0:
            settings["SWARM_SHIM_IO_DELAY_NANOSECONDS"] = str(round(io_delay_ms * 1_000_000))
        self.counters = None
        self.env = {}
        if settings:
            self.counters = counters_directory / "shim.counters"
            self.env = {"LD_PRELOAD": str(library), "SWARM_SHIM_COUNTERS": str(self.counters), **settings}
            if data_directory is not None:
                self.env["SWARM_SHIM_DIRECTORY"] = str(data_directory)

    @property
    def wanted(self):
        return self.counters is not None

    def check(self, pid, maps=None):
        """Fail unless the daemon has the shim mapped exactly when a setting asks for it."""
        loaded = str(self.library) in Path(maps or f"/proc/{pid}/maps").read_text()
        if loaded != self.wanted:
            raise RuntimeError(f"The daemon {'lacks' if self.wanted else 'has'} {self.library}")
        return loaded

    def read(self):
        if not self.wanted:
            return None
        counts = {}
        for name, value in zip(SHIM_COUNTER_NAMES, SHIM_COUNTERS.unpack(self.counters.read_bytes())):
            if name.endswith("_nanoseconds"):
                name, value = name.removesuffix("_nanoseconds") + "_seconds", value / 1e9
            counts[name] = value
        return counts


def shim_delta(before, after):
    return None if before is None else {key: after[key] - before[key] for key in before}


class Refused(Exception):
    """The command line asked for something the benchmark does not do."""


class Interrupted(Exception):
    pass


def write_json(path, value):
    path = Path(path)
    temporary = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    os.replace(temporary, path)


def finish(results):
    """Tell every peer the run is over. From here on, a stop request cannot cut short the cleanup."""
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    (results / "done").touch()


def payload_layout(size_bytes, files):
    """Each file's path, relative to the payload's directory, and length.

    One file is a single-file torrent. More are a directory of files whose
    lengths differ by at most a byte.
    """
    if files == 1:
        return [("payload.bin", size_bytes)]
    length, longer = divmod(size_bytes, files)
    width = len(str(files - 1))
    return [(f"payload/file-{index:0{width}d}.bin", length + (index < longer)) for index in range(files)]


def generate_payload(content_root, size_mib, files=1):
    """Deterministic: the same bytes in the same order, however many files hold them. Returns the files."""
    rng = random.Random(0)
    pending = memoryview(b"")
    paths = []
    for relative, length in payload_layout(size_mib * MIB, files):
        path = content_root / relative
        path.parent.mkdir(exist_ok=True)
        with path.open("wb") as stream:
            while length:
                if not pending:
                    pending = memoryview(rng.randbytes(MIB))
                chunk = pending[:length]
                stream.write(chunk)
                pending = pending[len(chunk):]
                length -= len(chunk)
        paths.append(path)
    # Backdate mtime so Transmission's fast-seed check (mtime < date_added)
    # never falls back to a full verify when setup and torrent-add share a second.
    mtime = time.time() - 10
    for path in paths:
        os.utime(path, (mtime, mtime))
    # One syncfs(2) rather than an fsync(2), and a journal commit, per file.
    descriptor = os.open(content_root, os.O_RDONLY)
    try:
        if LIBC.syncfs(descriptor):
            raise OSError(ctypes.get_errno(), f"syncfs failed on {content_root}")
    finally:
        os.close(descriptor)
    return paths


def resident_bytes(path):
    """Bytes of the file in the page cache, from mincore(2); 0 for a file that does not exist."""
    try:
        size = path.stat().st_size
    except FileNotFoundError:
        return 0
    pages = (size + mmap.PAGESIZE - 1) // mmap.PAGESIZE
    if pages == 0:
        return 0
    vector = (ctypes.c_ubyte * pages)()
    # A private mapping exposes a writable buffer for ctypes and touches no page.
    with path.open("rb") as stream, mmap.mmap(stream.fileno(), size, access=mmap.ACCESS_COPY) as mapped:
        start = ctypes.c_char.from_buffer(mapped)
        try:
            if LIBC.mincore(ctypes.c_void_p(ctypes.addressof(start)), ctypes.c_size_t(size), vector):
                raise OSError(ctypes.get_errno(), f"mincore failed on {path}")
        finally:
            del start
    return min(size, bytes(vector).translate(RESIDENT).count(1) * mmap.PAGESIZE)


def evict(paths):
    """Drop the payload's pages from the page cache, so the first read of each block goes to the disk."""
    before = sum(resident_bytes(path) for path in paths)
    for path in paths:
        descriptor = os.open(path, os.O_RDONLY)
        try:
            os.posix_fadvise(descriptor, 0, 0, os.POSIX_FADV_DONTNEED)
        finally:
            os.close(descriptor)
    # The kernel skips pages that are dirty or mapped, and some filesystems ignore the advice.
    if after := sum(resident_bytes(path) for path in paths):
        raise RuntimeError(f"Evicting the cache left {after} bytes of the payload in the page cache")
    return {"done": True, "resident_bytes_before": before}


def snapshot():
    """The container's cgroup counters, and the orchestrator's own CPU time."""
    times = os.times()
    return {"cgroup": cgroup_v2.counters(), "orchestrator_cpu_seconds": times.user + times.system}


def transfer_window(before, seconds, device):
    """What the daemon's container did since `before`, and the orchestrator's share of it.

    The orchestrator shares the container, so its CPU time and memory count
    against the container's limits too.
    """
    after = snapshot()
    return {"container": cgroup_v2.delta(before["cgroup"], after["cgroup"], seconds, device),
            "orchestrator": {"cpu_seconds": after["orchestrator_cpu_seconds"] - before["orchestrator_cpu_seconds"],
                             "max_rss_bytes": resource.getrusage(resource.RUSAGE_SELF).ru_maxrss * 1024}}


def memory_available(meminfo=Path("/proc/meminfo")):
    for line in meminfo.read_text().splitlines():
        if line.startswith("MemAvailable:"):
            return int(line.split()[1]) * 1024
    raise RuntimeError("MemAvailable missing from /proc/meminfo")


def ram_copies(direction, leechers, storage):
    """Every leecher keeps a RAM-backed copy, so do the seeds between them, and so does a tmpfs library."""
    return (1 if direction == "download" else leechers) + (1 if storage == "tmpfs" else 0)


def check_room(copies, size_bytes, available, free_space):
    """free_space: free bytes in each place that will hold a copy of the payload, by name."""
    needed = copies * size_bytes * 1.1
    if available < needed:
        raise RuntimeError(f"{copies} copies of the payload need {needed / MIB:.0f} MiB of RAM; "
                           f"{available / MIB:.0f} MiB is available. Reduce LEECHERS or SIZE_MIB")
    for place, free in free_space.items():
        if free < size_bytes:
            raise RuntimeError(f"The {place} has {free / MIB:.1f} MiB free; the payload needs {size_bytes / MIB:.1f}")


def make_torrent(create, payload, piece_size_kib, output, timeout):
    """A torrent with no tracker. retransmission-create refuses a private one without a tracker."""
    torrent = output / "payload.torrent"
    # Seeds read the torrent as soon as it appears.
    temporary = torrent.with_name(f".{torrent.name}.{os.getpid()}.tmp")
    with (output / "create.log").open("w") as log:
        subprocess.run([str(create), "--piecesize", str(piece_size_kib), "--outfile", str(temporary), str(payload)],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=timeout,
                       env={key: value for key, value in os.environ.items() if key != "TR_PROFILE_OUTPUT"})
    os.replace(temporary, torrent)
    return torrent


def read_json(path):
    try:
        return json.loads(path.read_text())
    except FileNotFoundError:
        return None


def read_reports(directory):
    return [json.loads(path.read_text()) for path in sorted(directory.glob("*.json"))]


def wait_for_reports(directory, count, timeout, label, ready=lambda report: True):
    """Every report in the directory once `count` of them are ready."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        reports = read_reports(directory)
        for report in reports:
            if report.get("error"):
                raise RuntimeError(f"{report['name']}: {report['error']}")
        if len(reports) >= count and all(ready(report) for report in reports):
            return reports
        time.sleep(POLL_SECONDS)
    raise TimeoutError(f"Timed out after {timeout}s waiting for {label}")


def percentile(values, q):
    """Nearest-rank percentile."""
    ordered = sorted(values)
    return ordered[max(0, math.ceil(q / 100 * len(ordered)) - 1)]


def round_trips(milliseconds):
    if not milliseconds:
        return {"count": 0, "p50_ms": None, "p99_ms": None, "max_ms": None}
    return {"count": len(milliseconds), "p50_ms": percentile(milliseconds, 50),
            "p99_ms": percentile(milliseconds, 99), "max_ms": max(milliseconds)}


def bytes_at(samples, wall):
    """A leecher's payload bytes at a wall-clock time, interpolated between its samples."""
    previous = {"time": -math.inf, "payload_bytes": 0}
    for sample in samples:
        if sample["time"] >= wall:
            if previous["time"] == -math.inf:
                return 0 if sample["time"] > wall else sample["payload_bytes"]
            share = (wall - previous["time"]) / (sample["time"] - previous["time"])
            return previous["payload_bytes"] + share * (sample["payload_bytes"] - previous["payload_bytes"])
        previous = sample
    return previous["payload_bytes"]


def spread(values):
    return {"first": min(values), "median": statistics.median(values), "last": max(values),
            "spread": max(values) - min(values)}


def aggregate(reports, starting_line):
    """Per-leecher rows, and the swarm as a whole; times are seconds since the starting line."""
    rows = []
    for report in sorted(reports, key=lambda report: report["name"]):
        times = report.get("times", {})
        since = {event: times[event] - starting_line if event in times else None
                 for event in ("connected", "first_byte", "finished")}
        rows.append({"name": report["name"], "outcome": report.get("outcome"),
                     "connected_seconds": since["connected"], "first_byte_seconds": since["first_byte"],
                     "finished_seconds": since["finished"], "durations": report.get("seconds"),
                     **{key: report.get(key) for key in ("payload_bytes", "total_bytes", "done_bytes", "failed_bytes",
                                                         "redundant_bytes", "mib_per_second", "hash_failures",
                                                         "peers", "encryption", "connections", "cpu",
                                                         "sequential", "piece_order_displacement",
                                                         "download_limit_bytes_per_second")}})
    swarm = {"reported": len(rows), "finished": sum(row["finished_seconds"] is not None for row in rows)}
    if rows and swarm["finished"] == len(rows):
        last = max(row["finished_seconds"] for row in rows)
        payload = sum(row["payload_bytes"] for row in rows)
        last_first_byte = max(row["first_byte_seconds"] for row in rows)
        window = last - last_first_byte
        after = sum(report["payload_bytes"] - bytes_at(report.get("samples", []), starting_line + last_first_byte)
                    for report in reports)
        swarm.update({
            "last_finish_seconds": last,
            "payload_bytes": payload,
            "mib_per_second": payload / last / MIB if last > 0 else None,
            "after_last_first_byte": {"start_seconds": last_first_byte, "seconds": window, "payload_bytes": after,
                                      "mib_per_second": after / window / MIB if window >= 1 else None},
            "first_byte_seconds": spread([row["first_byte_seconds"] for row in rows]),
            "finished_seconds": spread([row["finished_seconds"] for row in rows]),
        })
    return {"leechers": rows, "swarm": swarm}


def check_run(reports, leechers, size_bytes, seed_address, seed_uploaded, tolerance):
    problems = []
    if len(reports) < leechers:
        problems.append(f"{leechers - len(reports)} of {leechers} leechers did not report")
    for report in sorted(reports, key=lambda report: report["name"]):
        name = report["name"]
        if report.get("error"):
            problems.append(f"{name}: {report['error']}")
        if report.get("hash_failures"):
            problems.append(f"{name}: {report['hash_failures']} hash failures")
        if report.get("outcome") != "finished":
            problems.append(f"{name}: did not finish ({report.get('outcome')}), "
                            f"{report.get('done_bytes', 0)} of {size_bytes} bytes")
        others = [peer for peer in report.get("peers", []) if peer.rpartition(":")[0] != seed_address]
        if others:
            problems.append(f"{name}: had peers other than the seed {seed_address}: {', '.join(others)}")
    if seed_uploaded is None or seed_uploaded < leechers * size_bytes * (1 - tolerance):
        problems.append(f"The seed uploaded {seed_uploaded} bytes, less than {1 - tolerance:.1%} "
                        f"of {leechers} x {size_bytes}")
    return problems


def daemon_connections(rpc_peers):
    """(peer, transport, incoming) of each peer in our daemon's torrent_get, as peer/peer.py records libtorrent's."""
    return {(f"{peer['address']}:{peer['port']}", "utp" if peer["is_utp"] else "tcp", peer["is_incoming"])
            for peer in rpc_peers}


def connection_rows(seen):
    return [{"peer": peer, "transport": transport, "incoming": incoming}
            for peer, transport, incoming in sorted(seen)]


def transport_counts(connections):
    """How many connections used each transport."""
    return {transport: sum(row["transport"] == transport for row in connections) for transport in ("tcp", "utp")}


def transport_problems(setting, sides):
    """sides: (label, connections) pairs. With tcp or utp, any connection over the other transport is a problem."""
    if setting == "both":
        return []
    problems = []
    for label, connections in sides:
        if wrong := [row["peer"] for row in connections if row["transport"] != setting]:
            problems.append(f"{label}: connections not over {setting}: {', '.join(wrong)}")
    return problems


def daemon_transports(rpc, utp, route=None):
    """What our daemon reports it allows; with µTP on, the UDP buffers the kernel lets it have and the interface of
    the default route that add_default_route gave it."""
    enabled = rpc.call("session_get", fields=["tcp_enabled", "utp_enabled"])
    if utp and not enabled.get("utp_enabled"):
        raise RuntimeError("The daemon does not allow µTP; was it built with ENABLE_UTP?")
    transports = {"tcp_enabled": enabled.get("tcp_enabled"), "utp_enabled": enabled.get("utp_enabled")}
    if utp:
        transports["udp_buffer_max_bytes"] = udp_buffer_max()
        transports["added_default_route"] = route
    return transports


def ipv4_routes(path=Path("/proc/net/route")):
    """(interface, destination) of each IPv4 route in this network namespace."""
    rows = [line.split() for line in path.read_text().splitlines()[1:]]
    # The kernel prints each address as a native-endian number.
    return [(row[0], socket.inet_ntoa(struct.pack("=I", int(row[1], 16)))) for row in rows]


def add_default_route(helper, routes=Path("/proc/net/route")):
    """Gives this container an on-link IPv4 default route through its one interface, which it returns.

    Our daemon sends no UDP, and so no µTP, to another host until it has a source address, which it finds by
    routing to a public address. With every address on the link, that routing succeeds, and packets for outside
    addresses go nowhere: no host on the internal swarm network answers for them.
    """
    table = ipv4_routes(routes)
    if any(destination == "0.0.0.0" for _, destination in table):
        raise RuntimeError("The daemon's container already has a default route; the swarm network must be internal")
    if len(interfaces := sorted({interface for interface, _ in table})) != 1:
        raise RuntimeError(f"The daemon's container should have one network interface, not {interfaces}")
    try:
        subprocess.run([str(helper), interfaces[0]], check=True, capture_output=True, text=True)
    except (OSError, subprocess.CalledProcessError) as error:
        detail = error.strerror if isinstance(error, OSError) else error.stderr.strip()
        raise RuntimeError(f"{helper} could not add a default route through {interfaces[0]}: {detail}. "
                           "It needs CAP_NET_ADMIN in the daemon's container, which run-swarm.sh adds for µTP "
                           "runs") from error
    if (interfaces[0], "0.0.0.0") not in ipv4_routes(routes):
        raise RuntimeError(f"{helper} succeeded, but the daemon's container has no default route")
    return interfaces[0]


def add_delay(tc, rtt_ms, routes=Path("/proc/net/route")):
    """Delays all that this container sends to the swarm network by rtt_ms, which adds that to each round trip.

    The queue's limit is far above what is in flight, so netem delays and never drops.
    """
    if len(interfaces := sorted({interface for interface, _ in ipv4_routes(routes)})) != 1:
        raise RuntimeError(f"The daemon's container should have one network interface, not {interfaces}")
    command = [str(tc), "qdisc", "add", "dev", interfaces[0], "root", "netem", "delay", f"{rtt_ms:g}ms", "limit",
               "100000"]
    try:
        subprocess.run(command, check=True, capture_output=True, text=True)
    except (OSError, subprocess.CalledProcessError) as error:
        detail = error.strerror if isinstance(error, OSError) else error.stderr.strip()
        raise RuntimeError(f"{tc} could not add the delay to {interfaces[0]}: {detail}. It needs CAP_NET_ADMIN in "
                           "the daemon's container, which run-swarm.sh adds for RTT_MS, and the kernel's netem") from error


def check_source_address(log, process):
    """Stops the run if our daemon has no source address."""
    # The daemon writes what it logs once a second.
    wait_for(lambda: SESSION_STARTED in log.read_text(errors="replace"), RPC_TIMEOUT_SECONDS,
             f"\"{SESSION_STARTED}\" in {log.name}", process)
    if problems := source_address_problems(log):
        raise RunFailed("\n".join(problems))


def source_address_problems(log):
    """Our daemon's log line saying that it has no source address, with which it sends no µTP."""
    if SOURCE_ADDRESS_ERROR in log.read_text(errors="replace"):
        return [f"Our daemon has no source address, so it sends no µTP: {log.name} has \"{SOURCE_ADDRESS_ERROR}\""]
    return []


def udp_buffer_max(proc=Path("/proc/sys/net/core")):
    """The kernel's caps on socket buffers, or None where this network namespace cannot read one.

    Our daemon's one UDP socket carries every µTP connection; it asks for 4 MiB to receive and 1 MiB to send, and
    gets no more than these.
    """
    def read(name):
        try:
            return int((proc / name).read_text())
        except FileNotFoundError:
            return None
    return {"receive": read("rmem_max"), "send": read("wmem_max")}


def transport_line(counts, sides):
    return "Connections by transport: " + "; ".join(
        f"{side} " + ", ".join(f"{transport} {counts[side][transport]}" for transport in ("tcp", "utp"))
        for side in sides)


# libtorrent holds a rate limit as an int of bytes per second, and takes a larger one as 0, no limit.
LIBTORRENT_RATE_LIMIT_MAX = 2**31 - 1


def rate_limit(mbit):
    """Megabits per second as libtorrent's bytes per second, as peer/peer.py converts them; 0 is no limit."""
    return round(mbit * 1_000_000 / 8)


def expected_upload_limits(seeds, mbit, fast_mbit):
    """Each seed's upload limit, sorted: one seed has the fast limit when there is one."""
    limits = [rate_limit(mbit)] * seeds
    if fast_mbit is not None:
        limits[0] = rate_limit(fast_mbit)
    return sorted(limits)


def download_limit_problems(rows, mbit):
    """Leechers whose reported download limit differs from mbit's."""
    expected = rate_limit(mbit)
    return [f"{row['name']}: download limit {limit} bytes per second; the settings ask for {expected}"
            for row in rows if (limit := row["download_limit_bytes_per_second"]) not in (None, expected)]


def seed_rows(seeds, size_bytes, seconds):
    """Each seed's share of the download, and its MiB/s over `seconds`, if that is a second or more."""
    return [{"name": seed["name"], "address": seed["address"],
             "upload_limit_bytes_per_second": seed["upload_limit_bytes_per_second"],
             "uploaded_payload_bytes": seed["uploaded_payload_bytes"],
             "share_of_payload": seed["uploaded_payload_bytes"] / size_bytes,
             "mib_per_second": seed["uploaded_payload_bytes"] / MIB / seconds if seconds >= 1 else None,
             "cpu": seed["cpu"], "peers": seed["peers"], "connections": seed.get("connections", []),
             "error": seed["error"]}
            for seed in sorted(seeds, key=lambda seed: seed["name"])]


def check_download(seeds, count, size_bytes, downloader, seed_addresses, downloader_peers, corrupt_bytes):
    problems = []
    if len(seeds) < count:
        problems.append(f"{count - len(seeds)} of {count} seeds did not report")
    for seed in sorted(seeds, key=lambda seed: seed["name"]):
        if seed.get("error"):
            problems.append(f"{seed['name']}: {seed['error']}")
        others = [peer for peer in seed.get("peers", []) if peer.rpartition(":")[0] != downloader]
        if others:
            problems.append(f"{seed['name']}: had peers other than the downloader {downloader}: {', '.join(others)}")
    if strangers := sorted(set(downloader_peers) - set(seed_addresses)):
        problems.append(f"The downloader had peers other than the seeds: {', '.join(strangers)}")
    uploaded = sum(seed.get("uploaded_payload_bytes", 0) for seed in seeds)
    if uploaded < size_bytes * (1 - LIBTORRENT_UPLOAD_TOLERANCE):
        problems.append(f"The seeds uploaded {uploaded} bytes between them, less than "
                        f"{1 - LIBTORRENT_UPLOAD_TOLERANCE:.1%} of {size_bytes}")
    if corrupt_bytes:
        problems.append(f"The downloader discarded {corrupt_bytes} bytes that failed their hash check")
    return problems


def add_torrent(rpc, torrent, download_dir):
    metainfo = base64.b64encode(torrent.read_bytes()).decode()
    return rpc.call("torrent_add", metainfo=metainfo, download_dir=str(download_dir))["torrent_added"]["id"]


def time_session_stats(rpc, process, timeout):
    """Milliseconds for one session_stats call, which the daemon's session thread accepts and answers."""
    if process.poll() is not None:
        raise RuntimeError(f"Daemon exited ({process.returncode}) during the transfer")
    sent = time.monotonic()
    rpc.call("session_stats", timeout=timeout)
    return (time.monotonic() - sent) * 1000


def verify(rpc, torrent_id, process, timeout):
    """Stop the torrent and check every piece against its hash. Returns the check's seconds."""
    rpc.call("torrent_stop", ids=[torrent_id])
    wait_for(lambda: torrent_state(rpc, torrent_id)["status"] == 0, timeout, "the torrent to stop", process)
    started = time.monotonic()
    # The daemon queues the check before it answers, so any later status
    # other than waiting to check or checking means the check is over.
    rpc.call("torrent_verify", ids=[torrent_id])
    wait_for(lambda: torrent_state(rpc, torrent_id)["status"] not in (1, 2), timeout, "verification", process)
    seconds = time.monotonic() - started
    state = torrent_state(rpc, torrent_id)
    if state["percent_done"] != 1 or state["left_until_done"] != 0:
        raise RunFailed(f"The forced verify found {state['left_until_done']} bytes missing or bad")
    return seconds


def process_memory(pid, proc=Path("/proc")):
    """A process's resident memory from /proc/<pid>/status, in bytes."""
    memory = {}
    for line in (proc / str(pid) / "status").read_text().splitlines():
        key, _, value = line.partition(":")
        if key in MEMORY_FIELDS:
            memory[MEMORY_FIELDS[key]] = int(value.split()[0]) * 1024
    return memory


def memory_sample(pid, seconds):
    memory = process_memory(pid)
    del memory["vm_hwm_bytes"]
    return {"seconds": seconds, **memory}


def memory_summary(samples, final):
    """The once-a-second samples, and the peaks. VmHWM spans the daemon's life; the others, the samples."""
    everything = [*samples, final]
    return {"vm_hwm_bytes": final["vm_hwm_bytes"],
            "rss_anon_max_bytes": max(sample["rss_anon_bytes"] for sample in everything),
            "rss_file_max_bytes": max(sample["rss_file_bytes"] for sample in everything),
            "samples": samples}


def seed_state(rpc, torrent_id, timeout=RPC_TIMEOUT_SECONDS):
    state = rpc.call("torrent_get", timeout=timeout, ids=[torrent_id],
                     fields=["uploaded_ever", "rate_upload", "peers_connected", "peers_getting_from_us", "peers",
                             "error", "error_string"])
    state = state["torrents"][0]
    if state.pop("error"):
        raise RuntimeError(f"Seed torrent error: {state['error_string']}")
    del state["error_string"]
    return state


def disk_counters(before, after):
    delta = {key: after.get(key, 0) - before.get(key, 0) for key in DISK_COUNTERS}
    hashes = delta["hashes_from_buffers"] + delta["hashes_from_disk"]
    return {"delta": delta,
            "blocks_per_read_run": delta["blocks_read"] / delta["read_runs"] if delta["read_runs"] else None,
            "hashes_from_buffers_share": delta["hashes_from_buffers"] / hashes if hashes else None}


def cpu_percent(cpu, seconds):
    return dict(cpu, percent_of_one_core=(cpu["user_seconds"] + cpu["system_seconds"]) / seconds * 100)


def check_profile(block_profiling, name, profiles):
    written = {path.name for path in profiles}
    if block_profiling == "ON" and f"{name}.csv" not in written:
        raise RuntimeError("The instrumented daemon wrote no profile; check seed.log")
    if block_profiling == "OFF" and written:
        raise RuntimeError(f"Run labelled profiling OFF wrote {sorted(written)}; the daemon is instrumented")


def number(value, width, digits):
    return f"{'-':>{width}}" if value is None else f"{value:{width}.{digits}f}"


def round_trip_line(trips):
    return (f"session_stats round trip: {trips['count']} calls, p50 {trips['p50_ms']:.2f} ms, "
            f"p99 {trips['p99_ms']:.2f} ms, max {trips['max_ms']:.2f} ms")


def delay_note(settings):
    """For a report's first line: two runs that differ in the delay must not look alike."""
    return f", round-trip delay {rtt:g} ms" if (rtt := settings.get("rtt_ms")) else ""


def swarm_report(metrics):
    swarm = metrics["swarm"]
    settings = metrics["settings"]
    cap = f", each downloading at up to {mbit:g} Mbit/s" if (mbit := settings.get("leecher_download_mbit")) else ""
    client = " running retransmission" if settings.get("leech_client") == "retransmission" else ""
    lines = [f"{settings['leechers']} leechers{client}{cap}, seed: {settings['seed_client']}{delay_note(settings)}",
             f"{'Leecher':16} {'First byte s':>12} {'Finished s':>10} {'MiB/s':>8} {'Hash fails':>10}"]
    for row in metrics["leechers"]:
        # A download that finishes between two of the leecher's polls has no rate.
        lines.append(f"{row['name'][:16]:16} {row['first_byte_seconds']:12.2f} {row['finished_seconds']:10.2f} "
                     f"{number(row['mib_per_second'], 8, 1)} {row['hash_failures']:10d}")
    lines.append(f"Aggregate {swarm['mib_per_second']:.1f} MiB/s to the last finish at {swarm['last_finish_seconds']:.2f} s")
    if displacements := [row["piece_order_displacement"] for row in metrics["leechers"]
                         if row["piece_order_displacement"] is not None]:
        lines.append(f"Piece order displacement, median of leechers: {statistics.median(displacements):.3f} "
                     f"(0 is index order, about 0.33 random)")
    window = swarm["after_last_first_byte"]
    if window["mib_per_second"] is not None:
        lines.append(f"After the last first byte: {window['mib_per_second']:.1f} MiB/s over {window['seconds']:.2f} s")
    if counts := metrics.get("connections"):
        lines.append(transport_line(counts, ("seed", "leechers")))
    if (trips := metrics.get("session_stats_round_trip")) and trips["count"]:
        lines.append(round_trip_line(trips))
    return "\n".join(lines)


def container_report(metrics):
    """The daemon's container over the transfer: what its limits act on."""
    container, cache = metrics["container"], metrics["payload_page_cache"]
    events, peak = container["memory_events"], container["memory_peak_bytes"]
    lines = [f"Payload in the page cache: {cache['before_bytes'] / MIB:.1f} MiB at the starting line, "
             f"{cache['end_bytes'] / MIB:.1f} MiB at the end",
             f"Benchmark container: memory peak {number(None if peak is None else peak / MIB, 0, 1).strip()} MiB in its life, "
             f"{events.get('max', 0)} times at its limit, {events.get('oom_kill', 0)} OOM kills; "
             f"CPU throttled in {number(container['cpu_throttled_share'], 0, 3).strip()} of periods"]
    if io := container["io"]:
        lines.append(f"Library disk {io['device']}: read {io['read_mib_per_second']:.1f} MiB/s, "
                     f"{io['read_iops']:.0f} IOPS; write {io['write_mib_per_second']:.1f} MiB/s, "
                     f"{io['write_iops']:.0f} IOPS")
    return "\n".join(lines)


def shim_report(shim):
    lines = []
    for window, label in (("transfer", "over the transfer"), ("through_verify", "through the forced verify")):
        if counts := shim.get(window):
            lines.append(f"Shim {label}: {counts['syncs']} fdatasync calls on close taking "
                         f"{counts['sync_seconds']:.2f} s, "
                         f"{counts['paced_writes']} writes paced ({counts['paced_bytes'] / MIB:.1f} MiB) "
                         f"waiting {counts['pace_wait_seconds']:.2f} s, "
                         f"{counts['delayed_calls']} calls delayed {counts['delay_seconds']:.2f} s")
    return "\n".join(lines)


def download_report(metrics):
    download, downloader = metrics["download"], metrics["downloader"]
    after = download["after_first_piece"]
    cpu, memory, disk = downloader["transfer_cpu"], downloader["memory"], downloader["disk_stats"]
    budget = downloader["disk_write_budget_mib"]
    lines = [f"{len(metrics['seeds'])} seeds, downloader: retransmission{delay_note(metrics.get('settings', {}))}",
             f"Downloaded {metrics['settings']['size_mib']} MiB in {download['seconds']:.2f} s, "
             f"{download['mib_per_second']:.1f} MiB/s; forced verify {download['verify_seconds']:.2f} s",
             f"After the first piece at {after['start_seconds']:.2f} s: "
             f"{number(after['mib_per_second'], 0, 1).strip()} MiB/s over {after['seconds']:.2f} s",
             f"Downloader CPU: {cpu['seconds_per_gib']:.2f} s per GiB, {cpu['percent_of_one_core']:.1f}% of one core",
             f"Downloader memory: VmHWM {memory['vm_hwm_bytes'] / MIB:.1f} MiB, "
             f"RssAnon max {memory['rss_anon_max_bytes'] / MIB:.1f} MiB, "
             f"RssFile max {memory['rss_file_max_bytes'] / MIB:.1f} MiB",
             f"Hashes from buffers: {number(disk['hashes_from_buffers_share'], 0, 3).strip()}; "
             f"write budget: {'not reported' if budget is None else f'{budget} MiB'}",
             f"{'Seed':16} {'Limit Mbit/s':>12} {'Uploaded MiB':>12} {'Share':>6} {'MiB/s':>8}"]
    for row in metrics["seeds"]:
        limit = row["upload_limit_bytes_per_second"]
        lines.append(f"{row['name'][:16]:16} {limit * 8 / 1e6 if limit else '-':>12} "
                     f"{row['uploaded_payload_bytes'] / MIB:12.1f} {row['share_of_payload']:6.3f} "
                     f"{number(row['mib_per_second'], 8, 2)}")
    if counts := metrics.get("connections"):
        lines.append(transport_line(counts, ("downloader", "seeds")))
    if (trips := metrics["session_stats_round_trip"])["count"]:
        lines.append(round_trip_line(trips))
    return "\n".join(lines)


def setup(args, results):
    """Generate the payload and its torrent, outside the containers that the run measures."""
    size_bytes = args.size_mib * MIB
    args.library.mkdir()
    downloading = args.direction == "download"
    content_root = args.seed_payload if downloading else args.library / "payload"
    free = {"library": shutil.disk_usage(args.library).free}
    if downloading:
        free["seeds' copy"] = shutil.disk_usage(content_root).free
    check_room(ram_copies(args.direction, args.leechers, args.storage), size_bytes, memory_available(), free)
    content_root.mkdir(exist_ok=downloading)
    started = time.monotonic()
    files = generate_payload(content_root, args.size_mib, args.files)
    generated = time.monotonic()
    # payload.bin, or the directory that holds the files.
    top = content_root / files[0].relative_to(content_root).parts[0]
    make_torrent(args.create, top, args.piece_size_kib, results, args.timeout)
    write_json(results / "setup.json", {
        "content_root": str(content_root), "files": [str(path.relative_to(content_root)) for path in files],
        "generate_seconds": generated - started, "torrent_seconds": time.monotonic() - generated})
    # A tmpfs volume lasts only while some container has it mounted.
    stay_until_the_end(results)


def stay_until_the_end(results):
    """Return once the run is over, or quietly on a stop request: the setup's work is done."""
    stopping = []
    for signum in (signal.SIGTERM, signal.SIGINT):
        signal.signal(signum, lambda *_: stopping.append(True))
    while not stopping and not (results / "done").exists():
        time.sleep(POLL_SECONDS)


def wait_for_setup(results, timeout):
    deadline = time.monotonic() + timeout
    while (prepared := read_json(results / "setup.json")) is None:
        if time.monotonic() > deadline:
            raise TimeoutError(f"Timed out after {timeout}s waiting for the setup")
        time.sleep(POLL_SECONDS)
    return prepared


def run(args, results):
    ours = args.direction == "download" or args.seed_client == "retransmission"
    downloading = args.direction == "download"
    metrics = {"settings": {"direction": args.direction, "seed_client": None if downloading else args.seed_client,
                            "leechers": None if downloading else args.leechers,
                            "leech_client": None if downloading else args.leech_client,
                            "leecher_download_mbit": None if downloading else args.leecher_download_mbit,
                            "seeds": args.seeds if downloading else None,
                            "seed_upload_mbit": args.seed_upload_mbit if downloading else None,
                            "fast_seed_upload_mbit": args.fast_seed_upload_mbit if downloading else None,
                            "size_mib": args.size_mib, "files": args.files,
                            "piece_size_kib": args.piece_size_kib, "timeout_seconds": args.timeout,
                            "disk_io_workers": args.disk_io_workers if ours else None,
                            "encryption": args.encryption, "peer_transport": args.transport,
                            "seed_verify_mode": args.seed_verify_mode,
                            "storage": args.storage, "evict_cache": args.evict_cache,
                            "block_profiling": os.environ.get("TR_PROFILE_BUILD_ENABLED", "unknown"),
                            "poll_interval_seconds": POLL_SECONDS,
                            "sync_on_close": args.sync_on_close,
                            "write_pace_mib_per_second": args.write_pace_mib_per_second or None,
                            "io_delay_ms": args.io_delay_ms or None,
                            "rtt_ms": args.rtt_ms or None,
                            "sequential": args.sequential if not downloading else None,
                            "limits": {"memory_mib": args.memory_mib or None, "cpus": args.cpus or None,
                                       "io_device": args.io_device,
                                       "read_mib_per_second": args.read_mib_per_second or None,
                                       "read_iops": args.read_iops or None,
                                       "write_mib_per_second": args.write_mib_per_second or None,
                                       "write_iops": args.write_iops or None}},
               "platform": platform.platform(), "started_utc": datetime.now(timezone.utc).isoformat()}
    print("Swarm settings: " + " ".join(f"{key}={value}" for key, value in metrics["settings"].items()), flush=True)
    metrics["daemon_version"] = subprocess.check_output([str(args.daemon), "--version"], stderr=subprocess.STDOUT,
                                                        text=True).strip()
    prepared = wait_for_setup(results, args.timeout)
    metrics["setup"] = {key: prepared[key] for key in ("generate_seconds", "torrent_seconds")}
    metrics["limits"] = cgroup_v2.limits()
    io = {"rbps": args.read_mib_per_second * MIB, "riops": args.read_iops,
          "wbps": args.write_mib_per_second * MIB, "wiops": args.write_iops}
    if problems := cgroup_v2.limit_problems(metrics["limits"], args.memory_mib * MIB, args.cpus, args.io_device, io):
        raise RuntimeError("The daemon's container does not have the limits asked for: " + "; ".join(problems))
    with ExitStack() as stack:
        stack.callback(shutil.rmtree, args.library, ignore_errors=True)
        metrics["library_filesystem"] = filesystem_info(args.library)
        # The torrent's files: where the payload is, or where benchmark.start_daemon puts our download.
        data_directory = args.library / "leech" / "data" if downloading else Path(prepared["content_root"])
        shim = Shim(args.shim, Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="swarm-shim-"))),
                    args.sync_on_close, args.write_pace_mib_per_second, args.io_delay_ms, data_directory)
        if downloading:
            name, section = "leech", download(args, results, metrics, prepared, stack, shim)
        else:
            name, section = "seed", upload(args, results, metrics, prepared, stack, shim)
    # The daemon writes its block profile when it stops.
    profiles = sorted(results.glob("*.csv"))
    sections = [download_report(metrics) if downloading else swarm_report(metrics), container_report(metrics)]
    if metrics.get("shim", {}).get("loaded"):
        sections.append(shim_report(metrics["shim"]))
    if ours:
        check_profile(metrics["settings"]["block_profiling"], name, profiles)
        roles = thread_roles(results / f"{name}.csv")
        for row in section["thread_cpu"]:
            row["role"] = roles.get(row["tid"], "unknown")
        sections.append(thread_report(name, section["thread_cpu"]))
    sections += [summarize(path) for path in profiles]
    report = "\n\n".join(sections)
    (results / "report.txt").write_text(report + "\n")
    # metrics.json is proof of a complete run, so it comes last.
    write_json(results / "metrics.json", metrics)
    print(report, flush=True)


def start_our_daemon(args, stack, results, metrics, shim, name, utp, **options):
    """Starts our daemon as `name`, with µTP if `utp`. Returns start_daemon's three values and the daemon's
    transports."""
    route = add_default_route(args.route_helper) if utp else None
    process, rpc, download_dir = start_daemon(stack, args.daemon, args.library, results, name, RPC_PORT, PEER_PORT,
                                              args.disk_io_workers, args.encryption, extra_env=shim.env,
                                              transport="both" if utp else "tcp", **options)
    metrics["shim"] = {"loaded": shim.check(process.pid)}
    return process, rpc, download_dir, daemon_transports(rpc, utp, route)


def upload(args, results, metrics, prepared, stack, shim):
    """Leechers download from one seed: our daemon or the baseline. Returns our daemon's section of the metrics."""
    size_bytes = args.size_mib * MIB
    ours = args.seed_client == "retransmission"
    peers_directory = results / "peers"
    seeds_directory = results / "seeds"
    content_root = Path(prepared["content_root"])
    payload = [content_root / name for name in prepared["files"]]
    utp = args.transport != "tcp"
    seed_started = time.monotonic()
    if ours:
        process, rpc, _, transports = start_our_daemon(args, stack, results, metrics, shim, "seed", utp,
                                                       verify_mode=args.seed_verify_mode)
        torrent_id = add_torrent(rpc, results / "payload.torrent", content_root)
        wait_for(lambda: complete(rpc, torrent_id), args.timeout, "seed verification", process)
        if utp:
            check_source_address(results / "seed.log", process)
        seed = {"address": socket.gethostbyname(socket.gethostname()), "port": PEER_PORT}
    else:
        seed = wait_for_reports(seeds_directory, 1, args.timeout, "the baseline seed")[0]
        seed = {key: seed[key] for key in ("address", "port")}
    metrics["seed_ready_seconds"] = time.monotonic() - seed_started
    # After the seed's own check, which reads every piece in full verify mode.
    metrics["evict_cache"] = evict(payload) if args.evict_cache else {"done": False}
    if ours:
        disk_before = rpc.call("session_stats")["disk_stats"]
        cpu_before, threads_before = process_cpu(process.pid), thread_cpu(process.pid)
        shim_before = shim.read()
    address = seed["address"]
    page_cache_before = sum(resident_bytes(path) for path in payload)
    if args.rtt_ms:
        add_delay(args.tc, args.rtt_ms)
    window = snapshot()
    starting_line, started = time.time(), time.monotonic()
    write_json(results / "seed.json", {**seed, "time": starting_line, "timeout_seconds": args.timeout})
    metrics["starting_line_utc"] = datetime.fromtimestamp(starting_line, timezone.utc).isoformat()
    print(f"Starting line: {args.leechers} leechers, seed {address}", flush=True)

    milliseconds = []
    memory = []
    seen = set()
    last_seed_stats = None
    next_state = started
    # Each leecher reports by its own timeout; this deadline catches one that cannot.
    deadline = started + args.timeout + REPORT_GRACE_SECONDS

    def time_left():
        # A session-thread stall is a sample to record, up to the deadline.
        return max(deadline - time.monotonic(), RPC_TIMEOUT_SECONDS)

    with (results / "transfer.jsonl").open("w") as stream:
        while (reports := len(list(peers_directory.glob("*.json")))) < args.leechers and time.monotonic() < deadline:
            if ours:
                sent = time.monotonic()
                milliseconds.append(time_session_stats(rpc, process, time_left()))
                sample = {"session_stats_ms": milliseconds[-1]}
                if sent >= next_state:
                    next_state = sent + 1
                    state = seed_state(rpc, torrent_id, time_left())
                    seen.update(daemon_connections(state.pop("peers")))
                    sample.update(state)
                    memory.append(memory_sample(process.pid, sent - started))
                    sample["memory"] = memory[-1]
            else:
                sample = next(iter(read_reports(seeds_directory)), None)
                if sample is None or sample.get("time") in (None, last_seed_stats):
                    sample = None
                else:
                    last_seed_stats = sample["time"]
            if sample is not None:
                stream.write(json.dumps({"time": time.time(), "elapsed_seconds": time.monotonic() - started,
                                         "reports": reports, **sample}) + "\n")
            time.sleep(POLL_SECONDS)
    transfer_seconds = time.monotonic() - started
    if ours:
        cpu_after, threads_after = process_cpu(process.pid), thread_cpu(process.pid)
        peak = process_memory(process.pid)
        metrics["shim"]["transfer"] = shim_delta(shim_before, shim.read())
    metrics.update(transfer_window(window, transfer_seconds, device(args)))
    metrics["payload_page_cache"] = {"before_bytes": page_cache_before,
                                     "end_bytes": sum(resident_bytes(path) for path in payload)}
    # The baseline seed writes its final totals.
    finish(results)
    reports = read_reports(peers_directory)
    expected = args.leechers * size_bytes
    if ours:
        uploaded = seed_state(rpc, torrent_id)["uploaded_ever"]
        metrics["seed"] = {"client": "retransmission", "uploaded_bytes": uploaded,
                           "disk_stats": disk_counters(disk_before, rpc.call("session_stats")["disk_stats"]),
                           "thread_cpu": thread_cpu_delta(threads_before, threads_after, transfer_seconds),
                           "memory": memory_summary(memory, peak), "transports": transports,
                           "connections": connection_rows(seen)}
        if cpu_before is not None and cpu_after is not None:
            metrics["seed"]["transfer_cpu"] = cpu_percent(
                {key: cpu_after[key] - cpu_before[key] for key in cpu_before}, transfer_seconds)
        metrics["session_stats_round_trip"] = round_trips(milliseconds)
    else:
        stats = wait_for_reports(seeds_directory, 1, REPORT_GRACE_SECONDS, "the baseline seed's final totals",
                                 ready=lambda stats: stats["final"])[0]
        uploaded = stats["uploaded_payload_bytes"]
        metrics["seed"] = {"client": "libtorrent", "version": stats["libtorrent"], "uploaded_bytes": uploaded,
                           "transfer_cpu": cpu_percent(stats["cpu"], stats["seconds"]),
                           "connections": stats.get("connections", [])}
    metrics["seed"]["expected_upload_bytes"] = expected
    metrics["seed"]["upload_ratio_to_expected"] = uploaded / expected
    metrics["transfer_seconds"] = transfer_seconds
    metrics["libtorrent_versions"] = sorted({report.get("libtorrent") for report in reports} - {None})
    metrics.update(aggregate(reports, starting_line))
    leecher_connections = [row for leecher in metrics["leechers"] for row in leecher["connections"] or []]
    metrics["connections"] = {"seed": transport_counts(metrics["seed"]["connections"]),
                              "leechers": transport_counts(leecher_connections)}
    problems = check_run(reports, args.leechers, size_bytes, address, uploaded,
                         0 if ours else LIBTORRENT_UPLOAD_TOLERANCE)
    problems += download_limit_problems(metrics["leechers"], args.leecher_download_mbit)
    if ours and utp:
        problems += source_address_problems(results / "seed.log")
    problems += transport_problems(args.transport, [("The seed", metrics["seed"]["connections"])]
                                   + [(row["name"], row["connections"] or []) for row in metrics["leechers"]])
    if problems:
        raise RunFailed("\n".join(problems))
    return metrics["seed"]


def download(args, results, metrics, prepared, stack, shim):
    """Our daemon downloads from libtorrent seeds. Returns its section of the metrics."""
    size_bytes = args.size_mib * MIB
    seeds_directory = results / "seeds"
    utp = args.transport != "tcp"
    process, rpc, download_dir, transports = start_our_daemon(args, stack, results, metrics, shim, "leech", utp)
    downloader = {"client": "retransmission", "transports": transports,
                  "disk_write_budget_mib": rpc.call("session_get", fields=["disk_write_budget_mib"]).get(
                      "disk_write_budget_mib")}
    torrent_id = add_torrent(rpc, results / "payload.torrent", download_dir)
    seeds_started = time.monotonic()
    seeds = wait_for_reports(seeds_directory, args.seeds, args.timeout, f"{args.seeds} seeds")
    metrics["seed_ready_seconds"] = time.monotonic() - seeds_started
    if utp:
        check_source_address(results / "leech.log", process)
    limits = sorted(seed["upload_limit_bytes_per_second"] for seed in seeds)
    if limits != (expected := expected_upload_limits(args.seeds, args.seed_upload_mbit, args.fast_seed_upload_mbit)):
        raise RuntimeError(f"The seeds' upload limits are {limits} bytes per second; the settings ask for {expected}")
    seed_addresses = {seed["address"] for seed in seeds}
    disk_before = rpc.call("session_stats")["disk_stats"]
    cpu_before, threads_before = process_cpu(process.pid), thread_cpu(process.pid)
    address = socket.gethostbyname(socket.gethostname())
    payload = [download_dir / name for name in prepared["files"]]
    page_cache_before = sum(resident_bytes(path) for path in payload)
    window = snapshot()
    shim_before = shim.read()
    if args.rtt_ms:
        add_delay(args.tc, args.rtt_ms)
    starting_line, started = time.time(), time.monotonic()
    write_json(results / "downloader.json", {"address": address, "port": PEER_PORT, "time": starting_line,
                                             "timeout_seconds": args.timeout})
    metrics["starting_line_utc"] = datetime.fromtimestamp(starting_line, timezone.utc).isoformat()
    print(f"Starting line: {args.seeds} seeds, downloader {address}", flush=True)

    milliseconds = []
    memory = []
    seen = set()
    first_piece = None
    next_second = started
    deadline = started + args.timeout

    def time_left():
        return max(deadline - time.monotonic(), RPC_TIMEOUT_SECONDS)

    with (results / "transfer.jsonl").open("w") as stream:
        while True:
            sent = time.monotonic()
            milliseconds.append(time_session_stats(rpc, process, time_left()))
            state = torrent_state(rpc, torrent_id, progress=sent >= next_second)
            if sent >= next_second:
                next_second = sent + 1
                seen.update(daemon_connections(state.pop("peers")))
                memory.append(memory_sample(process.pid, sent - started))
                state["memory"] = memory[-1]
                if failed := [seed for seed in read_reports(seeds_directory) if seed.get("error")]:
                    raise RunFailed("\n".join(f"{seed['name']}: {seed['error']}" for seed in failed))
            stream.write(json.dumps({"time": time.time(), "elapsed_seconds": time.monotonic() - started,
                                     "session_stats_ms": milliseconds[-1], **state}) + "\n")
            if first_piece is None and state["left_until_done"] < size_bytes:
                first_piece = {"start_seconds": sent - started, "done_bytes": size_bytes - state["left_until_done"]}
            if is_complete(state):
                break
            if time.monotonic() >= deadline:
                raise RunFailed(f"The daemon did not finish the download in {args.timeout:g} s: "
                                f"{size_bytes - state['left_until_done']} of {size_bytes} bytes")
            time.sleep(POLL_SECONDS)
    seconds = time.monotonic() - started
    cpu_after, threads_after = process_cpu(process.pid), thread_cpu(process.pid)
    peak = process_memory(process.pid)
    metrics["shim"]["transfer"] = shim_delta(shim_before, shim.read())
    metrics.update(transfer_window(window, seconds, device(args)))
    metrics["payload_page_cache"] = {"before_bytes": page_cache_before,
                                     "end_bytes": sum(resident_bytes(path) for path in payload)}
    disk_after = rpc.call("session_stats")["disk_stats"]
    totals = rpc.call("torrent_get", ids=[torrent_id], fields=["downloaded_ever", "corrupt_ever"])["torrents"][0]
    # The daemon asks peers for pieces only after its next rechoke, up to 10 s after they connect.
    active = seconds - first_piece["start_seconds"]
    first_piece.update({"seconds": active, "mib_per_second": (size_bytes - first_piece["done_bytes"]) / MIB / active
                        if active >= 1 else None})
    metrics["download"] = {"seconds": seconds, "mib_per_second": size_bytes / MIB / seconds,
                           "after_first_piece": first_piece,
                           "downloaded_bytes": totals["downloaded_ever"], "corrupt_bytes": totals["corrupt_ever"],
                           "verify_seconds": verify(rpc, torrent_id, process, args.timeout)}
    # Stopping the torrent closes its files, which syncs them with SYNC_ON_CLOSE=1.
    metrics["shim"]["through_verify"] = shim_delta(shim_before, shim.read())
    gib = size_bytes / GIB
    cpu = cpu_percent({key: cpu_after[key] - cpu_before[key] for key in cpu_before}, seconds)
    cpu["seconds_per_gib"] = (cpu["user_seconds"] + cpu["system_seconds"]) / gib
    threads = thread_cpu_delta(threads_before, threads_after, seconds)
    for row in threads:
        row["seconds_per_gib"] = (row["user_seconds"] + row["system_seconds"]) / gib
    peers = {peer.rpartition(":")[0] for peer, _, _ in seen}
    downloader.update({"disk_stats": disk_counters(disk_before, disk_after), "transfer_cpu": cpu,
                       "thread_cpu": threads, "memory": memory_summary(memory, peak), "peers": sorted(peers),
                       "connections": connection_rows(seen)})
    metrics["downloader"] = downloader
    metrics["session_stats_round_trip"] = round_trips(milliseconds)
    # The seeds write their final totals.
    finish(results)
    seeds = wait_for_reports(seeds_directory, args.seeds, REPORT_GRACE_SECONDS, "the seeds' final totals",
                             ready=lambda seed: seed["final"])
    metrics["libtorrent_versions"] = sorted({seed["libtorrent"] for seed in seeds})
    metrics["seeds"] = seed_rows(seeds, size_bytes, active)
    metrics["connections"] = {"downloader": transport_counts(downloader["connections"]),
                              "seeds": transport_counts([row for seed in metrics["seeds"] for row in seed["connections"]])}
    problems = check_download(seeds, args.seeds, size_bytes, address, seed_addresses, peers, totals["corrupt_ever"])
    if utp:
        problems += source_address_problems(results / "leech.log")
    problems += transport_problems(args.transport, [("The downloader", downloader["connections"])]
                                   + [(row["name"], row["connections"]) for row in metrics["seeds"]])
    if problems:
        raise RunFailed("\n".join(problems))
    return downloader


def device(args):
    return None if args.io_device == "none" else args.io_device


def optional_number(text):
    return None if text == "none" else float(text)


def oom_kills(root=cgroup_v2.ROOT):
    """Processes that the container's memory limit killed, from memory.events."""
    return cgroup_v2.flat_keyed(cgroup_v2.read(root, "memory.events")).get("oom_kill", 0)


def record_failure(results, error, kills=0):
    """The first failure is the cause: any container's exit stops the others, which then fail too.

    kills: the container's OOM kills. A daemon that its memory limit killed reports only its status, -9.
    """
    try:
        with (results / "failure.txt").open("x") as stream:
            stream.write(f"{type(error).__name__}: {error}\n")
            if kills:
                stream.write(f"The container's memory limit killed {kills} of its processes (memory.events oom_kill)\n")
    except FileExistsError:
        pass


def stop_requested(signum, _frame):
    raise Interrupted(f"Stopped by {signal.Signals(signum).name}: the run was interrupted, or a peer container exited")


def results_argument(argv):
    """--results as given, or None. Read apart from the other arguments, for when those are refused."""
    for index, argument in enumerate(argv):
        if argument == "--results" and index + 1 < len(argv):
            return Path(argv[index + 1])
        if argument.startswith("--results="):
            return Path(argument.partition("=")[2])
    return None


class Parser(argparse.ArgumentParser):
    """Ends the run when it refuses the command line.

    Compose can start a peer after this process has exited, and that peer waits for `done`.
    """

    def error(self, message):
        results = results_argument(sys.argv[1:])
        if results is not None and results.is_dir():
            record_failure(results, Refused(message))
            (results / "done").touch()
        super().error(message)


def main():
    parser = Parser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", type=Path, required=True, help="This run's rendezvous and results directory")
    parser.add_argument("--setup", action="store_true",
                        help="Generate the payload and the torrent, then wait for the run to end; the run waits "
                             "for this")
    parser.add_argument("--library", type=Path, default=Path("/library/swarm"),
                        help="This run's directory for the seed's payload and the daemon's files; --setup creates it")
    parser.add_argument("--direction", choices=["upload", "download"], default="upload",
                        help="upload: leechers download from the seed; download: the daemon downloads from seeds")
    parser.add_argument("--seed-client", choices=["retransmission", "libtorrent"], default="retransmission",
                        help="Upload: the seed under test")
    parser.add_argument("--leech-client", choices=["libtorrent", "retransmission"], default="libtorrent",
                        help="Upload: what the leechers run; recorded in the metrics")
    parser.add_argument("--leechers", type=int, default=4, help="Upload: how many leechers")
    parser.add_argument("--leecher-download-mbit", type=float, default=0,
                        help="Upload: each leecher's download limit in megabits per second; 0 is none")
    parser.add_argument("--seeds", type=int, default=4, help="Download: how many libtorrent seeds")
    parser.add_argument("--seed-payload", type=Path, default=Path("/seed-payload"),
                        help="Download: where --setup writes the seeds' copy of the payload")
    parser.add_argument("--seed-upload-mbit", type=float, default=0,
                        help="Download: each seed's upload limit in megabits per second; 0 is none")
    parser.add_argument("--fast-seed-upload-mbit", type=optional_number, default=None,
                        help="Download: one seed's upload limit instead, 0 for none; 'none' for no such seed")
    parser.add_argument("--size-mib", type=int, default=1024)
    parser.add_argument("--piece-size-kib", type=int, default=256)
    parser.add_argument("--files", type=int, default=1, help="Split the payload into this many files")
    parser.add_argument("--timeout", type=float, default=180,
                        help="Seconds for the setup, for seed preparation, and again for each download and for the "
                             "forced verify")
    parser.add_argument("--disk-io-workers", type=int, default=2)
    parser.add_argument("--encryption", choices=["preferred", "allowed", "required"], default="preferred")
    parser.add_argument("--transport", choices=PEER_TRANSPORTS, default="tcp",
                        help="Peer transports, for our daemon and every libtorrent peer: tcp; utp, where the "
                             "libtorrent peers have TCP off; or both, where each client chooses")
    parser.add_argument("--seed-verify-mode", choices=["fast", "full"], default="fast")
    parser.add_argument("--storage", choices=["tmpfs", "bind"], default="tmpfs", help="What backs the library")
    parser.add_argument("--evict-cache", choices=["0", "1"], default="0",
                        help="1: drop the payload from the page cache just before the starting line "
                             "(bind storage and full verify mode only)")
    parser.add_argument("--expect-block-profiling", choices=["ON", "OFF"], help="Fail if the image's profiling mode differs")
    parser.add_argument("--memory-mib", type=int, default=0, help="The container's memory limit; 0 is none")
    parser.add_argument("--cpus", type=float, default=0, help="The container's CPU limit; 0 is none")
    parser.add_argument("--io-device", default="none",
                        help="MAJ:MIN of the disk behind the library, whose IO the metrics count")
    parser.add_argument("--read-mib-per-second", type=int, default=0, help="The container's read cap; 0 is none")
    parser.add_argument("--read-iops", type=int, default=0, help="The container's read IOPS cap; 0 is none")
    parser.add_argument("--write-mib-per-second", type=int, default=0,
                        help="The container's writeback cap, with --sync-on-close 1; 0 is none")
    parser.add_argument("--write-iops", type=int, default=0,
                        help="The container's writeback IOPS cap, with --sync-on-close 1; 0 is none")
    parser.add_argument("--sequential", choices=["0", "1"], default="0",
                        help="Upload: 1 has every leecher download pieces in index order")
    parser.add_argument("--sync-on-close", choices=["0", "1"], default="0",
                        help="Download: 1 makes the daemon fdatasync() each file it wrote before closing it")
    parser.add_argument("--write-pace-mib-per-second", type=float, default=0,
                        help="Download: the shim paces the daemon's writes of the torrent to this rate; 0 is none")
    parser.add_argument("--io-delay-ms", type=float, default=0,
                        help="The shim delays each blocking read or write of the torrent this long; 0 is none")
    parser.add_argument("--rtt-ms", type=float, default=0,
                        help="Delay what our daemon's container sends by this much from the starting line; 0 is none")
    parser.add_argument("--tc", type=Path, default=Path("/build/swarm-tc"), help="tc with CAP_NET_ADMIN, for --rtt-ms")
    parser.add_argument("--route-helper", type=Path, default=Path("/build/swarm-route"),
                        help="swarm_route.c, which gives our daemon's container a default route for µTP runs")
    parser.add_argument("--shim", type=Path, default=Path("/build/swarm-shim.so"),
                        help="swarm_shim.c, preloaded into the daemon when a shim setting asks for it")
    parser.add_argument("--daemon", type=Path, default=Path("/build/daemon/retransmission-daemon"))
    parser.add_argument("--create", type=Path, default=Path("/build/utils/retransmission-create"))
    args = parser.parse_args()
    args.evict_cache = args.evict_cache == "1"
    args.sync_on_close = args.sync_on_close == "1"
    args.sequential = args.sequential == "1"
    if not 1 <= args.leechers <= MAX_PEERS:
        parser.error(f"leechers must be between 1 and {MAX_PEERS}")
    if not 1 <= args.seeds <= MAX_PEERS:
        parser.error(f"seeds must be between 1 and {MAX_PEERS}")
    # A rate under a byte per second rounds to 0, which is no limit.
    if any(mbit and not 1 <= rate_limit(mbit) <= LIBTORRENT_RATE_LIMIT_MAX
           for mbit in (args.seed_upload_mbit, args.fast_seed_upload_mbit, args.leecher_download_mbit)):
        parser.error(f"rate limits must be 0, for none, or from 1 to {LIBTORRENT_RATE_LIMIT_MAX} bytes per second "
                     f"({LIBTORRENT_RATE_LIMIT_MAX * 8 // 1_000_000} Mbit/s), as libtorrent holds them")
    if args.leecher_download_mbit and args.direction != "upload":
        parser.error("--leecher-download-mbit is for the upload direction's leechers")
    if args.direction == "download" and args.seed_client != "retransmission":
        parser.error("the download direction measures our daemon; the baseline seed is for the upload direction")
    io_caps = (args.read_mib_per_second, args.read_iops, args.write_mib_per_second, args.write_iops)
    if min(args.memory_mib, args.cpus, *io_caps) < 0:
        parser.error("limits cannot be negative")
    if any(io_caps) and args.io_device == "none":
        parser.error("IO caps need --io-device")
    if (args.write_mib_per_second or args.write_iops) and not args.sync_on_close:
        parser.error("write caps need --sync-on-close 1: they cap writeback, which only fdatasync() waits for")
    if args.sequential and args.direction != "upload":
        parser.error("--sequential is for the upload direction's leechers")
    if args.write_pace_mib_per_second < 0 or args.io_delay_ms < 0:
        parser.error("the write pace and the IO delay cannot be negative")
    if args.write_pace_mib_per_second and args.direction != "download":
        parser.error("--write-pace-mib-per-second is for the download direction, where the daemon writes")
    if args.io_delay_ms and args.seed_client != "retransmission":
        parser.error("--io-delay-ms applies to our daemon, not to the baseline seed")
    if args.rtt_ms < 0:
        parser.error("the delay cannot be negative")
    if args.rtt_ms and args.seed_client != "retransmission":
        parser.error("--rtt-ms delays our daemon's container, not the baseline seed's")
    if args.sync_on_close and args.direction != "download":
        parser.error("--sync-on-close is for the download direction, where the daemon writes")
    if args.direction == "download" and args.evict_cache:
        parser.error("evicting the cache is for the upload direction; a download starts with no payload")
    # A read cap holds back only reads that miss the page cache.
    if (args.read_mib_per_second or args.read_iops) and args.direction == "upload" and not args.evict_cache:
        parser.error("read caps need --evict-cache 1 to upload: the page cache holds the payload otherwise")
    if (args.read_mib_per_second or args.read_iops) and args.direction == "download" and not args.memory_mib:
        parser.error("read caps need --memory-mib to download: the page cache holds what the daemon wrote otherwise")
    if (args.write_mib_per_second or args.write_iops) and args.files <= DAEMON_OPEN_FILES:
        parser.error(f"write caps need --files above {DAEMON_OPEN_FILES}: with fewer, the daemon closes, and so "
                     "syncs, a file only once it completes, mostly at the end")
    if args.size_mib <= 0 or args.timeout <= 0:
        parser.error("size and timeout must be positive")
    if not 1 <= args.files <= min(MAX_FILES, args.size_mib * MIB):
        parser.error(f"files must be between 1 and {MAX_FILES}, and no more than the payload's bytes")
    if args.piece_size_kib < 16 or args.piece_size_kib & (args.piece_size_kib - 1):
        parser.error("piece size must be a power of two of at least 16 KiB")
    if not 0 <= args.disk_io_workers <= 64:
        parser.error("disk-io-workers must be between 0 and 64")
    if args.evict_cache and args.storage != "bind":
        parser.error("evicting the cache needs bind storage; a tmpfs library is the cache")
    if args.evict_cache and args.seed_verify_mode != "full":
        parser.error("evicting the cache needs full verify mode; in fast mode the seed reads each piece back "
                     "to check it just before serving it")
    if args.expect_block_profiling and os.environ.get("TR_PROFILE_BUILD_ENABLED") != args.expect_block_profiling:
        parser.error("image profiling mode differs from requested mode; rebuild the benchmark image")
    results = args.results.resolve()
    results.mkdir(parents=True, exist_ok=True)
    print(f"Results: {results}", flush=True)
    signal.signal(signal.SIGTERM, stop_requested)
    signal.signal(signal.SIGINT, stop_requested)
    try:
        (setup if args.setup else run)(args, results)
    except BaseException as error:
        record_failure(results, error, oom_kills())
        raise
    finally:
        if not args.setup:
            finish(results)


if __name__ == "__main__":
    main()
