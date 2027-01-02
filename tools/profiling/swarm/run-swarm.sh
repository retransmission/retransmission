#!/usr/bin/env bash
set -euo pipefail

while (( $# )); do
    case "$1" in
        --block-profiling)
            BLOCK_PROFILING="${2:?--block-profiling requires ON or OFF}"
            shift 2
            ;;
        --disk-io-workers)
            DISK_IO_WORKERS="${2:?--disk-io-workers requires a count}"
            shift 2
            ;;
        --encryption)
            PEER_ENCRYPTION="${2:?--encryption requires preferred, allowed, or required}"
            shift 2
            ;;
        --leech-client)
            LEECH_CLIENT="${2:?--leech-client requires libtorrent or retransmission}"
            shift 2
            ;;
        --rtt-ms)
            RTT_MS="${2:?--rtt-ms requires milliseconds}"
            shift 2
            ;;
        --storage)
            WORK_STORAGE="${2:?--storage requires tmpfs or bind}"
            shift 2
            ;;
        --help|-h)
            echo "Usage: bash tools/profiling/swarm/run-swarm.sh [--block-profiling ON|OFF] [--disk-io-workers 0..64] [--encryption preferred|allowed|required] [--storage tmpfs|bind] [--leech-client libtorrent|retransmission] [--rtt-ms MS]"
            echo "Also: DIRECTION=upload|download PEER_TRANSPORT=tcp|utp|both SIZE_MIB FILES=1..10000 PIECE_SIZE_KIB SEED_VERIFY_MODE TIMEOUT BUILD_JOBS WORK_DIRECTORY"
            echo "Upload: LEECHERS=1..50 LEECHER_DOWNLOAD_MBIT SEED_CLIENT=retransmission|libtorrent LEECH_CLIENT=libtorrent|retransmission EVICT_CACHE=0|1 SEQUENTIAL=0|1"
            echo "Download: SEEDS=1..50 SEED_UPLOAD_MBIT FAST_SEED_UPLOAD_MBIT SYNC_ON_CLOSE=0|1 WRITE_PACE_MIB_PER_SECOND"
            echo "Network: RTT_MS"
            echo "Shim: IO_DELAY_MS, and SYNC_ON_CLOSE, WRITE_PACE_MIB_PER_SECOND above"
            echo "Daemon limits: DAEMON_MEMORY_MIB DAEMON_CPUS; with bind storage READ_MIB_PER_SECOND READ_IOPS (and EVICT_CACHE=1 or DAEMON_MEMORY_MIB), and with SYNC_ON_CLOSE=1 and FILES above 64 WRITE_MIB_PER_SECOND WRITE_IOPS"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done
DIRECTION="${DIRECTION:-upload}"
# Each direction refuses the other's settings rather than ignore them.
case "$DIRECTION" in
    upload) other_direction=(SEEDS SEED_UPLOAD_MBIT FAST_SEED_UPLOAD_MBIT SYNC_ON_CLOSE WRITE_PACE_MIB_PER_SECOND) ;;
    download) other_direction=(LEECHERS LEECHER_DOWNLOAD_MBIT SEED_CLIENT LEECH_CLIENT EVICT_CACHE SEQUENTIAL) ;;
    *) echo 'Direction must be upload or download' >&2; exit 1 ;;
esac
for name in "${other_direction[@]}"; do
    if [[ -v "$name" ]]; then
        echo "$name does not apply to the $DIRECTION direction" >&2
        exit 1
    fi
done
BLOCK_PROFILING="${BLOCK_PROFILING:-ON}"
DISK_IO_WORKERS="${DISK_IO_WORKERS:-2}"
PEER_ENCRYPTION="${PEER_ENCRYPTION:-preferred}"
PEER_TRANSPORT="${PEER_TRANSPORT:-tcp}"
WORK_STORAGE="${WORK_STORAGE:-tmpfs}"
LEECHERS="${LEECHERS:-4}"
SEED_CLIENT="${SEED_CLIENT:-retransmission}"
LEECH_CLIENT="${LEECH_CLIENT:-libtorrent}"
EVICT_CACHE="${EVICT_CACHE:-0}"
SEED_VERIFY_MODE="${SEED_VERIFY_MODE:-fast}"
SIZE_MIB="${SIZE_MIB:-1024}"
FILES="${FILES:-1}"
SEEDS="${SEEDS:-4}"
SYNC_ON_CLOSE="${SYNC_ON_CLOSE:-0}"
SEQUENTIAL="${SEQUENTIAL:-0}"
if [[ "$BLOCK_PROFILING" != ON && "$BLOCK_PROFILING" != OFF ]]; then
    echo 'Block profiling must be ON or OFF' >&2
    exit 1
