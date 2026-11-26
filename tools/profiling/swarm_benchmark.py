"""Run one swarm: libtorrent leechers download one torrent from a single seed.

Overview
--------
The seed under test is Retransmission's daemon, which this script starts, or
libtorrent in the baseline-seed container. Each leecher is swarm/peer.py in a
container of its own. Before any of them start, this script runs once with
--setup in a container of its own: it generates a deterministic payload in
the library directory and makes a torrent with no tracker. The run then
coordinates through files in --results; swarm/peer.py lists them. Once the
seed serves, this script writes seed.json, the starting line.

Leechers reach the seed through seed.json alone, so every byte they download
must come from it. A run fails when a leecher reports a hash failure, has not
finished by the timeout, or saw a peer other than the seed; when the daemon
exits early; or when the seed uploaded less than leechers x payload (99.9% of
it for libtorrent).

Usage
-----
Start it through run-swarm.sh, which also runs the setup and starts the leechers:
    bash tools/profiling/run-swarm.sh
    python3 tools/profiling/swarm_benchmark.py --help

Requires Python 3.11+, Linux, and the daemon image's transmission-daemon and
transmission-create. Imports benchmark.py's helpers; no third-party modules.

Outputs
-------
In --results: metrics.json (written only after every check passes),
report.txt, transfer.jsonl (the seed's upload totals and peer counts during
the transfer, and for our daemon the round trip of each session_stats call),
seed.log, create.log, setup.json, seed.csv with block profiling, and
failure.txt when a run fails. Leecher reports stay in peers/ either way.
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
import signal
import shutil
import socket
import statistics
import subprocess
import time

from benchmark import (RPC_TIMEOUT_SECONDS, complete, process_cpu, start_daemon, thread_cpu, thread_cpu_delta,
                       thread_report, thread_roles, wait_for)
from filesystem_benchmark import filesystem_info
from report import summarize

LIBC = ctypes.CDLL(None, use_errno=True)
MIB = 1024 * 1024
PEER_PORT = 51413
RPC_PORT = 19091
POLL_SECONDS = 0.1
# The daemon's default per-torrent peer limit.
MAX_LEECHERS = 50
# libtorrent's own upload counter can fall a little short of what the
# leechers received: it has missed up to 61 blocks in 16 GiB. Our seed's
# counter gets no margin. A leecher with a peer other than the seed fails the
# peer check whatever the shortfall.
LIBTORRENT_UPLOAD_TOLERANCE = 0.001
# How long to wait for a leecher's report past its timeout, and for the
# baseline seed's final totals once the run is over.
REPORT_GRACE_SECONDS = 15
DISK_COUNTERS = ("blocks_read", "blocks_written", "cached_reads", "hashes_from_buffers", "hashes_from_disk",
                 "read_runs", "write_runs")


class RunFailed(Exception):
    pass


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


def generate_payload(path, size_mib):
    rng = random.Random(0)
    with path.open("wb") as stream:
        for _ in range(size_mib):
            stream.write(rng.randbytes(MIB))
        stream.flush()
        os.fsync(stream.fileno())
    return [path]


def resident_bytes(path):
    """Bytes of the file in the page cache, from mincore(2)."""
    size = path.stat().st_size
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
    return min(size, sum(page & 1 for page in vector) * mmap.PAGESIZE)


def evict(path):
    """Drop the payload's pages from the page cache, so the first read of each block goes to the disk."""
    before = resident_bytes(path)
    descriptor = os.open(path, os.O_RDONLY)
    try:
        os.posix_fadvise(descriptor, 0, 0, os.POSIX_FADV_DONTNEED)
    finally:
        os.close(descriptor)
    # The kernel skips pages that are dirty or mapped, and some filesystems ignore the advice.
    if after := resident_bytes(path):
        raise RuntimeError(f"Evicting the cache left {after} bytes of the payload in the page cache")
    return {"done": True, "resident_bytes_before": before}


def memory_available(meminfo=Path("/proc/meminfo")):
    for line in meminfo.read_text().splitlines():
        if line.startswith("MemAvailable:"):
            return int(line.split()[1]) * 1024
    raise RuntimeError("MemAvailable missing from /proc/meminfo")


