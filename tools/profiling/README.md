# Retransmission profiling

The benchmark runs a local seeder, downloader, and private HTTP tracker inside
one container. It transfers a deterministic 1024 MiB file over TCP, explicitly
re-verifies the downloaded torrent, checks SHA-256, then shuts down both daemons
to write their code-block timings. An internal Docker network isolates the
benchmark from external networks; no ports are published. Image building needs
network access. Peers use the container's private IPv4 because Retransmission
rejects tracker-provided loopback addresses.

From the repository root:

```sh
git submodule update --init --recursive
bash tools/profiling/run.sh
```

Docker must be accessible to the current user. See Docker's
[Linux post-installation instructions](https://docs.docker.com/engine/install/linux-postinstall/).
The script uses your UID/GID so result files belong to you.

For a longer workload or a build with instrumentation disabled:

```sh
SIZE_MIB=2048 TIMEOUT=600 bash tools/profiling/run.sh
BLOCK_PROFILING=OFF bash tools/profiling/run.sh
DISK_IO_WORKERS=4 bash tools/profiling/run.sh
```

When using `sudo`, pass these settings as script arguments so they survive
environment filtering:

```sh
sudo bash tools/profiling/run.sh --block-profiling OFF
sudo bash tools/profiling/run.sh --disk-io-workers 4
```

The script prints the selected settings before building. The container checks
that its profiling mode matches the requested mode. Confirm `block_profiling`
and `disk_io_workers` in `metrics.json` before comparing runs. An OFF build
must produce no timing CSV files.

`BUILD_JOBS` defaults to 2. Run several repetitions of each configuration and
compare throughput before drawing conclusions about instrumentation overhead.
The image uses `RelWithDebInfo`, frame pointers, and disabled IPO to preserve
useful stacks for subsequent sampling with a CPU profiler.

Docker builds reuse image layers plus persistent BuildKit caches for apt and
`ccache`. Every image compiles in a fresh build tree, and only the daemon and
torrent-creation binaries stay in the runnable image. Source edits reuse
previous compilation work through `ccache`; the first build must populate it. Build logs show cumulative `ccache` statistics when compilation
runs. Cache storage belongs to the Docker builder and can be removed by Docker
cache pruning. See Docker's [cache guide](https://docs.docker.com/build/cache/optimize/).

Use the same command for subsequent runs; changing `SIZE_MIB`, `TIMEOUT`, or
`DISK_IO_WORKERS` changes runtime settings and does not invalidate the image build.

`DISK_IO_WORKERS` sets each daemon's `disk_io_threads` and defaults to 2; the
application's default is 4. Workers handle
writes and finished-piece hashing; upload reads remain on the session thread.
Explicitly select 0 for synchronous I/O. Positive counts enable the `storage.*`
timing scopes in instrumented builds. Compare 0, 1, 2, and 4 with the worker study.

## Sustained Throughput

`steady_state` measures actual verified-byte deltas between the first observed
10% and 90% completion crossings. It uses wanted bytes completed, so duplicate
network bytes cannot inflate throughput. Each run still performs explicit final
torrent verification and SHA-256 validation. A window spanning less than half
the payload or zero time produces `null`, rather than a throughput estimate.

`transfer_gbit_per_second` includes startup and completion. The separate
`steady_state.gbit_per_second` excludes startup. `payload_rate_target_met`
compares that window against `TARGET_GBIT` (default 10). `target_met` additionally
requires a detected non-RAM work filesystem; tmpfs and unknown filesystems cannot
satisfy the disk-backed target. Decimal 10 Gbit/s is approximately
1,192 MiB/s. The window's actual duration and byte count are included: a short
1 GiB test alone does not establish that a rate can be maintained for minutes.
Use repeated runs and a larger `SIZE_MIB` for confirmation.

`PEER_ENCRYPTION` defaults to `preferred`, matching the application. `allowed`
prefers plaintext, while `required` requires encryption. Negotiated peer flags
are saved in progress samples and summarized by `observed_peer_encryption`.
Compare these modes explicitly; plaintext results do not establish encrypted
throughput.

```sh
sudo BLOCK_PROFILING=OFF PEER_ENCRYPTION=preferred bash tools/profiling/run.sh
sudo BLOCK_PROFILING=OFF PEER_ENCRYPTION=allowed DISK_IO_WORKERS=4 bash tools/profiling/run.sh
```

`PIECE_SIZE_KIB` defaults to 256; use 4096 to measure the effect of larger
torrent pieces. `SEED_VERIFY_MODE` defaults to `fast`, which can defer most
seed-side hashing until upload. Set it to `full` to fully verify the seed
before the transfer timer starts; `seed_ready_seconds` records preparation.
This models an already verified seed and retains downloaded-piece hashing.
Record both settings when comparing results.

```sh
sudo BLOCK_PROFILING=OFF PEER_ENCRYPTION=allowed DISK_IO_WORKERS=4 \
    PIECE_SIZE_KIB=4096 SEED_VERIFY_MODE=full bash tools/profiling/run.sh
```

`WORK_STORAGE` defaults to `container-layer`. Set it to `bind` to use a host
directory directly, bypassing Docker's writable filesystem layer. The default
host directory is `tools/profiling/work/` in this repository. Override it
with `WORK_DIRECTORY=/path/on/the/download/disk`. Only a randomly named temporary
subdirectory is used and removed; existing files are left untouched. Filesystem
type, source, and mount options are saved in `work_filesystem`.

```sh
sudo BLOCK_PROFILING=OFF PEER_ENCRYPTION=allowed DISK_IO_WORKERS=4 \
    PIECE_SIZE_KIB=4096 SEED_VERIFY_MODE=full WORK_STORAGE=bind DISK_BASELINE=1 \
    bash tools/profiling/run.sh
```

`filesystem_benchmark.py` supplies the filesystem baseline helper.
`DISK_BASELINE=1` runs three fio cases on a private temporary file on that same
filesystem before the transfer: sequential 1 MiB writes and reads, then random
16 KiB writes with four jobs. Each runs for five seconds after a one-second
ramp, using libaio and direct I/O, with refilled buffers and an end fsync.
This is a storage-capacity reference, not a replica of Retransmission's buffered
I/O. Raw fio JSON/logs and a `disk-baseline.json` summary are saved. fio never
targets a raw device or an existing user file. See the
[fio documentation](https://fio.readthedocs.io/en/latest/fio_doc.html).

The downloaded file is also fsynced after transfer; `download_fsync_seconds`
reports time to flush pending file writes. Payload-window rates exclude this
final flush and do not alone establish durable device throughput.

To isolate the Docker filesystem's
cost, set it to `tmpfs` (or pass `--storage tmpfs`). This mounts the container's
/tmp in RAM. The benchmark records the choice as `work_storage`; result logs
remain in the host results directory. RAM-backed results measure a different
storage condition and must be labeled separately from container-layer results.

```sh
sudo BLOCK_PROFILING=OFF PEER_ENCRYPTION=allowed DISK_IO_WORKERS=4 \
    PIECE_SIZE_KIB=4096 SEED_VERIFY_MODE=full WORK_STORAGE=tmpfs bash tools/profiling/run.sh
```

The tmpfs limit defaults to 4 GiB (`TMPFS_SIZE=4g`). Both seed and download
payloads occupy RAM, approximately twice `SIZE_MIB`, plus daemon memory. Ensure
the host has enough available RAM; tmpfs can use swap under memory pressure.
The benchmark checks mount capacity before generating the payload.

`transfer_cpu` records per-daemon Linux user/system CPU deltas during the whole
transfer, including startup. A percentage is relative to one CPU core and may
exceed 100% with workers. Counters are omitted when /proc access is unavailable.

`thread_cpu` breaks the same interval down per thread, busiest first. With
profiling ON, each thread gets a role from the scopes it recorded: `session`
or `disk worker`. A verify runs on the disk workers, or on the session thread
without them. A session thread near 100% means the single-threaded peer path is
the limit; well below it means the transfer is waiting on something else.

`--disk-write-budget-mib` sets the daemon's `disk_write_budget_mib`: how much
downloaded data may be in flight toward the disk. It only applies with disk
workers. Omitted, the daemon default applies.

## Session-thread refill cost

`--idle-peers N` connects N inert TCP peers to a separate 1 MiB torrent on the
downloader before the timed transfer. They remain connected but supply no data.
The harness raises the downloader's peer limits, checks that all N peers are
connected before and after the transfer, and fails the run if any disappear.
This increases the number of peers visited by a request-refill pass without
changing the source of the payload. The Docker runner accepts `IDLE_PEERS=N` and
`DISK_WRITE_BUDGET_MIB=N`; native runs can pass both options to `benchmark.py`.

To measure the cost of a request-refill change, build it and its base commit
with the same compiler, CMake options, and profiling mode. Use this version of
`benchmark.py` with `--daemon` pointing to each binary. Run alternating
before/after pairs with `--idle-peers` set to 0, 100, and 500, four disk workers,
an 8 MiB disk write budget, and a payload large enough to produce a sustained
transfer window. Use at least three pairs per peer count. Keep storage,
encryption, piece size, and ports the same between paired runs.

The primary comparison uses profiling OFF: compare downloader CPU seconds per
GiB and verified-byte throughput. Run a second diagnostic set with profiling
ON to inspect `stall.write_budget_full` and `storage.completion_wait`. The
scope times are wall time, so use `thread_cpu` for CPU cost. Zero
`stall.write_budget_full` time means the write budget did not fill, so the run
did not exercise the budget path. The idle peers themselves add
maintenance work in both binaries; compare the **change** between binaries at
each peer count, rather than comparing 0 peers directly with 500 peers.

## Results

Each run creates a timestamped directory under `tools/profiling/results/`:

- `metrics.json`: transfer duration/throughput, verification duration, version,
  payload SHA-256, and environment details.
- `seed.csv`, `leech.csv`: counts, inclusive wall time, self wall time, and
  minimum/maximum duration per block and thread. `os_thread` is the Linux thread
  id, matching `thread_cpu`.
- `report.txt`: CPU per thread, then blocks ranked by self wall time, summed
  across threads.
- `transfer.jsonl`: timestamped progress samples, including received bytes,
  connected peers, sending peers, and download rate. `metrics.json` also records
  the first observed peer, sender, payload, and download-byte-counter milestones as seconds
  since the download was added. Transfer polling defaults to 20 ms (`POLL_INTERVAL`);
  observations also include RPC latency. A payload counter includes retransmitted
  bytes.
- `seed.log`, `leech.log`, `create.log`: daemon and torrent-creation logs.
- `failure.txt`: failure reason when a run does not complete.

Rebuild a report with:

```sh
python3 tools/profiling/report.py tools/profiling/results/<run>/leech.csv
```

Timings include startup, initial verification, transfer, explicit verification,
and shutdown. `total_ms` includes instrumented children on the same thread;
`self_ms` excludes them and their recording overhead. An asynchronous worker's
time belongs to that worker, not the submitting scope. These are wall times:
I/O waits, locks, and scheduling delays count. Inclusive rows overlap, and
parallel threads can accumulate more time than the elapsed benchmark duration.
Do not add inclusive rows or interpret these numbers as CPU percentages.
`session.close` happens after the transfer measurement. A large shutdown row
does not explain slow transfer throughput. Timer scopes measure execution of
selected blocks; time between callbacks, such as waiting for a peer to unchoke,
is visible in progress samples rather than those execution totals.

The benchmark uses warm filesystem caches, local networking, two competing
daemons, and the container's temporary filesystem. It measures this controlled
workload; it does not establish real-disk or internet throughput. Verification
throttling is set to zero. Startup and explicit verification poll at 100 ms;
transfer progress polls at 20 ms. No cache-dropping or host sysctl changes are performed.

## Swarm rig

`run-swarm.sh` measures our daemon against libtorrent peers, each in a
container of its own. In the upload direction, N leechers download one
torrent from a single seed under test: Retransmission's daemon, or
libtorrent itself as a baseline. It answers two questions: does the seed
serve correct bytes to many peers at once, and how fast does it serve them
while its session thread stays responsive. In the download direction, the
daemon downloads the torrent from N libtorrent seeds, which may have upload
caps: how fast, at what CPU and memory cost, and how evenly the seeds share
the work. `benchmark.py` measures one daemon downloading from another.

```sh
bash tools/profiling/run-swarm.sh
BLOCK_PROFILING=OFF LEECHERS=16 DISK_IO_WORKERS=4 bash tools/profiling/run-swarm.sh
BLOCK_PROFILING=OFF LEECHERS=16 LEECHER_DOWNLOAD_MBIT=60 bash tools/profiling/run-swarm.sh
BLOCK_PROFILING=OFF SEED_CLIENT=libtorrent bash tools/profiling/run-swarm.sh
BLOCK_PROFILING=OFF DIRECTION=download SEEDS=8 SEED_UPLOAD_MBIT=40 bash tools/profiling/run-swarm.sh
BLOCK_PROFILING=OFF PEER_TRANSPORT=utp bash tools/profiling/run-swarm.sh
```

### How a run works

- Two images. The `benchmark` service runs the daemon image that `run.sh`
  builds, with `swarm_benchmark.py` as its entry point. `swarm/` builds the
  peer image: Debian's `python3-libtorrent` and `swarm/peer.py`. libtorrent
  exists only in that image, and `swarm/` uses nothing else from this
  repository.
- The `setup` service, in the daemon image, generates a deterministic
  payload in the library (the seed's copy) and makes a torrent with no
  tracker. The `benchmark` service waits for it, then either seeds the
  torrent with the daemon or waits for the `baseline-seed` container to seed
  it. Neither the payload nor the torrent costs the measured containers any
  CPU, memory or disk bandwidth. The setup container stays up until the run
  ends, because a tmpfs volume lasts only while a container has it mounted.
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
- Every byte must come from a peer under test: neither client uses a
  tracker, DHT, LSD, PEX, UPnP or NAT-PMP, and every libtorrent peer
  reports every peer it saw.
- The containers share one directory per run, which is both rendezvous and
  results. Leechers stay up until the orchestrator ends the run, because
  any container's exit stops the others.

### Settings

| Variable | Flag | Default | Meaning |
| :-- | :-- | :-- | :-- |
| `DIRECTION` | | `upload` | or `download`: the daemon downloads from libtorrent seeds |
| `LEECHERS` | | 4 | upload: 1 to 50, the daemon's per-torrent peer limit |
| `LEECHER_DOWNLOAD_MBIT` | | none | upload: each leecher's download cap in Mbit/s (libtorrent's `download_rate_limit`), to measure the seed at realistic rates rather than at loopback speed |
| `SEED_CLIENT` | | `retransmission` | upload: or `libtorrent`, the baseline |
| `EVICT_CACHE` | | 0 | upload: 1 drops the payload from the page cache just before the starting line; needs `bind` and `SEED_VERIFY_MODE=full` |
| `SEEDS` | | 4 | download: 1 to 50 libtorrent seeds |
| `SEED_UPLOAD_MBIT` | | none | download: each seed's upload cap in Mbit/s (libtorrent's `upload_rate_limit`) |
| `FAST_SEED_UPLOAD_MBIT` | | none | download: one seed's cap instead, 0 for none: one fast seed among slow ones |
| `WORK_STORAGE` | `--storage` | `tmpfs` | the library in RAM, or `bind` for `WORK_DIRECTORY` |
| `BLOCK_PROFILING` | `--block-profiling` | `ON` | as for `run.sh`; measure throughput with `OFF` |
| `DISK_IO_WORKERS` | `--disk-io-workers` | 2 | our daemon only |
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
| `INLINE_READS` | | `on` | upload: `off` makes every block read go to a disk worker, as without `cachestat(2)` |
| `SYNC_ON_CLOSE` | | 0 | download: 1 makes the daemon `fdatasync()` each file it wrote before closing it |
| `WRITE_PACE_MIB_PER_SECOND` | | none | download: the daemon's writes of the torrent go no faster than this, as onto a slow disk |
| `IO_DELAY_MS` | | none | each blocking read or write of the torrent by the daemon waits this long first, as on a network mount |
| `DAEMON_MEMORY_MIB` | | none | memory limit on the daemon's container, swap not allowed |
| `DAEMON_CPUS` | | none | CPU limit on the daemon's container, in CPUs |
| `READ_MIB_PER_SECOND`, `READ_IOPS` | | none | `bind` only, and `EVICT_CACHE=1` to upload or `DAEMON_MEMORY_MIB` to download: caps on the daemon container's reads from the disk behind `WORK_DIRECTORY` |
| `WRITE_MIB_PER_SECOND`, `WRITE_IOPS` | | none | `bind`, `SYNC_ON_CLOSE=1` and `FILES` above 32 only: caps on the daemon container's writeback to that disk |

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

### Peer transport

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
- `utp` leaves our daemon at its default transports, as in `both`. A TCP
  connection needs both ends, and libtorrent neither opens nor accepts one.
- libtorrent opens every connection in the rig: leechers connect to the
  seed, and seeds connect to the downloader. So `both` shows libtorrent's
  choice, not our daemon's. libtorrent tries µTP first with a peer that has
  not failed over µTP, and TCP only once a µTP attempt goes unanswered,
  about 4 s later.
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

### Limits on the daemon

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
- The write caps also need `FILES` above 32, so that the daemon closes,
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

### Syscall shim

`INLINE_READS=off`, `SYNC_ON_CLOSE=1`, `WRITE_PACE_MIB_PER_SECOND` and
`IO_DELAY_MS` preload `swarm_shim.c`, which the daemon image builds as
`/build/swarm-shim.so`, into the daemon alone. With none set the daemon runs
without it. The orchestrator fails the run unless the daemon's
`/proc/<pid>/maps` has the shim exactly when a setting asks for it.

- `INLINE_READS=off`: `syscall(__NR_cachestat, ...)` fails with `ENOSYS`,
  which is what the daemon sees on Linux before 6.5.
  `tr_sys_file_read_cached_at()` then returns false, so the session thread
  answers no block read from the page cache and every read goes to a disk
  worker. With 0 workers the daemon never asks, so compare with 0 workers to
  see what platforms without `cachestat()` pay.
- `SYNC_ON_CLOSE=1`: `close()` of a regular file open for writing calls
  `fdatasync()` first, which the daemon does not do. It counts every such
  close, the daemon's own state files too. The daemon closes a torrent
  file once it completes or once more than 32 are open, so `FILES` above 32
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
  about that round trip. A `preadv2()` with `RWF_NOWAIT`, the session
  thread's cached read, is not delayed. It does not model the server's
  cache, readahead, or metadata calls such as `open()` and `fstat()`.
- Both apply to regular files beneath the torrent's directory alone: the
  daemon's resume and settings files, its log and its sockets go untouched.
  They cover `read`, `readv`, `pread`, `preadv`, `preadv2`, `write`,
  `writev`, `pwrite`, `pwritev`, `pwritev2` and their 64-bit names, not
  `copy_file_range()`, `sendfile()` or `splice()`. The daemon calls
  `pread()`, `pwrite()` and `preadv2()` on torrent files, and
  `copy_file_range()` only to move a torrent's files to another
  filesystem, which the rig never asks for. Each call costs the daemon one
  more `fstat()` while one of the two is set.
- `shim` in `metrics.json`: whether it was loaded, and over the transfer the
  `cachestat` calls it refused, the `fdatasync()` calls and their seconds,
  the writes it paced with their bytes and the seconds they waited, and the
  calls it delayed with the seconds they slept.
  Downloading, `shim.through_verify` also counts the closes when the forced
  verify stops the torrent.

| Run, 256 MiB, `bind` | Evidence in `metrics.json` |
| :-- | :-- |
| 2 leechers | `cached_reads` 32768, `blocks_read` 0; shim not loaded |
| 2 leechers, `INLINE_READS=off` | `cached_reads` 0, `blocks_read` 32768; 32760 `cachestat` calls refused |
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

### Results

Each run writes `tools/profiling/results/swarm-<UTC time>/`:

- `metrics.json`, written only when every check passes: the settings, the
  daemon's and libtorrent's versions, the platform, the library's
  filesystem, and the sections below.
- `peers/<container>.json`: each leecher's report and its samples, about one
  a second. `seeds/<container>.json`: each libtorrent seed's report. Both
  are kept when a run fails.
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
  blocks per read run, and `cached_read_share`, the share of block reads
  that the session thread answered from the page cache without a disk
  worker. That share stays 0 on a `tmpfs` library, which refuses the
  non-blocking read it needs. `hashes_from_buffers_share` is
  `hashes_from_buffers` over every piece hash. Every counter stays 0 with 0
  disk workers.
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

### Limits

- Peers and the daemon share one machine's CPUs, so libtorrent's work slows
  the daemon.
- The page cache serves each block to every leecher after the first reads
  it. `EVICT_CACHE=1` makes only that first read come from the disk.
- Both seeds unchoke 8 peers at a time by default (Transmission's
  `upload_slots_per_torrent`, libtorrent's `unchoke_slots_limit`), so with
  more leechers some wait for a slot; the first-byte spread shows it. With
  `LEECHER_DOWNLOAD_MBIT`, the seed uploads at no more than 8 times the cap.
- Not covered: network latency, CPU pinning, and more than one torrent.
- µTP's congestion control backs off as queuing delay grows, and the rig's
  network adds no delay of its own: a `utp` run measures µTP's per-packet
  costs, not how it yields to other traffic.
- No NFS library; `IO_DELAY_MS` stands in for one. The one user-space NFS
  server that Debian packages, nfs-ganesha, opens every file by handle, and
  `open_by_handle_at(2)` fails with `EPERM` in a container without
  `CAP_DAC_READ_SEARCH`, which would let that container open any file on
  the host's filesystem by handle. With that capability as a probe, a
  Docker volume of type `nfs` mounted the export and `tc netem` delayed it,
  but listing the export's root failed.

## Code Blocks

Build any client with `-DENABLE_BLOCK_PROFILING=ON` and set a unique
`TR_PROFILE_OUTPUT=/path/to/profile.csv` for each process. Output is written at
normal process exit; a forced kill loses it. An unset or empty output path
disables recording. The build option defaults to OFF, compiling out the timers.

Instrument additional library functions or lexical blocks with:

```cpp
#include "libtransmission/profile.h"

void work()
{
    TR_PROFILE_SCOPE("subsystem.operation");
    // Work to measure.
}
```

Waits that span callbacks or threads have their own rows, with each wait
recorded as one call:

- `stall.write_budget_full`: from a request refill the disk write budget turned
  away to the next refill it admits.
- `stall.no_requests_outstanding`: from the last outstanding request draining to
  the next request sent.
- `storage.write_queue_wait`: a block admitted for writing until a disk worker
  takes it.
- `storage.completion_wait`: a finished disk op until the session thread runs its
  completion. Long waits mean the session thread was busy elsewhere.

A max near 500 ms in a `stall.*` row points at the peer manager's 500 ms
bandwidth pulse as what ended the wait. Instrument a wait with
`tr::profile::Interval` (start/stop) or `tr::profile::Stamp` (`record_since`).
Both change size with profiling, so keep them out of headers that code built
without `TR_ENABLE_BLOCK_PROFILING` includes.

Names must be string literals. Scopes must stay on their originating
thread. Recording takes a shared mutex and adds overhead to frequent calls;
use a sampling profiler to investigate hot blocks with less instrumentation.
The existing blocks cover session startup/shutdown, RPC dispatch, peer reads,
writes and message processing, bandwidth allocation, storage write batches,
memory-buffer hashing, disk reads/writes and hashing, and verification.

## Storage worker study

### Live disk load and write-copy comparison

Every native benchmark records the target filesystem's source block device
and, for partitions, the parent disk during transfer and final `fsync`.
`disk_load.py` reads Linux sysfs counters without generating an extra I/O
workload. `metrics.json` contains `disk_load.transfer` and `disk_load.flush`;
`diskload-transfer.jsonl` retains interval samples (at most every 100 ms), and
`diskload-flush.jsonl` retains endpoint snapshots around the blocking flush.
Measurements include read/write MiB/s, IOPS, average operation latency, queue
depth, requests in flight, and device busy percentage. These are device-wide
figures: other processes and delayed cached writes can contribute. Parent and
partition counters overlap; do not sum them. Busy percentage on NVMe is not a
measure of capacity saturation. Unsupported/hidden devices produce an explicit
`available: false` with an error instead of zero load. Multi-device filesystems
may use devices beyond the listed mount source. No fio test runs unless the
existing `--disk-baseline` option is explicitly enabled.

Compare an original copy/coalesce build with a vectored-write candidate using
two disk workers, the same 8 MiB budget, and no pinning:

```sh
python3 tools/profiling/compare-storage-writes.py \
    --before-build .tmp/binaries/storage-optimization/before \
    --after-build .tmp/binaries/storage-optimization/vectored \
    --output .tmp/results/storage-study/data/my-write-comparison \
    --work-dir .tmp/work --peer-address <local-IPv4>
```

A `pwritev` vectored-write candidate measured neutral and is not in the
application. Both builds must have profiling OFF; finish compilation before
measuring.
The script records binary hashes and runs three 4 GiB repeats per variant in
plaintext and RC4, alternating variant order. Each transfer verifies its data
and requires available disk-load counters. Reuse identical arguments/binaries
to resume; use a new output directory after changing either. `summary.md` shows
median throughput, downloader CPU, and target partition/device load. Per-run
metrics retain separate transfer and flush measurements.

`storage-study.py` compares 1, 2, and 4 disk workers with a fixed 8 MiB write
budget and 256 KiB pieces, without CPU pinning. It runs three 4 GiB
transfers per worker count in plaintext and RC4, rotating worker order between
repetitions. Finish both builds before running the study; concurrent compilation
would contaminate the timing measurements.

For an uninstrumented comparison of synchronous I/O with one and two workers:

```sh
python3 tools/profiling/storage-study.py --timing-build build --timing-only \
    --workers 0 1 2 --output .tmp/results/storage-study/data/workers-012 \
    --work-dir .tmp/work --peer-address <local-IPv4>
```

This runs 18 transfers (three repeats, two encryption modes, three counts),
without an instrumented build. Worker count 0 uses the synchronous backend;
its I/O runs on the session thread and the worker write budget does not apply.
The summary includes live target-device disk load when available, with final
flush measured separately. Other worker lists can be selected with `--workers`.

```sh
python3 tools/profiling/storage-study.py \
    --timing-build build --diagnostic-build .tmp/build/storage-diagnostics \
    --output .tmp/results/storage-study/data/my-run --work-dir .tmp/work \
    --peer-address <local-IPv4>
```

The timing build must have `ENABLE_BLOCK_PROFILING=OFF`; the diagnostic build
must have it `ON`. Each path must contain `CMakeCache.txt`,
`daemon/transmission-daemon`, and `utils/transmission-create`. Use the same source
and record the build options when interpreting results. An existing output is
resumed only with matching study arguments and daemon binaries. Extra worker counts may be appended
while keeping all other arguments unchanged; the settings history records this
extension. Completed runs are skipped.

Diagnostic runs additionally enable `TR_PROFILE_WRITE_BATCHES=1`. With block
profiling enabled and `TR_PROFILE_OUTPUT` set, this writes
`<profile-path>.batches.tsv` on normal exit. Each row contains the OS worker ID,
torrent ID, torrent byte offset (not a physical disk offset), bytes, block count,
mean/max block queue delay within the batch, `tr_ioWrite` wall duration, and error
code. Queue delays end when the worker dequeues the block. Write duration excludes
batch-buffer assembly but includes the write helper's internal work.

`batch-summary.json` reports median, p95, maximum, and mean across batches.
Queue-delay percentiles therefore describe per-batch means/maxima, not individual
blocks. `summary.md` compares only uninstrumented throughput. Diagnostic traces
are retained in memory until shutdown and add allocation/locking overhead; use
them to explain behavior, not to measure production throughput. No batch tracing
code is compiled into builds with block profiling disabled.

## Checks Without Docker

For a native benchmark alongside a running client, choose unused ports:

```sh
mkdir -p tools/profiling/work
python3 tools/profiling/benchmark.py --daemon build/daemon/transmission-daemon \
    --create build/utils/transmission-create --peer-address <local-IPv4> \
    --peer-port 52413 --rpc-port 19191 --work-dir tools/profiling/work
```

The seed uses the selected ports and the downloader uses the next port of each
pair. The harness checks ports before starting each daemon and fails if a port
is occupied. The work directory must already exist.

```sh
python3 -m unittest discover -s tools/profiling -v
docker compose -f tools/profiling/compose.yaml config --quiet
```

The standalone checks compile the timer with and without instrumentation and
check nesting, threads, exception unwinding, CSV escaping, CSRF negotiation,
RPC errors, completion detection, and daemon crashes. They need Python 3.11+
and a C++17 compiler. The full transfer still needs the Docker benchmark.
