#!/usr/bin/env bash
# This file Copyright © Mnemosaic LLC.
# It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
# or any future license endorsed by Mnemosaic LLC.
# License text can be found in the licenses/ folder.

# A session can hold a config dir that a launch cannot delegate to. A daemon is the
# everyday case, since it answers no interop interface. The launch has nowhere to hand
# off to and must not start a second session on that dir. It stays up with no session,
# its connection dialog saying why, and publishes its peer record so that a later
# launch reaches it instead of starting another client.
#
# The held dir then hosts the peer records a launch must not be stalled by (see
# mock-instance.py): one from a release before the bus ID, whose name a process that
# never answers now holds, and one from a bus that has since restarted. Each launch
# still ends on the daemon's lock. How long it takes to get there is the point, and
# the mock's log shows whether it was called at all.
#
# The Qt client stands in for both here: only Qt has an offscreen platform to
# reach its windows without a display.
#
# Usage: busy-test.sh <retransmission-daemon> <retransmission-qt|-> <mock-instance.py>
# Exits 77 (ctest SKIP) when the environment cannot run all of it. Without the mock's
# prerequisites the bare round still runs, and a failure there still fails the test.

set -u

SKIP=77
DAEMON_BIN="$1"
QT_BIN="$2"
MOCK="$3"

[ -x "$DAEMON_BIN" ] || exit "$SKIP"
[ "$QT_BIN" != "-" ] || exit "$SKIP"

. "$(dirname "$0")/mock-lib.sh"

# Every round needs a private session bus: the launch publishes its peer record on it,
# and a private bus never touches a developer's own session or any Transmission on it.
command -v dbus-run-session > /dev/null || exit "$SKIP"
if [ -z "${BUSY_TEST_ON_PRIVATE_BUS:-}" ]; then
    BUSY_TEST_ON_PRIVATE_BUS=1 exec dbus-run-session -- "$0" "$@"
fi

# The record rounds also need python3-gi to put the mock on that bus; without it,
# only the bare round runs (and a pass still skips the test).
record_rounds=1
if ! have_mock_prerequisites; then
    record_rounds=0
fi

workdir="$(mktemp -d)"
daemon_pid=''
trap 'stop_mocks; if [ -n "$daemon_pid" ]; then kill "$daemon_pid" 2> /dev/null; wait "$daemon_pid" 2> /dev/null; fi; rm -rf "$workdir"' EXIT

config_dir="$workdir/config"
mkdir -p "$config_dir"

# A port nobody else in this build is likely to want; the daemon needs one, and
# the test never speaks to it.
rpc_port=$((20000 + (RANDOM % 20000)))

"$DAEMON_BIN" -f -g "$config_dir" --port "$rpc_port" --no-portmap > "$workdir/daemon.log" 2>&1 &
daemon_pid=$!

# settings.json is proof the daemon owns the dir: only a session that owns one
# saves settings there. Asking for the lock here would answer nothing. It is an
# open-file-description lock, which a separate open in this shell does not
# contend with.
#
# The launch reads settings.json too. Without one it opens the connection dialog
# and waits for a user instead of starting the session that finds the dir held.
ready=0
for _ in $(seq 1 300); do
    if [ -f "$config_dir/settings.json" ]; then
        ready=1
        break
    fi
    kill -0 "$daemon_pid" 2> /dev/null || break
    sleep 0.1
done

if [ "$ready" -ne 1 ]; then
    echo "FAIL: the daemon never settled on '$config_dir'"
    sed -n '1,10p' "$workdir/daemon.log"
    exit 1
fi

# The launch's windows need no display.
export QT_QPA_PLATFORM=offscreen

failures=0

# Everything in the config dir is the daemon's, or was put there for the launch to
# read. The launch must leave all of it, settings and stats alike, exactly as found.
# Lock files and the peer record are the exception, because they are how sessions and
# launches negotiate, so a launch may write them.
snapshot() {
    (cd "$config_dir" && find . -type f ! -name 'lock*' ! -name 'dbus-peer' -exec cksum {} + | sort)
}

peer_record() {
    cksum "$config_dir/dbus-peer" 2> /dev/null
}

# One launch on the held dir. It publishes its own peer record once its start has found
# the dir held, and must still be running then, with nothing else changed. With `limit`,
# it must publish within that many seconds. `elapsed` is left set to how long it took.
launch_expecting_busy() {
    local label="$1"
    local limit="${2:-}"
    local before_files after_files before_record started pid published

    before_files="$(snapshot)"
    before_record="$(peer_record)"
    started="$(date +%s)"
    "$QT_BIN" -g "$config_dir" > /dev/null 2>&1 &
    pid=$!

    published=0
    for _ in $(seq 1 600); do
        if [ -n "$(peer_record)" ] && [ "$(peer_record)" != "$before_record" ]; then
            published=1
            break
        fi
        kill -0 "$pid" 2> /dev/null || break
        sleep 0.1
    done
    elapsed=$(($(date +%s) - started))

    if [ "$published" -eq 1 ]; then
        echo "ok: $label published itself on a config dir another session holds"
    else
        fail "$label never published itself on a config dir another session holds"
    fi

    # still running: a busy dir opens the connection dialog instead of quitting
    if kill -0 "$pid" 2> /dev/null; then
        echo "ok: $label stays up with no session"
        kill "$pid" 2> /dev/null
    else
        fail "$label exited on a config dir another session holds"
    fi
    wait "$pid" 2> /dev/null

    after_files="$(snapshot)"
    if [ "$after_files" = "$before_files" ]; then
        echo "ok: $label left the owner's files alone"
    else
        fail "$label changed the owner's config dir:"
        diff <(echo "$before_files") <(echo "$after_files")
    fi

    if [ -z "$limit" ]; then
        return
    fi

    if [ "$elapsed" -le "$limit" ]; then
        echo "ok: $label reached the lock in ${elapsed}s"
    else
        fail "$label took ${elapsed}s to reach the lock; the limit is ${limit}s"
    fi
}

elapsed=0
launch_expecting_busy "qt"

# What a stale record may add to that launch. A probe adds 3 s. A stall adds a default
# D-Bus call timeout, 25 s, or two or three of them. Measuring from the bare launch
# rather than from zero keeps a slow machine from reading as a stall.
record_limit=$((elapsed + 15))

if [ "$record_rounds" -eq 1 ]; then
    # The record a release before the bus ID left, once the bus has restarted and
    # given its name to a process that ignores calls. The launch asks that name once,
    # briefly, and starts.
    start_mock --silent "$config_dir" "$workdir/silent.log"
    launch_expecting_busy "qt (record naming a silent process)" "$record_limit"
    stop_mocks

    # A record from another bus, whose name a live client now holds. The bus ID alone
    # settles it: the launch starts without calling the name, and the mock, which would
    # answer and log any call, logs none.
    log="$workdir/other-bus.log"
    start_mock --other-bus "$config_dir" "$log"
    launch_expecting_busy "qt (record from another bus)" "$record_limit"
    expect_mock_uncalled "$log" "the name in a record from another bus"
    stop_mocks
fi

if [ "$failures" -ne 0 ]; then
    echo "$failures failure(s)"
    exit "$failures"
fi

# The bare round alone is not this test, so a pass without the record rounds is a skip.
if [ "$record_rounds" -ne 1 ]; then
    echo "skip: the record rounds need dbus-run-session and python3-gi"
    exit "$SKIP"
fi

echo "PASS"