fi
if [[ ! "$DISK_IO_WORKERS" =~ ^([0-9]|[1-5][0-9]|6[0-4])$ ]]; then
    echo 'Disk IO workers must be between 0 and 64' >&2
    exit 1
fi
case "$PEER_ENCRYPTION" in
    preferred|allowed|required) ;;
    *) echo 'Encryption must be preferred, allowed, or required' >&2; exit 1 ;;
esac
case "$PEER_TRANSPORT" in
    tcp|utp|both) ;;
    *) echo 'Peer transport must be tcp, utp, or both' >&2; exit 1 ;;
esac
# The daemon's default per-torrent peer limit is 50.
if [[ ! "$LEECHERS" =~ ^([1-9]|[1-4][0-9]|50)$ ]]; then
    echo 'Leechers must be between 1 and 50' >&2
    exit 1
fi
if [[ ! "$SEEDS" =~ ^([1-9]|[1-4][0-9]|50)$ ]]; then
    echo 'Seeds must be between 1 and 50' >&2
    exit 1
fi
number='^([0-9]+|[0-9]*\.[0-9]+)$'
for name in SEED_UPLOAD_MBIT LEECHER_DOWNLOAD_MBIT WRITE_PACE_MIB_PER_SECOND IO_DELAY_MS RTT_MS DAEMON_CPUS; do
    if [[ -v "$name" && ( ! "${!name}" =~ $number || "${!name}" =~ ^[0.]*$ ) ]]; then
        echo "$name must be a positive number" >&2
        exit 1
    fi
done
if [[ -v IO_DELAY_MS && "$SEED_CLIENT" != retransmission ]]; then
    echo 'IO_DELAY_MS applies to our daemon, not to the baseline seed' >&2
    exit 1
fi
if [[ -v RTT_MS && "$SEED_CLIENT" != retransmission ]]; then
    echo 'RTT_MS applies to our daemon, not to the baseline seed' >&2
    exit 1
fi
if [[ -v FAST_SEED_UPLOAD_MBIT && ! "$FAST_SEED_UPLOAD_MBIT" =~ $number ]]; then
    echo 'The fast seed upload limit must be a number of Mbit/s, or 0 for none' >&2
    exit 1
fi
# libtorrent holds a rate limit as an int of bytes per second, and takes a larger one, or one that rounds to 0, as
# no limit.
max_rate=2147483647
for name in SEED_UPLOAD_MBIT FAST_SEED_UPLOAD_MBIT LEECHER_DOWNLOAD_MBIT; do
    if [[ -v "$name" ]] && ! awk -v mbit="${!name}" -v max="$max_rate" \
        'BEGIN { bytes = mbit * 125000; exit !(mbit == 0 || (bytes > 0.5 && bytes < max + 0.5)) }'; then
        echo "$name must be from 1 to $max_rate bytes per second ($((max_rate / 125000)) Mbit/s), as libtorrent holds rate limits" >&2
        exit 1
    fi
done
case "$SEED_CLIENT" in
    retransmission|libtorrent) ;;
    *) echo 'Seed client must be retransmission or libtorrent' >&2; exit 1 ;;
esac
case "$LEECH_CLIENT" in
    libtorrent|retransmission) ;;
    *) echo 'Leech client must be libtorrent or retransmission' >&2; exit 1 ;;
esac
if [[ "$LEECH_CLIENT" == retransmission && ( -v LEECHER_DOWNLOAD_MBIT || "$SEQUENTIAL" == 1 ) ]]; then
    echo 'LEECHER_DOWNLOAD_MBIT and SEQUENTIAL apply to libtorrent leechers' >&2
    exit 1
fi
if [[ ! "$SIZE_MIB" =~ ^[1-9][0-9]*$ ]]; then
    echo 'Size must be a positive number of MiB' >&2
    exit 1
fi
if [[ ! "$FILES" =~ ^[1-9][0-9]{0,3}$|^10000$ ]]; then
    echo 'Files must be between 1 and 10000' >&2
    exit 1
fi
case "$EVICT_CACHE" in
    0|1) ;;
    *) echo 'Evict cache must be 0 or 1' >&2; exit 1 ;;