def ram_copies(leechers, storage):
    """Every leecher keeps a RAM-backed copy, and so does a tmpfs library."""
    return leechers + (1 if storage == "tmpfs" else 0)


def check_room(copies, size_bytes, available, library_free):
    needed = copies * size_bytes * 1.1
    if available < needed:
        raise RuntimeError(f"{copies} copies of the payload need {needed / MIB:.0f} MiB of RAM; "
                           f"{available / MIB:.0f} MiB is available. Reduce LEECHERS or SIZE_MIB")
    if library_free < size_bytes:
        raise RuntimeError(f"The library has {library_free / MIB:.0f} MiB free; the payload needs {size_bytes / MIB:.0f}")


def make_torrent(create, payload, piece_size_kib, output, timeout):
    """A torrent with no tracker. transmission-create refuses a private one without a tracker."""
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
                                                         "peers", "encryption", "cpu")}})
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


def seed_state(rpc, torrent_id, timeout=RPC_TIMEOUT_SECONDS):
    state = rpc.call("torrent_get", timeout=timeout, ids=[torrent_id],
                     fields=["uploaded_ever", "rate_upload", "peers_connected", "peers_getting_from_us", "error",
                             "error_string"])
    state = state["torrents"][0]
    if state.pop("error"):
        raise RuntimeError(f"Seed torrent error: {state['error_string']}")
    del state["error_string"]
    return state


def disk_counters(before, after):
    delta = {key: after.get(key, 0) - before.get(key, 0) for key in DISK_COUNTERS}
    reads = delta["blocks_read"] + delta["cached_reads"]
    return {"delta": delta,
            "blocks_per_read_run": delta["blocks_read"] / delta["read_runs"] if delta["read_runs"] else None,
            "cached_read_share": delta["cached_reads"] / reads if reads else None}


def cpu_percent(cpu, seconds):
    return dict(cpu, percent_of_one_core=(cpu["user_seconds"] + cpu["system_seconds"]) / seconds * 100)


def check_profile(block_profiling, profiles):
    written = {path.name for path in profiles}
    if block_profiling == "ON" and "seed.csv" not in written:
        raise RuntimeError("The instrumented daemon wrote no profile; check seed.log")
    if block_profiling == "OFF" and written:
        raise RuntimeError(f"Run labelled profiling OFF wrote {sorted(written)}; the daemon is instrumented")


def number(value, width, digits):
    return f"{'-':>{width}}" if value is None else f"{value:{width}.{digits}f}"


def swarm_report(metrics):
    swarm = metrics["swarm"]
    lines = [f"{metrics['settings']['leechers']} leechers, seed: {metrics['settings']['seed_client']}",
             f"{'Leecher':16} {'First byte s':>12} {'Finished s':>10} {'MiB/s':>8} {'Hash fails':>10}"]
    for row in metrics["leechers"]:
        # A download that finishes between two of the leecher's polls has no rate.
        lines.append(f"{row['name'][:16]:16} {row['first_byte_seconds']:12.2f} {row['finished_seconds']:10.2f} "
                     f"{number(row['mib_per_second'], 8, 1)} {row['hash_failures']:10d}")
    lines.append(f"Aggregate {swarm['mib_per_second']:.1f} MiB/s to the last finish at {swarm['last_finish_seconds']:.2f} s")
    window = swarm["after_last_first_byte"]
    if window["mib_per_second"] is not None:
        lines.append(f"After the last first byte: {window['mib_per_second']:.1f} MiB/s over {window['seconds']:.2f} s")
    trips = metrics.get("session_stats_round_trip")
    if trips and trips["count"]:
        lines.append(f"session_stats round trip: {trips['count']} calls, p50 {trips['p50_ms']:.2f} ms, "
                     f"p99 {trips['p99_ms']:.2f} ms, max {trips['max_ms']:.2f} ms")
    return "\n".join(lines)


