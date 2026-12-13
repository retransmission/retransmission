"""Run one libtorrent peer of the swarm rig: a leecher, or a seed.

Usage
-----
    python3 peer.py --role leech --results /results --download-dir /downloads
    python3 peer.py --role seed --results /results --payload-dir /library/payload
    python3 peer.py --role seed --results /results --payload-dir /payload --connect --upload-mbit 100
    python3 peer.py --role leech --results /results --download-dir /downloads --download-mbit 60
    python3 peer.py --role leech --results /results --download-dir /downloads --transport utp
    python3 peer.py --help

Needs Python 3.11+ and libtorrent's Python bindings (Debian: python3-libtorrent).
Imports nothing else outside the standard library, so this directory can
move to another repository as it is.

Rendezvous
----------
Peers coordinate through files in --results. Each file that another process
waits for is written under a temporary name and renamed into place.

- payload.torrent: the torrent. A seed waits for it.
- seed.json: the seed's address and port, written once the seed serves. Its
  `time` is the starting line, and `timeout_seconds` is how long each
  leecher has to download.
- downloader.json: the same for a run where the daemon under test downloads
  from libtorrent seeds. Each seed connects to the address in it.
- seeds/<name>.json: one seed's address, port and upload limit, written once
  it serves. From the starting line on it also holds the seed's upload and
  CPU totals since then and its connections, rewritten every second; the
  last, with `final` true, comes once the run is over.
- peers/<name>.json: one leecher's report, written when it has finished or
  has given up.
- done: the run is over. Every peer exits.

The leech role adds the torrent once seed.json appears, connects to the seed,
and keeps what it downloads, no faster than --download-mbit. Once finished it
pauses, so it serves no one.
The seed role adds the torrent from the payload in --payload-dir, announces
itself in seeds/ once it serves, and counts its totals from the starting
line on. With --connect it waits for downloader.json instead of seed.json,
and connects to that address.

Neither role finds peers by itself: no tracker, DHT, local service
discovery, UPnP or NAT-PMP. PEX comes from one of libtorrent's default
plugins, and the session starts without them.

--transport picks the peer transports, each on in both directions: TCP
alone, µTP alone, or both, where libtorrent chooses. Each report lists
every connection that completed the handshake, with its transport, from a
look at the torrent's peers at least every 0.1 s.

Wall-clock times line up events across processes; durations within one
process use the monotonic clock.
"""

import argparse
import json
import os
from pathlib import Path
import signal
import socket
import threading
import time

import libtorrent as lt

MIB = 1024 * 1024
POLL_SECONDS = 0.1

# Transmission's encryption modes in libtorrent's terms:
# (outgoing policy, incoming policy, allowed level, prefer RC4)
ENCRYPTION = {
    "required": (lt.enc_policy.forced, lt.enc_policy.forced, lt.enc_level.rc4, True),
    "preferred": (lt.enc_policy.enabled, lt.enc_policy.enabled, lt.enc_level.both, True),
    # Transmission opens plaintext connections in this mode and accepts either.
    "allowed": (lt.enc_policy.disabled, lt.enc_policy.enabled, lt.enc_level.both, False),
}

# PEER_TRANSPORT in libtorrent's terms: (TCP, µTP).
TRANSPORTS = {"tcp": (True, False), "utp": (False, True), "both": (True, True)}
# libtorrent's peer_info::utp_socket flag, which the Python bindings do not name.
UTP_SOCKET = 1 << 17

ALERTS = (lt.alert.category_t.status_notification | lt.alert.category_t.error_notification
          | lt.alert.category_t.storage_notification | lt.alert.category_t.connect_notification
          | lt.alert.category_t.peer_notification | lt.alert.category_t.piece_progress_notification)

stop_requested = threading.Event()


def session_settings(listen, encryption, transport="tcp"):
    out_policy, in_policy, level, prefer_rc4 = ENCRYPTION[encryption]
    tcp, utp = TRANSPORTS[transport]
    return {
        "listen_interfaces": listen,
        "enable_dht": False, "enable_lsd": False, "enable_upnp": False, "enable_natpmp": False,
        "enable_incoming_tcp": tcp, "enable_outgoing_tcp": tcp,
        "enable_incoming_utp": utp, "enable_outgoing_utp": utp,
        "out_enc_policy": int(out_policy), "in_enc_policy": int(in_policy),
        "allowed_enc_level": int(level), "prefer_rc4": prefer_rc4,
        "alert_mask": int(ALERTS),
    }


def new_session(listen, encryption, transport="tcp"):
    # No flags: without add_default_plugins there is no ut_pex.
    return lt.session(session_settings(listen, encryption, transport), 0)