esac
case "$SEED_VERIFY_MODE" in
    fast|full) ;;
    *) echo 'Seed verify mode must be fast or full' >&2; exit 1 ;;
esac
case "$SEQUENTIAL" in
    0|1) ;;
    *) echo 'Sequential must be 0 or 1' >&2; exit 1 ;;
esac
case "$SYNC_ON_CLOSE" in
    0|1) ;;
    *) echo 'Sync on close must be 0 or 1' >&2; exit 1 ;;
esac
if [[ "$EVICT_CACHE" == 1 && "$SEED_VERIFY_MODE" != full ]]; then
    echo 'Evicting the cache needs full verify mode; in fast mode the seed reads each piece back to check it just before serving it' >&2
    exit 1
fi
export DIRECTION BLOCK_PROFILING DISK_IO_WORKERS PEER_ENCRYPTION PEER_TRANSPORT WORK_STORAGE LEECHERS SEED_CLIENT LEECH_CLIENT EVICT_CACHE \
    SEED_VERIFY_MODE SIZE_MIB FILES SEEDS SYNC_ON_CLOSE SEQUENTIAL WRITE_PACE_MIB_PER_SECOND IO_DELAY_MS \
    LEECHER_DOWNLOAD_MBIT RTT_MS

cd "$(dirname "$0")/../../.."
swarm_args=(-f tools/profiling/swarm/compose.swarm.yaml)
case "$WORK_STORAGE" in
    tmpfs)
        if [[ "$EVICT_CACHE" == 1 ]]; then
            echo 'Evicting the cache needs bind storage; a tmpfs library is the cache' >&2
            exit 1
        fi
        ;;
    bind)
        WORK_DIRECTORY="${WORK_DIRECTORY:-$PWD/tools/profiling/work}"
        mkdir -p "$WORK_DIRECTORY"
        WORK_DIRECTORY="$(realpath "$WORK_DIRECTORY")"
        export WORK_DIRECTORY
        swarm_args+=(-f tools/profiling/swarm/compose.swarm.bind.yaml)
        ;;
    *) echo 'Storage must be tmpfs or bind' >&2; exit 1 ;;
esac
if [[ "$SEED_CLIENT" == libtorrent ]]; then
    swarm_args+=(--profile baseline)
fi
# Our daemon sends no µTP without a default route, which swarm_route.c adds.
# The delay needs the same capability.
if [[ -v RTT_MS || ( "$PEER_TRANSPORT" != tcp && ( "$DIRECTION" == download || "$SEED_CLIENT" == retransmission || "$LEECH_CLIENT" == retransmission ) ) ]]; then
    swarm_args+=(-f tools/profiling/swarm/compose.swarm.route.yaml)
fi
if [[ "$DIRECTION" == download ]]; then
    fast_seeds=$(( ${FAST_SEED_UPLOAD_MBIT+1} + 0 ))
    swarm_args+=(--profile download)
    scale_args=(--scale leecher=0 --scale "seed=$((SEEDS - fast_seeds))" --scale "fast-seed=$fast_seeds")
    echo "Swarm settings: DIRECTION=download SEEDS=$SEEDS SEED_UPLOAD_MBIT=${SEED_UPLOAD_MBIT:-none} FAST_SEED_UPLOAD_MBIT=${FAST_SEED_UPLOAD_MBIT:-none} BLOCK_PROFILING=$BLOCK_PROFILING DISK_IO_WORKERS=$DISK_IO_WORKERS PEER_ENCRYPTION=$PEER_ENCRYPTION PEER_TRANSPORT=$PEER_TRANSPORT WORK_STORAGE=$WORK_STORAGE SEED_VERIFY_MODE=$SEED_VERIFY_MODE RTT_MS=${RTT_MS:-none} SYNC_ON_CLOSE=$SYNC_ON_CLOSE WRITE_PACE_MIB_PER_SECOND=${WRITE_PACE_MIB_PER_SECOND:-none} IO_DELAY_MS=${IO_DELAY_MS:-none}"