def setup(args, results):
    """Generate the payload and its torrent, outside the containers that the run measures."""
    size_bytes = args.size_mib * MIB
    args.library.mkdir()
    check_room(ram_copies(args.leechers, args.storage), size_bytes, memory_available(),
               shutil.disk_usage(args.library).free)
    content_root = args.library / "payload"
    content_root.mkdir()
    started = time.monotonic()
    files = generate_payload(content_root / "payload.bin", args.size_mib)
    generated = time.monotonic()
    make_torrent(args.create, files[0], args.piece_size_kib, results, args.timeout)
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
    size_bytes = args.size_mib * MIB
    ours = args.seed_client == "retransmission"
    metrics = {"settings": {"seed_client": args.seed_client, "leechers": args.leechers, "size_mib": args.size_mib,
                            "piece_size_kib": args.piece_size_kib, "timeout_seconds": args.timeout,
                            "disk_io_workers": args.disk_io_workers if ours else None,
                            "encryption": args.encryption, "seed_verify_mode": args.seed_verify_mode,
                            "storage": args.storage, "evict_cache": args.evict_cache,
                            "block_profiling": os.environ.get("TR_PROFILE_BUILD_ENABLED", "unknown"),
                            "poll_interval_seconds": POLL_SECONDS},
               "platform": platform.platform(), "started_utc": datetime.now(timezone.utc).isoformat()}
    print("Swarm settings: " + " ".join(f"{key}={value}" for key, value in metrics["settings"].items()), flush=True)
    metrics["daemon_version"] = subprocess.check_output([str(args.daemon), "--version"], stderr=subprocess.STDOUT,
                                                        text=True).strip()
    peers_directory = results / "peers"
    seeds_directory = results / "seeds"
    prepared = wait_for_setup(results, args.timeout)
    metrics["setup"] = {key: prepared[key] for key in ("generate_seconds", "torrent_seconds")}
    root = args.library
    content_root = Path(prepared["content_root"])
    payload = content_root / prepared["files"][0]
    with ExitStack() as stack:
        stack.callback(shutil.rmtree, root, ignore_errors=True)
        metrics["library_filesystem"] = filesystem_info(root)
        seed_started = time.monotonic()
        if ours:
            process, rpc, _ = start_daemon(stack, args.daemon, root, results, "seed", RPC_PORT, PEER_PORT,
                                           args.disk_io_workers, args.encryption, args.seed_verify_mode)
            metainfo = base64.b64encode((results / "payload.torrent").read_bytes()).decode()
            torrent_id = rpc.call("torrent_add", metainfo=metainfo, download_dir=str(content_root))["torrent_added"]["id"]
            wait_for(lambda: complete(rpc, torrent_id), args.timeout, "seed verification", process)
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
        address = seed["address"]
        starting_line, started = time.time(), time.monotonic()
        write_json(results / "seed.json", {**seed, "time": starting_line, "timeout_seconds": args.timeout})
        metrics["starting_line_utc"] = datetime.fromtimestamp(starting_line, timezone.utc).isoformat()
        print(f"Starting line: {args.leechers} leechers, seed {address}", flush=True)

        milliseconds = []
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
                    if process.poll() is not None:
                        raise RuntimeError(f"Daemon exited ({process.returncode}) during the transfer")
                    sent = time.monotonic()
                    rpc.call("session_stats", timeout=time_left())
                    milliseconds.append((time.monotonic() - sent) * 1000)
                    sample = {"session_stats_ms": milliseconds[-1]}
                    if sent >= next_state:
                        next_state = sent + 1
                        sample.update(seed_state(rpc, torrent_id, time_left()))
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
        # The baseline seed writes its final totals.
        finish(results)
        reports = read_reports(peers_directory)
        expected = args.leechers * size_bytes
        if ours:
            uploaded = seed_state(rpc, torrent_id)["uploaded_ever"]
            metrics["seed"] = {"client": "retransmission", "uploaded_bytes": uploaded,
                               "disk_stats": disk_counters(disk_before, rpc.call("session_stats")["disk_stats"]),
                               "thread_cpu": thread_cpu_delta(threads_before, threads_after, transfer_seconds)}
            if cpu_before is not None and cpu_after is not None:
                metrics["seed"]["transfer_cpu"] = cpu_percent(
                    {key: cpu_after[key] - cpu_before[key] for key in cpu_before}, transfer_seconds)
            metrics["session_stats_round_trip"] = round_trips(milliseconds)
        else:
            stats = wait_for_reports(seeds_directory, 1, REPORT_GRACE_SECONDS, "the baseline seed's final totals",
                                     ready=lambda stats: stats["final"])[0]
            uploaded = stats["uploaded_payload_bytes"]
            metrics["seed"] = {"client": "libtorrent", "version": stats["libtorrent"], "uploaded_bytes": uploaded,
                               "transfer_cpu": cpu_percent(stats["cpu"], stats["seconds"])}
        metrics["seed"]["expected_upload_bytes"] = expected
        metrics["seed"]["upload_ratio_to_expected"] = uploaded / expected
        metrics["transfer_seconds"] = transfer_seconds
        metrics["libtorrent_versions"] = sorted({report.get("libtorrent") for report in reports} - {None})
        metrics.update(aggregate(reports, starting_line))
        problems = check_run(reports, args.leechers, size_bytes, address, uploaded,
                             0 if ours else LIBTORRENT_UPLOAD_TOLERANCE)
        if problems:
            raise RunFailed("\n".join(problems))
    # The daemon writes its block profile when it stops.
    profiles = sorted(results.glob("*.csv"))
    if ours:
        check_profile(metrics["settings"]["block_profiling"], profiles)
        roles = thread_roles(results / "seed.csv")
        for row in metrics["seed"]["thread_cpu"]:
            row["role"] = roles.get(row["tid"], "unknown")
    sections = [swarm_report(metrics)]
    if ours:
        sections.append(thread_report("seed", metrics["seed"]["thread_cpu"]))
    sections += [summarize(path) for path in profiles]
    report = "\n\n".join(sections)
    (results / "report.txt").write_text(report + "\n")
    # metrics.json is proof of a complete run, so it comes last.
    write_json(results / "metrics.json", metrics)
    print(report, flush=True)


