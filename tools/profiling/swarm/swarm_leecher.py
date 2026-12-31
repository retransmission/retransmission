"""Run one leecher of the swarm rig with our daemon, where peer/peer.py runs libtorrent (LEECH_CLIENT=retransmission).

It follows the same rendezvous, which peer/peer.py describes: it waits for
seed.json, downloads from that seed, stops the torrent once finished, writes
peers/<name>.json, and stays up until the run is over.

The daemon has no RPC method that adds a peer, so each leecher runs a tracker
of its own on localhost, which answers with the seed's address. The daemon's
log goes to leechers/<name>.log in the results.

The report has the keys of peer.py's. `cpu` is the daemon's, and a piece that
failed its hash check shows as `corrupt_ever` over the piece size. The daemon
has no count of all bytes received or of redundant ones: those are null.

Usage
-----
    python3 swarm_leecher.py --results /results --download-dir /downloads --transport utp
"""

import argparse
from contextlib import ExitStack
from http.server import ThreadingHTTPServer
import math
from pathlib import Path
import signal
import socket
import sys
import threading
import time

# benchmark.py is one directory up.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from benchmark import RPC_TIMEOUT_SECONDS, Tracker, process_cpu, start_daemon
from swarm_benchmark import (MIB, PEER_PORT, PEER_TRANSPORTS, POLL_SECONDS, RPC_PORT, add_default_route, add_torrent,
                             check_source_address, connection_rows, daemon_connections, read_json, write_json)

FIELDS = ["downloaded_ever", "corrupt_ever", "left_until_done", "total_size", "piece_size", "rate_download", "error",
          "error_string", "peers"]
# tr_stat::Error: a tracker warning or error is tried again; a local error ends the download.
LOCAL_ERROR = 3

stop_requested = threading.Event()


def leech_report(name, seed, times, state, outcome, error, cpu, samples, seen, encryption):
    """peer.py's report of one leecher. times: event -> (wall clock, monotonic clock)."""
    def between(first, last):
        return times[last][1] - times[first][1] if first in times and last in times else None
    size = state.get("total_size", 0)
    payload = state.get("downloaded_ever", 0)
    corrupt = state.get("corrupt_ever", 0)
    seconds = between("first_byte", "finished")
    return {
        "name": name, "outcome": outcome, "error": error, "seed": f"{seed['address']}:{seed['port']}",
        "times": {event: wall for event, (wall, _) in times.items()},
        "seconds": {"added_to_connected": between("added", "connected"),
                    "connected_to_first_byte": between("connected", "first_byte"),
                    "first_byte_to_finished": seconds,
                    "connected_to_finished": between("connected", "finished")},
        "payload_bytes": payload, "total_bytes": None, "wanted_bytes": size,
        "done_bytes": size - state.get("left_until_done", size), "failed_bytes": corrupt, "redundant_bytes": None,
        "mib_per_second": payload / seconds / MIB if seconds else None,
        "hash_failures": math.ceil(corrupt / state["piece_size"]) if corrupt else 0,
        "peers": sorted({peer for peer, _, _ in seen}), "encryption": sorted(encryption),
        "connections": connection_rows(seen), "cpu": cpu, "sequential": False,
        "download_limit_bytes_per_second": 0, "piece_order_displacement": None, "samples": samples,
    }


def run_over(results):
    return stop_requested.is_set() or (results / "done").exists()


def now():
    return time.time(), time.monotonic()