else
    scale_args=(--scale "leecher=$LEECHERS")
    if [[ "$LEECH_CLIENT" == retransmission ]]; then
        swarm_args+=(--profile daemon-leech)
        scale_args=(--scale leecher=0 --scale "daemon-leecher=$LEECHERS")
    fi
    echo "Swarm settings: SEED_CLIENT=$SEED_CLIENT LEECH_CLIENT=$LEECH_CLIENT LEECHERS=$LEECHERS LEECHER_DOWNLOAD_MBIT=${LEECHER_DOWNLOAD_MBIT:-none} BLOCK_PROFILING=$BLOCK_PROFILING DISK_IO_WORKERS=$DISK_IO_WORKERS PEER_ENCRYPTION=$PEER_ENCRYPTION PEER_TRANSPORT=$PEER_TRANSPORT WORK_STORAGE=$WORK_STORAGE EVICT_CACHE=$EVICT_CACHE SEED_VERIFY_MODE=$SEED_VERIFY_MODE SEQUENTIAL=$SEQUENTIAL RTT_MS=${RTT_MS:-none} IO_DELAY_MS=${IO_DELAY_MS:-none}"
fi

# Limits on the daemon's container. Each is unset by default.
io_caps=(READ_MIB_PER_SECOND READ_IOPS WRITE_MIB_PER_SECOND WRITE_IOPS)
limited=0
for name in DAEMON_MEMORY_MIB "${io_caps[@]}"; do
    if [[ -v "$name" ]]; then
        limited=1
        if [[ ! "${!name}" =~ ^[1-9][0-9]*$ ]]; then
            echo "$name must be a positive whole number" >&2
            exit 1
        fi
    fi
done
[[ -v DAEMON_CPUS ]] && limited=1
# The kernel caps writeback, not the writes that fill the page cache, so a
# write cap holds back only what waits for writeback: fdatasync().
for name in WRITE_MIB_PER_SECOND WRITE_IOPS; do
    if [[ -v "$name" && "$SYNC_ON_CLOSE" != 1 ]]; then
        echo "$name needs SYNC_ON_CLOSE=1: it caps writeback, which only fdatasync() waits for" >&2
        exit 1
    fi
    if [[ -v "$name" && "$FILES" -le 64 ]]; then
        echo "$name needs FILES above 64: with fewer, the daemon closes, and so syncs, a file only once it completes, mostly at the end" >&2
        exit 1
    fi
done
if (( limited )) && [[ "$DIRECTION" == upload && "$SEED_CLIENT" == libtorrent ]]; then
    echo 'Daemon limits apply to our daemon, not to the baseline seed' >&2
    exit 1
fi
if [[ -v DAEMON_MEMORY_MIB && "$WORK_STORAGE" == tmpfs && "$DIRECTION" == download ]]; then
    echo 'A memory limit needs bind storage to download: what the daemon writes to a tmpfs library counts against it' >&2
    exit 1
fi
IO_DEVICE=
IO_DEVICE_NUMBER=none
for name in "${io_caps[@]}"; do
    if [[ -v "$name" && "$WORK_STORAGE" != bind ]]; then
        echo "$name needs bind storage: it caps the block device behind the library" >&2
        exit 1
    fi
done
if [[ "$WORK_STORAGE" == bind ]]; then
    # The whole disk behind the library: the kernel's IO caps refuse partitions.
    library_source="$(findmnt --noheadings --output SOURCE --target "$WORK_DIRECTORY" || true)"
    library_source="${library_source%%[*}"
    # lsblk pads its columns.
    if library_type="$(lsblk --noheadings --nodeps --output TYPE "$library_source" 2> /dev/null)"; then
        if [[ "${library_type// /}" == part ]]; then
            library_source="/dev/$(lsblk --noheadings --nodeps --output PKNAME "$library_source" | tr -d ' ')"
        fi
        IO_DEVICE="$library_source"
        IO_DEVICE_NUMBER="$(lsblk --noheadings --nodeps --output MAJ:MIN "$library_source" | tr -d ' ')"
    fi
fi
for name in "${io_caps[@]}"; do
    if [[ -v "$name" && -z "$IO_DEVICE" ]]; then
        echo "$name needs WORK_DIRECTORY on a block device; it is on ${library_source:-an unknown filesystem}" >&2
        exit 1
    fi
done
# A read cap holds back only reads that miss the page cache.
for name in READ_MIB_PER_SECOND READ_IOPS; do
    if [[ -v "$name" && "$DIRECTION" == upload && "$EVICT_CACHE" != 1 ]]; then
        echo "$name needs EVICT_CACHE=1 to upload: the page cache holds the payload otherwise" >&2
        exit 1
    fi
    if [[ -v "$name" && "$DIRECTION" == download && ! -v DAEMON_MEMORY_MIB ]]; then
        echo "$name needs DAEMON_MEMORY_MIB to download: the page cache holds what the daemon wrote otherwise" >&2
        exit 1
    fi
