# Swarm benchmark

`run-swarm.sh` measures our daemon against libtorrent peers, or uploading
also against itself, each peer in a container of its own. In the upload
direction, N leechers download one
torrent from a single seed under test: Retransmission's daemon, or
libtorrent itself as a baseline. It answers two questions: does the seed
serve correct bytes to many peers at once, and how fast does it serve them
while its session thread stays responsive. In the download direction, the
daemon downloads the torrent from N libtorrent seeds, which may have upload
caps: how fast, at what CPU and memory cost, and how evenly the seeds share
the work. [`run.sh`](../README.md) measures one daemon downloading from
another.

Run the commands from the repository root. [../README.md](../README.md)
describes the settings that work as they do for `run.sh`.

```sh
bash tools/profiling/swarm/run-swarm.sh
BLOCK_PROFILING=OFF LEECHERS=16 DISK_IO_WORKERS=4 bash tools/profiling/swarm/run-swarm.sh
BLOCK_PROFILING=OFF LEECHERS=16 LEECHER_DOWNLOAD_MBIT=60 bash tools/profiling/swarm/run-swarm.sh
BLOCK_PROFILING=OFF SEED_CLIENT=libtorrent bash tools/profiling/swarm/run-swarm.sh
BLOCK_PROFILING=OFF PEER_TRANSPORT=utp bash tools/profiling/swarm/run-swarm.sh --leech-client retransmission
BLOCK_PROFILING=OFF DIRECTION=download SEEDS=8 SEED_UPLOAD_MBIT=40 bash tools/profiling/swarm/run-swarm.sh
BLOCK_PROFILING=OFF PEER_TRANSPORT=utp bash tools/profiling/swarm/run-swarm.sh
```

## How a run works

- Two images. The `benchmark` service runs the daemon image that `run.sh`
  builds, with `swarm_benchmark.py` as its entry point. `peer/` builds the
  peer image: Debian's `python3-libtorrent` and `peer/peer.py`. libtorrent
  exists only in that image, and `peer/` uses nothing else from this
  repository.