def rate_limit(mbit):
    """Megabits per second as libtorrent's bytes per second; 0 is no limit."""
    return round(mbit * 1_000_000 / 8)


def limit_rate(session, setting, bytes_per_second):
    """Caps every peer at bytes_per_second, 0 being no cap; setting: upload_rate_limit or download_rate_limit.

    Returns the cap that libtorrent holds, which is 0 for one it cannot hold.
    """
    if bytes_per_second:
        session.apply_settings({setting: bytes_per_second})
        # libtorrent's default filter puts peers on private networks, such as
        # the rig's, in a local peer class that the session's rate limit skips.
        every_peer = lt.ip_filter()
        every_peer.add_rule("0.0.0.0", "255.255.255.255", 1 << lt.session.global_peer_class_id)
        every_peer.add_rule("::", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", 1 << lt.session.global_peer_class_id)
        session.set_peer_class_filter(every_peer)
    return session.get_settings()[setting]


def write_json(path, value):
    path = Path(path)
    temporary = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    os.replace(temporary, path)


def run_over(results):
    return stop_requested.is_set() or (results / "done").exists()


def wait_for_json(path, results):
    """Return the parsed file once it appears, or None once the run is over."""
    while not run_over(results):
        try:
            return json.loads(path.read_text())
        except FileNotFoundError:
            time.sleep(POLL_SECONDS)
    return None


def endpoint_text(endpoint):
    address, port = endpoint
    return f"{address}:{port}"


def connections(handle):
    """(peer, transport, incoming) of each of the torrent's connections that has completed the handshake."""
    return {(endpoint_text(peer.ip), "utp" if peer.flags & UTP_SOCKET else "tcp",
             not peer.flags & lt.peer_info.outgoing_connection)
            for peer in handle.get_peer_info()
            if not peer.flags & (lt.peer_info.connecting | lt.peer_info.handshake)}


def connection_rows(seen):
    return [{"peer": peer, "transport": transport, "incoming": incoming}
            for peer, transport, incoming in sorted(seen)]


def cpu_times():
    times = os.times()
    return {"user_seconds": times.user, "system_seconds": times.system}


def cpu_delta(before, after):
    return {key: after[key] - before[key] for key in before}


def durations(events):
    """Seconds between a leecher's events, from the monotonic clock."""
    def between(first, last):
        if first in events and last in events:
            return events[last][1] - events[first][1]
        return None
    return {"added_to_connected": between("added", "connected"),
            "connected_to_first_byte": between("connected", "first_byte"),
            "first_byte_to_finished": between("first_byte", "finished"),
            "connected_to_finished": between("connected", "finished")}


def piece_order_displacement(finished):
    """Mean distance between each piece's index and its place in the finishing order, over the piece count.

    0 is strictly in index order; random order averages about a third.
    """
    if not finished:
        return None
    return sum(abs(rank - index) for rank, index in enumerate(finished)) / len(finished) ** 2


def leech_report(name, seed, events, status, hash_failures, peers, encryption, samples, outcome, error, cpu,
                 sequential=False, finished_pieces=(), seen=(), download_limit=0):
    spans = durations(events)
    seconds = spans["first_byte_to_finished"]
    payload = status["payload_bytes"]
    return {
        "name": name, "libtorrent": lt.__version__, "outcome": outcome, "error": error,
        "seed": endpoint_text((seed["address"], seed["port"])),
        # Wall-clock times, to line up with the starting line in seed.json.
        "times": {event: wall for event, (wall, _) in events.items()},
        "seconds": spans,
        **status,
        "mib_per_second": payload / seconds / MIB if seconds else None,
        "hash_failures": hash_failures,
        "peers": sorted(peers),
        "encryption": sorted(encryption),
        "connections": connection_rows(seen),
        "cpu": cpu,
        "sequential": sequential,
        "download_limit_bytes_per_second": download_limit,
        "piece_order_displacement": piece_order_displacement(finished_pieces),
        "samples": samples,
    }


def status_counters(status):
    return {"payload_bytes": status.total_payload_download, "total_bytes": status.total_download,
            "wanted_bytes": status.total_wanted, "done_bytes": status.total_wanted_done,
            "failed_bytes": status.total_failed_bytes, "redundant_bytes": status.total_redundant_bytes}


def sample(status):
    return {"time": time.time(), "payload_bytes": status.total_payload_download,
            "done_bytes": status.total_wanted_done, "payload_rate": status.download_payload_rate,
            "peers": status.num_peers}


def now():
    return time.time(), time.monotonic()


def mark_finished(events):
    # A download that completes between two polls has its first byte then too.
    stamp = now()
    events.setdefault("first_byte", stamp)
    events.setdefault("finished", stamp)


def leech(args):
    results = args.results
    name = args.name or socket.gethostname()
    session = new_session(args.listen, args.encryption, args.transport)
    seed = wait_for_json(results / "seed.json", results)
    if seed is None:
        print(f"{name}: the run ended before the starting line", flush=True)
        return
    (results / "peers").mkdir(exist_ok=True)
    try:
        download(args, name, session, seed)
    except Exception as error:
        write_json(results / "peers" / f"{name}.json", {"name": name, "outcome": "error", "error": repr(error)})
        raise
    while not run_over(results):
        time.sleep(POLL_SECONDS)


def download(args, name, session, seed):
    results = args.results
    cpu_start = cpu_times()
    limit = limit_rate(session, "download_rate_limit", rate_limit(args.download_mbit))
    params = lt.add_torrent_params()
    params.ti = lt.torrent_info(str(results / "payload.torrent"))
    params.save_path = str(args.download_dir)
    if args.sequential:
        params.flags |= lt.torrent_flags.sequential_download
    handle = session.add_torrent(params)
    events = {"added": now()}
    seed_address = seed["address"]
    handle.connect_peer((seed_address, seed["port"]))
    peers, encryption, seen, samples, finished_pieces = set(), set(), set(), [], []
    hash_failures = 0
    error = None
    outcome = None
    deadline = time.monotonic() + seed["timeout_seconds"]
    next_sample = next_look = time.monotonic()
    while outcome is None:
        session.wait_for_alert(int(POLL_SECONDS * 1000))
        for alert in session.pop_alerts():
            if isinstance(alert, lt.hash_failed_alert):
                hash_failures += 1
            elif isinstance(alert, lt.piece_finished_alert):
                finished_pieces.append(alert.piece_index)
            elif isinstance(alert, (lt.peer_connect_alert, lt.incoming_connection_alert)):
                peers.add(endpoint_text(alert.endpoint))
            elif isinstance(alert, (lt.file_error_alert, lt.torrent_error_alert)):
                error = alert.message()
        # After every batch of alerts until the seed's connection, so that it comes no later than the first byte.
        if "connected" not in events or time.monotonic() >= next_look:
            next_look = time.monotonic() + POLL_SECONDS
            seen |= connections(handle)
            # A connection, not an attempt: one over µTP can go unanswered, and libtorrent then tries TCP.
            if any(peer.rpartition(":")[0] == seed_address for peer, _, _ in seen):
                events.setdefault("connected", now())
        # Without the optional fields, which cost a walk over every piece.
        status = handle.status(0)
        if status.total_payload_download > 0:
            events.setdefault("first_byte", now())
        if status.is_finished:
            mark_finished(events)
        if time.monotonic() >= next_sample or "finished" in events:
            next_sample = time.monotonic() + 1
            samples.append(sample(status))
            for peer in handle.get_peer_info():
                peers.add(endpoint_text(peer.ip))
                encryption.add("rc4" if peer.flags & lt.peer_info.rc4_encrypted else "plaintext")
        if "finished" in events:
            outcome = "finished"
        elif error is not None:
            outcome = "error"
        elif time.monotonic() >= deadline:
            outcome = "timeout"
        elif run_over(results):
            outcome = "stopped"
    handle.pause()
    report = leech_report(name, seed, events, status_counters(handle.status()), hash_failures, peers, encryption,
                          samples, outcome, error, cpu_delta(cpu_start, cpu_times()), args.sequential, finished_pieces,
                          seen, limit)
    write_json(results / "peers" / f"{name}.json", report)
    print(f"{name}: {outcome}, {report['payload_bytes']} bytes, {hash_failures} hash failures", flush=True)


def seed(args):
    results = args.results
    name = args.name or socket.gethostname()
    report = results / "seeds" / f"{name}.json"
    report.parent.mkdir(exist_ok=True)
    session = new_session(f"0.0.0.0:{args.port}", args.encryption, args.transport)
    torrent = results / "payload.torrent"
    while not torrent.exists():
        if run_over(results):
            return
        time.sleep(POLL_SECONDS)
    limit = limit_rate(session, "upload_rate_limit", rate_limit(args.upload_mbit))
    params = lt.add_torrent_params()
    params.ti = lt.torrent_info(str(torrent))
    params.save_path = str(args.payload_dir)
    if args.verify_mode == "fast":
        # Each piece is checked against its hash the first time a peer asks for it.
        params.flags |= lt.torrent_flags.seed_mode
    handle = session.add_torrent(params)
    serving = {"name": name, "address": args.address, "libtorrent": lt.__version__,
               "upload_limit_bytes_per_second": limit}
    # The orchestrator times this wait, and ends the run when it gives up.
    while not ((status := handle.status(0)).is_seeding and session.is_listening()):
        if run_over(results):
            return
        if status.errc.value():
            write_json(report, {**serving, "error": status.errc.message(), "final": True})
            raise RuntimeError(status.errc.message())
        time.sleep(POLL_SECONDS)
    serving["port"] = session.listen_port()
    # The starting line waits for this, so a cache eviction can follow the check of every piece.
    write_json(report, {**serving, "error": None, "final": False})
    print(f"{name}: serving on {args.address}:{serving['port']}", flush=True)
    start = wait_for_json(results / ("downloader.json" if args.connect else "seed.json"), results)
    if start is None:
        return
    if args.connect:
        handle.connect_peer((start["address"], start["port"]))
    cpu_start = cpu_times()
    upload_start = handle.status(0).total_payload_upload
    started = time.monotonic()
    peers, seen = set(), set()
    error = None

    def stats(final):
        status = handle.status(0)
        for peer in handle.get_peer_info():
            peers.add(endpoint_text(peer.ip))
        return {**serving, "time": time.time(), "seconds": time.monotonic() - started,
                "uploaded_payload_bytes": status.total_payload_upload - upload_start,
                "uploaded_bytes": status.total_upload, "peers": sorted(peers), "connections": connection_rows(seen),
                "cpu": cpu_delta(cpu_start, cpu_times()), "error": error, "final": final}

    while not run_over(results):
        write_json(report, stats(False))
        for _ in range(10):
            if run_over(results):
                break
            for alert in session.pop_alerts():
                if isinstance(alert, (lt.peer_connect_alert, lt.incoming_connection_alert)):
                    peers.add(endpoint_text(alert.endpoint))
                elif isinstance(alert, (lt.file_error_alert, lt.torrent_error_alert)):
                    error = alert.message()
            seen.update(connections(handle))
            time.sleep(POLL_SECONDS)
    write_json(report, stats(True))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--role", choices=["leech", "seed"], required=True)
    parser.add_argument("--results", type=Path, required=True, help="Rendezvous and results directory")
    parser.add_argument("--encryption", choices=sorted(ENCRYPTION), default="preferred")
    parser.add_argument("--transport", choices=list(TRANSPORTS), default="tcp",
                        help="Peer transports, each on in both directions: tcp, utp, or both")
    parser.add_argument("--download-dir", type=Path, help="Leech: where the download goes")
    parser.add_argument("--listen", default="0.0.0.0:6881", help="Leech: libtorrent listen_interfaces")
    parser.add_argument("--name", help="Report name (default: the host name)")
    parser.add_argument("--sequential", choices=["0", "1"], default="0",
                        help="Leech: 1 downloads pieces in index order (libtorrent's sequential_download)")
    parser.add_argument("--download-mbit", type=float, default=0,
                        help="Leech: download limit in megabits per second, protocol overhead included; 0 is none")
    parser.add_argument("--payload-dir", type=Path, help="Seed: the directory that holds the payload")
    parser.add_argument("--address", help="Seed: the address leechers connect to (default: the host name's)")
    parser.add_argument("--port", type=int, default=51413, help="Seed: listening port")
    parser.add_argument("--verify-mode", choices=["fast", "full"], default="fast",
                        help="Seed: fast trusts the payload and checks each piece on first upload; "
                             "full checks every piece before serving")
    parser.add_argument("--connect", action="store_true",
                        help="Seed: connect to the downloader in downloader.json instead of waiting for leechers")
    parser.add_argument("--upload-mbit", type=float, default=0,
                        help="Seed: upload limit in megabits per second, protocol overhead included; 0 is none")
    args = parser.parse_args()
    if args.role == "leech" and args.download_dir is None:
        parser.error("the leech role needs --download-dir")
    if args.role == "seed" and args.payload_dir is None:
        parser.error("the seed role needs --payload-dir")
    if args.upload_mbit < 0 or args.download_mbit < 0:
        parser.error("rate limits cannot be negative")
    args.sequential = args.sequential == "1"
    args.address = args.address or socket.gethostbyname(socket.gethostname())
    signal.signal(signal.SIGTERM, lambda *_: stop_requested.set())
    signal.signal(signal.SIGINT, lambda *_: stop_requested.set())
    (leech if args.role == "leech" else seed)(args)


if __name__ == "__main__":
    main()