done
if (( limited )); then
    echo "Daemon limits: DAEMON_MEMORY_MIB=${DAEMON_MEMORY_MIB:-none} DAEMON_CPUS=${DAEMON_CPUS:-none} READ_MIB_PER_SECOND=${READ_MIB_PER_SECOND:-none} READ_IOPS=${READ_IOPS:-none} WRITE_MIB_PER_SECOND=${WRITE_MIB_PER_SECOND:-none} WRITE_IOPS=${WRITE_IOPS:-none} on ${IO_DEVICE:-no device}"
fi
export IO_DEVICE_NUMBER DAEMON_MEMORY_MIB DAEMON_CPUS "${io_caps[@]}"

if git submodule status --recursive | grep '^-' > /dev/null; then
    echo 'Initialize dependencies first: git submodule update --init --recursive' >&2
    exit 1
fi
docker info > /dev/null

# A tmpfs for each copy of the payload, with room for the daemon's own files.
# The seeds' copy, in the download direction, has the library's size.
LIBRARY_TMPFS_MIB=$((SIZE_MIB + 64))
DOWNLOAD_TMPFS_MIB=$((SIZE_MIB + 64))
# Names this run's results and its directory in the library.
RUN_ID="swarm-$(date -u +%Y%m%dT%H%M%SZ)"
SWARM_RESULTS="$PWD/tools/profiling/results/$RUN_ID"
PROFILE_UID="$(id -u)"
PROFILE_GID="$(id -g)"
SOURCE_REVISION="$(git rev-parse HEAD)"
export LIBRARY_TMPFS_MIB DOWNLOAD_TMPFS_MIB RUN_ID SWARM_RESULTS PROFILE_UID PROFILE_GID SOURCE_REVISION

# The daemon image is the one run.sh uses.
docker compose -f tools/profiling/compose.yaml build
docker compose "${swarm_args[@]}" build

mkdir -p "$SWARM_RESULTS"
echo "Results: $SWARM_RESULTS"
if (( limited )); then
    limits="$SWARM_RESULTS/compose.limits.yaml"
    {
        echo "# The daemon's limits for this run, from run-swarm.sh."
        echo 'services:'
        echo '  benchmark:'
        if [[ -v DAEMON_MEMORY_MIB ]]; then
            # The same total for memory and swap allows no swap.
            echo "    mem_limit: $((DAEMON_MEMORY_MIB * 1048576))"
            echo "    memswap_limit: $((DAEMON_MEMORY_MIB * 1048576))"
        fi
        if [[ -v DAEMON_CPUS ]]; then
            echo "    cpus: $DAEMON_CPUS"
        fi
        if [[ -v READ_MIB_PER_SECOND || -v READ_IOPS || -v WRITE_MIB_PER_SECOND || -v WRITE_IOPS ]]; then
            echo '    blkio_config:'
        fi
        for cap in device_read_bps:READ_MIB_PER_SECOND:1048576 device_read_iops:READ_IOPS:1 \
                   device_write_bps:WRITE_MIB_PER_SECOND:1048576 device_write_iops:WRITE_IOPS:1; do
            IFS=: read -r key name unit <<< "$cap"
            if [[ -v "$name" ]]; then
                echo "      $key:"
                echo "        - path: $IO_DEVICE"
                echo "          rate: $((${!name} * unit))"
            fi
        done
    } > "$limits"
    swarm_args+=(-f "$limits")
fi
cleanup() {
    docker compose "${swarm_args[@]}" logs --no-color > "$SWARM_RESULTS/containers.log" 2>&1 || true
    docker compose "${swarm_args[@]}" down --volumes --remove-orphans --timeout 30 > /dev/null 2>&1 || true
    if [[ "$WORK_STORAGE" == bind ]]; then
        rm -rf "${WORK_DIRECTORY:?}/$RUN_ID"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
# Any container's exit stops the rest, and the run's status is the benchmark service's.
status=0
docker compose "${swarm_args[@]}" up "${scale_args[@]}" --exit-code-from benchmark || status=$?
if (( status == 0 )); then
    echo "Swarm run complete: $SWARM_RESULTS"
else
    echo "Swarm run failed; see $SWARM_RESULTS/failure.txt and containers.log" >&2
fi
exit "$status"