- The `setup` service, in the daemon image, generates a deterministic
  payload in the library (the seed's copy) and makes a torrent with no
  tracker. The `benchmark` service waits for it, then either seeds the
  torrent with the daemon or waits for the `baseline-seed` container to seed
  it. Neither the payload nor the torrent costs the measured containers any
  CPU, memory or disk bandwidth. The setup container stays up until the run
  ends, because a tmpfs volume lasts only while a container has it mounted.
- With `LEECH_CLIENT=retransmission` each leecher runs our daemon instead,
  from the daemon image, with `swarm_leecher.py`. The daemon has no RPC to
  add a peer, so each leecher's tracker on localhost gives it the seed's
  address. libtorrent is slow over µTP with one connection: on one host,
  1 GiB over µTP from a daemon seed went at 31 MiB/s to one libtorrent
  leecher and at 224 MiB/s to one daemon leecher, from the starting line to
  the finish.
- Once the seed serves, the orchestrator writes `seed.json`, the starting
  line; the baseline seed says it serves in `seeds/<container>.json`. Each
  leecher connects to the address in `seed.json`, downloads into a tmpfs of
  its own with hash checks on, and pauses once finished, so it serves no one.
- In the download direction, setup writes the payload to a tmpfs volume
  instead, and every `seed` container serves it, mounted read-only. The
  daemon adds the torrent with no peers. Once every seed serves, the
  orchestrator writes `downloader.json`, the starting line, and each seed
  connects to the daemon's address in it: the daemon has no RPC to add a
  peer, and there is no tracker. The daemon downloads into the library.
- Every byte must come from a peer under test: no client uses DHT, LSD,
  PEX, UPnP or NAT-PMP, or a tracker other than a daemon leecher's own on
  localhost, and every leecher and libtorrent seed reports every peer it saw.
- The containers share one directory per run, which is both rendezvous and
  results. Leechers stay up until the orchestrator ends the run, because
  any container's exit stops the others.

## Settings

| Variable | Flag | Default | Meaning |
| :-- | :-- | :-- | :-- |
| `DIRECTION` | | `upload` | or `download`: the daemon downloads from libtorrent seeds |
| `LEECHERS` | | 4 | upload: 1 to 50, the daemon's per-torrent peer limit |
| `LEECHER_DOWNLOAD_MBIT` | | none | upload: each leecher's download cap in Mbit/s (libtorrent's `download_rate_limit`), to measure the seed at realistic rates rather than at loopback speed |
| `SEED_CLIENT` | | `retransmission` | upload: or `libtorrent`, the baseline |
| `LEECH_CLIENT` | `--leech-client` | `libtorrent` | upload: or `retransmission`, our daemon; it takes neither `LEECHER_DOWNLOAD_MBIT` nor `SEQUENTIAL` |
| `EVICT_CACHE` | | 0 | upload: 1 drops the payload from the page cache just before the starting line; needs `bind` and `SEED_VERIFY_MODE=full` |
| `SEEDS` | | 4 | download: 1 to 50 libtorrent seeds |
| `SEED_UPLOAD_MBIT` | | none | download: each seed's upload cap in Mbit/s (libtorrent's `upload_rate_limit`) |
| `FAST_SEED_UPLOAD_MBIT` | | none | download: one seed's cap instead, 0 for none: one fast seed among slow ones |
| `WORK_STORAGE` | `--storage` | `tmpfs` | the library in RAM, or `bind` for `WORK_DIRECTORY` |
| `BLOCK_PROFILING` | `--block-profiling` | `ON` | as for `run.sh`; measure throughput with `OFF` |
| `DISK_IO_WORKERS` | `--disk-io-workers` | 2 | the daemon under test; daemon leechers keep 2 |
| `PEER_ENCRYPTION` | `--encryption` | `preferred` | the seed's and leechers' mode |
| `PEER_TRANSPORT` | | `tcp` | or `utp`, or `both`: see [Peer transport](#peer-transport) |
| `SIZE_MIB` | | 1024 | payload size |
| `FILES` | | 1 | up to 10000: splits the payload into that many files in one directory, whose sizes differ by at most a byte |
| `PIECE_SIZE_KIB` | | 256 | |
| `SEED_VERIFY_MODE` | | `fast` | `full` checks every piece before the starting line; `fast` puts a libtorrent seed in its seed mode |
| `TIMEOUT` | | 180 | seconds for seed preparation, and again for each download and for the forced verify |
| `BUILD_JOBS` | | 2 | as for `run.sh` |
| `WORK_DIRECTORY` | | `tools/profiling/work` | the `bind` library; a temporary subdirectory is used and removed |
| `SEQUENTIAL` | | 0 | upload: 1 has every leecher download pieces in index order (libtorrent's `sequential_download`) |
| `SYNC_ON_CLOSE` | | 0 | download: 1 makes the daemon `fdatasync()` each file it wrote before closing it |
| `WRITE_PACE_MIB_PER_SECOND` | | none | download: the daemon's writes of the torrent go no faster than this, as onto a slow disk |
| `RTT_MS` | `--rtt-ms` | none | delay on all that our daemon's container sends from the starting line (`netem`), which adds it to each round trip; not with the baseline seed |
| `IO_DELAY_MS` | | none | each blocking read or write of the torrent by the daemon waits this long first, as on a network mount |
| `DAEMON_MEMORY_MIB` | | none | memory limit on the daemon's container, swap not allowed |
| `DAEMON_CPUS` | | none | CPU limit on the daemon's container, in CPUs |
| `READ_MIB_PER_SECOND`, `READ_IOPS` | | none | `bind` only, and `EVICT_CACHE=1` to upload or `DAEMON_MEMORY_MIB` to download: caps on the daemon container's reads from the disk behind `WORK_DIRECTORY` |
| `WRITE_MIB_PER_SECOND`, `WRITE_IOPS` | | none | `bind`, `SYNC_ON_CLOSE=1` and `FILES` above 64 only: caps on the daemon container's writeback to that disk |

Important: RAM use is about (`LEECHERS` + 1) x `SIZE_MIB`, because every
leecher keeps what it downloads in RAM and so does a `tmpfs` library. With
`bind` storage it is `LEECHERS` x `SIZE_MIB`. In the download direction the
seeds share one copy in RAM, so it is 2 x `SIZE_MIB`, or `SIZE_MIB` with
`bind`. The setup compares this with the host's available memory before
generating the payload.

Each direction refuses the other's settings, and the baseline seed refuses
the daemon's limits: a setting that would not apply fails before any
container starts.

`EVICT_CACHE=1` makes the first read of each block come from the disk.
`evict_cache` in `metrics.json` records the payload's page-cache bytes
before eviction, and the run fails if any of the payload stays cached. It
needs `SEED_VERIFY_MODE=full`, and the eviction follows that check: in
`fast` mode either seed reads each piece from the disk to check it just
before serving it, which puts the piece back in the cache.

## Peer transport

Run benchmarks over both `tcp` and `utp`. Most clients in real swarms are
built on libtorrent, which tries µTP first, so µTP is the common case.
`PEER_TRANSPORT` applies to both directions and to the baseline seed:

| Value | Our daemon | libtorrent peers |
| :-- | :-- | :-- |
| `tcp` | µTP off | µTP off |
| `utp` | µTP and TCP on | µTP on; TCP off, incoming and outgoing |
| `both` | µTP and TCP on | µTP and TCP on |

- Our daemon sends no UDP to another host until it finds its source
  address by routing to a public address, so for `utp` and `both`
  run-swarm.sh gives its container an on-link default route
  (`compose.swarm.route.yaml`, `swarm_route.c`). Packets for outside
  addresses still go nowhere: no host on the internal network answers for
  them. Every daemon in the rig has empty `ip_endpoints_ipv4` and
  `ip_endpoints_ipv6`, so it does not look up its global address.
- `utp` leaves our seed or downloader at its default transports, as in
  `both`. A TCP connection needs both ends, and the other end neither opens
  nor accepts one: daemon leechers have TCP off, as libtorrent peers do.
- The downloading end opens every connection: leechers connect to the seed,
  and seeds connect to the downloader. With libtorrent peers, `both` so
  shows libtorrent's choice: it tries µTP first with a peer that has not
  failed over µTP, and TCP only once a µTP attempt goes unanswered, about
  4 s later. With daemon leechers it shows our daemon's choice.
- Each libtorrent peer lists its connections that completed the handshake,
  with transport and direction, from a look at its peers at least every
  0.1 s. The orchestrator reads our daemon's from
  `torrent_get` `peers` (`is_utp`, `is_incoming`) once a second, so a
  connection shorter than that can go unseen there.
- µTP needs UDP between the containers, which the rig's network carries.
  Our daemon runs every µTP connection over one UDP socket, and asks for
  4 MiB of receive buffer and 1 MiB of send buffer; it gets no more than
  `net.core.rmem_max` and `net.core.wmem_max`, which the daemon's
  `transports` records.
- Every other setting works over either transport. `SEED_UPLOAD_MBIT` and
  `LEECHER_DOWNLOAD_MBIT` cap µTP as they cap TCP.

## Limits on the daemon

`DAEMON_MEMORY_MIB`, `DAEMON_CPUS` and the read and write caps are cgroup
v2 limits on the `benchmark` container, which run-swarm.sh writes to
`compose.limits.yaml` in the results. The IO caps act on the whole disk
behind `WORK_DIRECTORY`, because the kernel refuses them on a partition.

- What they limit: the daemon, and the orchestrator that shares its
  container. `orchestrator` in `metrics.json` has the orchestrator's CPU
  seconds over the transfer and its peak resident size, so its share of the
  limits shows. The setup container generates the payload and the torrent,
  so neither counts against a limit.
- A memory limit has to exceed the daemon's own memory while it seeds,
  which grows with its leechers. On this rig's host, 128 MiB held 8
  leechers of 512 MiB (`RssAnon` at most 69 MiB) and 72 MiB did not;
  256 MiB did not hold 16 leechers of 2 GiB at any worker count.
- Proof that they are in effect: before the daemon starts, the orchestrator
  reads the container's `memory.max`, `memory.swap.max`, `cpu.max` and
  `io.max`, records them in `limits`, and fails unless each holds what was
  asked.
- Proof that they bind: `container` holds what the container's cgroup
  counted over the transfer: CPU periods throttled, `memory.events`,
  `memory.stat` at the end, and with `bind` storage the library disk's
  bytes and operations read and written, per second. Its peak memory spans
  the container's life. In a baseline run the seed has a container of its
  own, so `container` covers the orchestrator alone.
  `payload_page_cache` has the payload's page-cache bytes at the starting
  line and at the end of the transfer, from `mincore(2)`.
- The read caps throttle buffered reads, not only direct IO: a page-cache
  miss reads in the reader's cgroup. On this rig's host, a 200 MiB cold
  file read with `dd` took 9.9 s at a 20 MiB/s cap and 0.05 s without; at
  200 IOPS, 16 KiB reads moved 25 MiB/s, one 128 KiB readahead per
  operation.
- Important: the write caps throttle writeback, not the writes that fill
  the page cache, so they cannot make the disk look slow to the daemon's
  buffered writes. On this rig's host, `dd` wrote 200 MiB in 0.03 s under
  a 20 MiB/s cap and `sync` then took 10 s. Under a 1 GiB memory limit,
  600 MiB stayed dirty after the write returned: the kernel did not hold
  the writer back. A write larger than the memory limit got the container
  OOM-killed rather than slowed (600 MiB under 256 MiB; 1 GiB under
  512 MiB). Only `fdatasync()` waits for writeback, so the write caps need
  `SYNC_ON_CLOSE=1`; the daemon's memory while it downloads faster than
  its disk writes cannot be measured with them. `WRITE_PACE_MIB_PER_SECOND`
  paces the writes themselves instead.
- A memory limit counts the page cache the daemon fills. With `bind`
  storage, `EVICT_CACHE=1` and a payload larger than the limit, the payload
  stays mostly out of the cache for the whole run.
- Important: a read that the page cache answers never reaches the disk,
  so the read caps need the payload out of the cache. Uploading, the setup
  leaves it there: they need `EVICT_CACHE=1`. Downloading, the daemon reads
  back only what it just wrote: they need a `DAEMON_MEMORY_MIB` small
  enough to push that out; `container.io` shows how much reached the disk.
- The write caps also need `FILES` above 64, so that the daemon closes,
  and syncs, files throughout the download: see `SYNC_ON_CLOSE` below.

One small run per limit showed each binding, the rest default,
`BLOCK_PROFILING=OFF`:

| Limit | Run | Evidence in `metrics.json` |
| :-- | :-- | :-- |
| `DAEMON_MEMORY_MIB=256` | 1 GiB, `bind`, `EVICT_CACHE=1` | payload cached: 0 MiB at the starting line, 125 MiB at the end; `memory.peak` 256.0 MiB; `memory.events` `max` 5563; 2 GiB read from the disk for 2 leechers |
| `DAEMON_CPUS=0.5` | 1 GiB, `tmpfs` | CPU throttled in 55% of periods; aggregate 187 MiB/s against 289 without the limit |
| `READ_MIB_PER_SECOND=40` | 512 MiB, `bind`, `EVICT_CACHE=1` | 40.0 MiB/s after the leecher's first byte |
| `READ_IOPS=100` | 256 MiB, `bind`, `EVICT_CACHE=1` | 12.2 MiB/s after the first byte: 100 readaheads of 128 KiB a second |
| `WRITE_MIB_PER_SECOND=20` | download 256 MiB from 2 seeds, `bind`, `FILES=100`, `SYNC_ON_CLOSE=1` | 20.4 MiB/s after the first piece; 423 `fdatasync()` calls taking 23.5 s between the threads that closed files |
| `WRITE_IOPS=50` | download 128 MiB, the same | 4.1 MiB/s after the first piece; 50 write IOPS over those 30 s |

The disk rates in `container.io` average over the whole transfer,
including the wait for the first byte.
- Downloading into a `tmpfs` library with a memory limit is refused: tmpfs
  pages the daemon writes count against the limit.

## Syscall shim

`SYNC_ON_CLOSE=1`, `WRITE_PACE_MIB_PER_SECOND` and `IO_DELAY_MS` preload
`swarm_shim.c`, which the daemon image builds as `/build/swarm-shim.so`,
into the daemon alone. With none set the daemon runs without it. The
orchestrator fails the run unless the daemon's `/proc/<pid>/maps` has the
shim exactly when a setting asks for it.

- `SYNC_ON_CLOSE=1`: `close()` of a regular file open for writing calls
  `fdatasync()` first, which the daemon does not do. It counts every such
  close, the daemon's own state files too. The daemon closes a torrent
  file once it completes or once more than 64 are open, so `FILES` above 64
  makes closes frequent. With fewer, the closes wait for files to complete,
  mostly near the end of the download, and the last comes after
  `download.seconds` stops.
- `WRITE_PACE_MIB_PER_SECOND`: each write to a torrent file first waits its
  turn on one clock for the whole daemon, which advances by the write's
  size over the rate, so the daemon's writes block as they do behind a full
  dirty-page cache on a slow disk, in steady state. It works without
  `SYNC_ON_CLOSE`. It does not model the page cache's own memory, nor the
  burst before the cache fills: the writes only wait.
- `IO_DELAY_MS`: each blocking read or write of a torrent file sleeps that
  long first, on its own thread, so operations in flight at once overlap
  their delays and throughput grows with them, as on a network mount at
  about that round trip. Non-blocking `preadv2(..., RWF_NOWAIT)` calls are
  not delayed. It does not model the server's cache, readahead, or metadata
  calls such as `open()` and `fstat()`.
- Both apply to regular files beneath the torrent's directory alone: the
  daemon's resume and settings files, its log and its sockets go untouched.
  They cover `read`, `readv`, `pread`, `preadv`, `preadv2`, `write`,
  `writev`, `pwrite`, `pwritev`, `pwritev2` and their 64-bit names, not
  `copy_file_range()`, `sendfile()` or `splice()`. The daemon calls
  `pread()` and `pwrite()` on torrent files, and `copy_file_range()` only to
  move a torrent's files to another filesystem, which the rig never asks
  for. Each call costs the daemon one more `fstat()` while one of the two is
  set.
- `shim` in `metrics.json`: whether it was loaded, and over the transfer the
  `fdatasync()` calls and their seconds, the writes it paced with their
  bytes and the seconds they waited, and the calls it delayed with the
  seconds they slept.
  Downloading, `shim.through_verify` also counts the closes when the forced
  verify stops the torrent.

| Run, 256 MiB, `bind` | Evidence in `metrics.json` |
| :-- | :-- |
| download from 2 seeds, `FILES=100`, `SYNC_ON_CLOSE=1` | 795 `fdatasync()` calls on close over the transfer, 0.35 s in all |

| Run | Evidence in `metrics.json` |
| :-- | :-- |
| download 1 GiB from 4 uncapped seeds, `bind`, `WRITE_PACE_MIB_PER_SECOND=30` | 29.7 MiB/s after the first piece; 3917 writes paced; `VmHWM` 120.0 MiB, `RssAnon` at most 103.8 MiB, against the default write budget of 64 MiB |
| the same without the pace | 425 MiB/s after the first piece; `VmHWM` 67.8 MiB, `RssAnon` at most 40.2 MiB |
| seed 2 GiB to 2 leechers, `bind`, `EVICT_CACHE=1`, `DAEMON_MEMORY_MIB=256`, `DISK_IO_WORKERS=1`, `IO_DELAY_MS=1` | 258 MiB/s after the last first byte; 11826 reads delayed, 11.8 s of the 15.8 s |
| the same with `DISK_IO_WORKERS=4` | 540 MiB/s |
| the same with 1 worker and no delay | 655 MiB/s |

The daemon reads about 300 KiB per call while seeding here, so a 1 ms
delay costs one worker more than half its rate, and four workers win most
of it back.

## Results

Each run writes `tools/profiling/results/swarm-<UTC time>/`:

- `metrics.json`, written only when every check passes: the settings, the
  daemon's and libtorrent's versions, the platform, the library's
  filesystem, and the sections below.
- `peers/<container>.json`: each leecher's report and its samples, about one
  a second. `seeds/<container>.json`: each libtorrent seed's report. Both
  are kept when a run fails. A daemon leecher also has
  `leechers/<container>.log`, and a `.csv` with `BLOCK_PROFILING=ON`.
- `transfer.jsonl`: the seed's upload total and peer counts once a second
  during the transfer, from `torrent_get` for our seed and from
  `seeds/<container>.json` for the baseline. For our daemon, a line for each
  poll (every 100 ms) also has that poll's `session_stats` round trip, and
  the once-a-second lines have its resident memory. Downloading, every line
  has the daemon's progress.
- `report.txt`: per-leecher times and rates, the seed's CPU per thread, and
  the block profile with `BLOCK_PROFILING=ON`.
- `setup.json` (where the payload is, and how long generating it and making
  the torrent took), `seed.log` or `leech.log`, `create.log`,
  `containers.log` (every container's output), `seed.csv` or `leech.csv`
  (block profile), and `failure.txt` when a run fails.

Times are seconds since the starting line. They come from wall clocks, which
the containers share with the host; durations within one process use its
monotonic clock.

- `leechers`: per leecher, when its connection to the seed completed the
  handshake, when it received its first payload byte, and when it finished;
  payload, failed and redundant bytes; MiB/s from first byte to finish; hash
  failures; every peer it saw; negotiated encryption;
  `download_limit_bytes_per_second`, the cap libtorrent holds, 0 for none;
  whether it downloaded sequentially, and `piece_order_displacement`: the
  mean distance between each piece's index and its place in the order the
  leecher finished them, over the piece count. 0 is index order and random
  order is about 0.33; two leechers of 256 MiB measured 0.32 and 0.34
  without `SEQUENTIAL` and 0.000 and 0.001 with it.
- `swarm.mib_per_second`: all payload bytes from the starting line to the
  last finish, including the wait for the first byte.
- `swarm.after_last_first_byte`: the rate from the moment every leecher was
  receiving to the last finish, or `null` when that window is under a second.
- `swarm.first_byte_seconds`, `swarm.finished_seconds`: first, median, last,
  and spread.
- `seed.disk_stats`: the change in each `session_stats` `disk_stats` counter,
  blocks per read run, and `hashes_from_buffers_share` (`hashes_from_buffers`
  over every piece hash). Every counter stays 0 with 0 disk workers.
- `seed.memory`, `downloader.memory`: our daemon's `VmRSS`, `RssAnon` and
  `RssFile` from `/proc/<pid>/status` once a second during the transfer, the
  largest `RssAnon` and `RssFile` among them, and `VmHWM`, the peak resident
  size over the daemon's whole life.
- `seed.transfer_cpu`, `seed.thread_cpu`: as in `benchmark.py`, for our seed.
  For the baseline, `seed` holds libtorrent's own upload total and CPU time,
  which it reports itself.
- `seed.upload_ratio_to_expected`: the seed's upload counter over
  `LEECHERS` x the payload. Our daemon counts each block's 13-byte message
  header with it, so its ratio is about 1.0008.
- `connections`: how many connections each side had over each transport:
  `seed` and `leechers` uploading, `downloader` and `seeds` downloading.
  Each leecher's row, each seed's row and our daemon's section list those
  connections: peer, `transport` (`tcp` or `utp`), and `incoming`.
- `seed.transports`, `downloader.transports`: `tcp_enabled` and
  `utp_enabled` as our daemon reports them in `session_get`, and with µTP on
  `udp_buffer_max_bytes`, the kernel's caps on its UDP buffers, and
  `added_default_route`, the interface of the route the rig added.
- `session_stats_round_trip`: count, p50, p99 and max of the orchestrator's
  `session_stats` calls during the transfer. Each is a new HTTP connection
  that the daemon's session thread accepts and answers, so it stands in for
  how responsive that thread stays under load.

Downloading, `metrics.json` has these instead of `leechers`, `swarm` and
`seed`:

- `download.seconds`, `download.mib_per_second`: from the starting line to
  the poll, every 100 ms, that finds the daemon holding every piece.
  `download.after_first_piece`: from the poll that finds its first piece,
  which leaves out the wait for the daemon's next rechoke (it asks for
  pieces only from then on, up to 10 s after the seeds connect).
  `download.verify_seconds`: the forced verify afterwards.
- `downloader.transfer_cpu`: the daemon's user and system CPU seconds over
  the download, as a share of one core and as `seconds_per_gib` downloaded.
  `downloader.thread_cpu` has both per thread.
- `downloader.disk_stats`: as for `seed.disk_stats`.
  `hashes_from_buffers_share` is the share of pieces the daemon hashed from
  the blocks it had in memory rather than by reading them back.
- `downloader.disk_write_budget_mib`: `disk_write_budget_mib` from
  `session_get`, or `null` when the daemon does not report it.
- `seeds`: per seed, its upload cap, the payload bytes it uploaded, its
  share of the payload, and `mib_per_second`, those bytes over
  `download.after_first_piece.seconds`, so an uneven split shows. The bytes
  count from the starting line but the seconds only from the daemon's
  first piece, so a capped seed can show a little over its cap: 4.94 MiB/s
  under a 4.77 MiB/s cap in one run. libtorrent counts protocol overhead
  against the cap: over loopback a 16 MiB transfer at a 1 MB/s cap took
  19.5 s.
- `downloader.peers`: every address the daemon had as a peer.

An upload run fails when a leecher reports a hash failure or a download cap
other than the settings', has not finished by the timeout, or saw a peer
other than the seed; when the daemon exits
early; or when the seed uploaded less than `LEECHERS` x the payload. The
baseline needs 99.9% of that, because libtorrent's own upload counter can
miss a few blocks.
A download run fails when the daemon has not finished by the timeout,
discarded a piece that failed its hash check, or had a peer other than the
seeds; when the forced verify afterwards finds a piece missing or bad; when
a seed reports an error or saw a peer other than the daemon; when a seed's
upload cap differs from the settings; or when the seeds uploaded less than
99.9% of the payload between them.
Either fails when `PEER_TRANSPORT` is `tcp` or `utp` and a connection used
the other transport, or when it is `utp` or `both` and our daemon has no
source address.
A failed or interrupted run exits nonzero, writes `failure.txt` with the
first container's failure, keeps the peer reports, and removes its
containers, network and volumes. A daemon that its memory limit killed
exits with status -9; `failure.txt` then also counts the container's OOM
kills from `memory.events`.

## Limits

- Peers and the daemon share one machine's CPUs, so libtorrent's work slows
  the daemon.
- The page cache serves each block to every leecher after the first reads
  it. `EVICT_CACHE=1` makes only that first read come from the disk.
- Both seeds start with 8 upload slots (`upload_slots_per_torrent`,
  libtorrent's `unchoke_slots_limit`), so with more leechers some wait for a
  slot; the first-byte spread shows it. Our daemon adds slots while the
  leechers are fast. libtorrent doesn't, so with `LEECHER_DOWNLOAD_MBIT` it
  uploads at no more than 8 times the cap.
- Not covered: loss and reordering, CPU pinning, and more than one torrent.
- µTP's congestion control backs off as queuing delay grows, and the rig's
  network adds no delay of its own, and `RTT_MS` adds a fixed one with no
  queue: a `utp` run measures µTP's per-packet costs, not how it yields to
  other traffic.
- No NFS library; `IO_DELAY_MS` stands in for one. The one user-space NFS
  server that Debian packages, nfs-ganesha, opens every file by handle, and
  `open_by_handle_at(2)` fails with `EPERM` in a container without
  `CAP_DAC_READ_SEARCH`, which would let that container open any file on
  the host's filesystem by handle. With that capability as a probe, a
  Docker volume of type `nfs` mounted the export and `tc netem` delayed it,
  but listing the export's root failed.

## Checks without Docker

```sh
python3 -m unittest discover -s tools/profiling/swarm -v
```

The checks feed the orchestrator made-up peer reports, run `run-swarm.sh`
against a stub `docker`, and compile the shim and run probes under it. They
need Python 3.11+ and a C compiler. The peer's own checks, which run two
libtorrent peers on loopback, skip when the libtorrent Python bindings are
not installed.