def record_failure(results, error):
    """The first failure is the cause: any container's exit stops the others, which then fail too."""
    try:
        with (results / "failure.txt").open("x") as stream:
            stream.write(f"{type(error).__name__}: {error}\n")
    except FileExistsError:
        pass


def stop_requested(signum, _frame):
    raise Interrupted(f"Stopped by {signal.Signals(signum).name}: the run was interrupted, or a peer container exited")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", type=Path, required=True, help="This run's rendezvous and results directory")
    parser.add_argument("--setup", action="store_true",
                        help="Generate the payload and the torrent, then wait for the run to end; the run waits "
                             "for this")
    parser.add_argument("--library", type=Path, default=Path("/library/swarm"),
                        help="This run's directory for the seed's payload and the daemon's files; --setup creates it")
    parser.add_argument("--seed-client", choices=["retransmission", "libtorrent"], default="retransmission")
    parser.add_argument("--leechers", type=int, default=4)
    parser.add_argument("--size-mib", type=int, default=1024)
    parser.add_argument("--piece-size-kib", type=int, default=256)
    parser.add_argument("--timeout", type=float, default=180,
                        help="Seconds for the setup, for seed preparation, and for each leecher's download")
    parser.add_argument("--disk-io-workers", type=int, default=2)
    parser.add_argument("--encryption", choices=["preferred", "allowed", "required"], default="preferred")
    parser.add_argument("--seed-verify-mode", choices=["fast", "full"], default="fast")
    parser.add_argument("--storage", choices=["tmpfs", "bind"], default="tmpfs", help="What backs the library")
    parser.add_argument("--evict-cache", choices=["0", "1"], default="0",
                        help="1: drop the payload from the page cache just before the starting line "
                             "(bind storage and full verify mode only)")
    parser.add_argument("--expect-block-profiling", choices=["ON", "OFF"], help="Fail if the image's profiling mode differs")
    parser.add_argument("--daemon", type=Path, default=Path("/build/daemon/transmission-daemon"))
    parser.add_argument("--create", type=Path, default=Path("/build/utils/transmission-create"))
    args = parser.parse_args()
    args.evict_cache = args.evict_cache == "1"
    if not 1 <= args.leechers <= MAX_LEECHERS:
        parser.error(f"leechers must be between 1 and {MAX_LEECHERS}")
    if args.size_mib <= 0 or args.timeout <= 0:
        parser.error("size and timeout must be positive")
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
        record_failure(results, error)
        raise
    finally:
        if not args.setup:
            finish(results)


if __name__ == "__main__":
    main()