def download(args, name, stack):
    results = args.results
    tracker = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), Tracker))
    threading.Thread(target=tracker.serve_forever, daemon=True).start()
    stack.callback(tracker.shutdown)
    (results / "leechers").mkdir(exist_ok=True)
    if args.transport != "tcp":
        add_default_route(args.route_helper)
    process, rpc, download_dir = start_daemon(stack, args.daemon, args.download_dir, results / "leechers", name,
                                              RPC_PORT, PEER_PORT, encryption=args.encryption,
                                              transport=args.transport,
                                              # /downloads is a tmpfs.
                                              preallocation=0)
    if args.transport != "tcp":
        check_source_address(results / "leechers" / f"{name}.log", process)
    while (seed := read_json(results / "seed.json")) is None:
        if run_over(results):
            return
        time.sleep(POLL_SECONDS)
    tracker.peer_address, tracker.peer_port = seed["address"], seed["port"]
    cpu_start = process_cpu(process.pid)
    times = {"added": now()}
    torrent_id = add_torrent(rpc, results / "payload.torrent", download_dir)
    rpc.call("torrent_set", ids=[torrent_id], tracker_list=f"http://127.0.0.1:{tracker.server_port}/announce")
    state, samples, seen, encryption = {}, [], set(), set()
    outcome = error = None
    deadline = time.monotonic() + seed["timeout_seconds"]
    next_sample = time.monotonic()
    while outcome is None:
        # A reply that is slow on a loaded host is no failure while the run has time.
        state = rpc.call("torrent_get", timeout=max(deadline - time.monotonic(), RPC_TIMEOUT_SECONDS),
                         ids=[torrent_id], fields=FIELDS)["torrents"][0]
        seen |= daemon_connections(state["peers"])
        encryption |= {"rc4" if peer["is_encrypted"] else "plaintext" for peer in state["peers"]}
        if seen:
            times.setdefault("connected", now())
        if state["downloaded_ever"] > 0:
            times.setdefault("first_byte", now())
        if state["total_size"] and not state["left_until_done"]:
            times.setdefault("first_byte", now())
            times.setdefault("finished", now())
        if time.monotonic() >= next_sample or "finished" in times:
            next_sample = time.monotonic() + 1
            samples.append({"time": time.time(), "payload_bytes": state["downloaded_ever"],
                            "done_bytes": state["total_size"] - state["left_until_done"],
                            "payload_rate": state["rate_download"], "peers": len(state["peers"])})
        if "finished" in times:
            outcome = "finished"
        elif state["error"] == LOCAL_ERROR:
            outcome, error = "error", state["error_string"]
        elif time.monotonic() >= deadline:
            outcome = "timeout"
        elif run_over(results):
            outcome = "stopped"
        else:
            time.sleep(POLL_SECONDS / 2)
    cpu_end = process_cpu(process.pid)
    # A stopped torrent serves no one.
    rpc.call("torrent_stop", ids=[torrent_id])
    report = leech_report(name, seed, times, state, outcome, error,
                          {key: cpu_end[key] - cpu_start[key] for key in cpu_start}, samples, seen, encryption)
    write_json(results / "peers" / f"{name}.json", report)
    print(f"{name}: {outcome}, {report['payload_bytes']} bytes", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", type=Path, required=True, help="Rendezvous and results directory")
    parser.add_argument("--download-dir", type=Path, required=True,
                        help="Where the daemon keeps its settings and the download")
    parser.add_argument("--encryption", choices=["preferred", "allowed", "required"], default="preferred")
    parser.add_argument("--transport", choices=PEER_TRANSPORTS, default="tcp")
    parser.add_argument("--name", help="Report name (default: the host name)")
    parser.add_argument("--route-helper", type=Path, default=Path("/build/swarm-route"))
    parser.add_argument("--daemon", type=Path, default=Path("/build/daemon/retransmission-daemon"))
    args = parser.parse_args()
    name = args.name or socket.gethostname()
    signal.signal(signal.SIGTERM, lambda *_: stop_requested.set())
    signal.signal(signal.SIGINT, lambda *_: stop_requested.set())
    (args.results / "peers").mkdir(exist_ok=True)
    with ExitStack() as stack:
        try:
            download(args, name, stack)
        except Exception as error:
            write_json(args.results / "peers" / f"{name}.json", {"name": name, "outcome": "error", "error": repr(error)})
            raise
        # A container that exits stops the run.
        while not run_over(args.results):
            time.sleep(POLL_SECONDS)


if __name__ == "__main__":
    main()
