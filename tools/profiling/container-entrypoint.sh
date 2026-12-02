#!/bin/sh
# Transmission sends UDP, and so µTP, only once it has found its own source address, which needs a
# route to the internet. The benchmark network is internal and has none, so eth0 gets a default
# route without a gateway: the lookup succeeds, and nothing can leave the network, because no
# address outside it answers on eth0. Then the benchmark runs as the invoking user.
set -e
# Without NET_ADMIN, ip prints its error and only µTP runs fail; TCP does not need the route.
ip route show default | grep -q . || ip route add default dev eth0 || true
# LINK_RATE_MBIT shapes the path between the two daemons, which share this container and so talk
# over loopback: netem adds LINK_RTT_MS (half per crossing), then tbf limits the rate into a queue of
# LINK_QUEUE_MS, at an Ethernet MTU. Both directions share that queue, so the leech's ACKs wait behind
# the seed's data; tools/profiling/transport/transport-link.py gives them a path of their own.
if [ -n "${LINK_RATE_MBIT:-}" ]; then
    mtu=1500
    # awk, not $(( )): the settings may be fractional, as transport-link.py's are.
    limit=$(awk -v rate="$LINK_RATE_MBIT" -v queue="${LINK_QUEUE_MS:-50}" 'BEGIN { printf "%d", rate * 125 * queue }')
    delay_us=$(awk -v rtt="${LINK_RTT_MS:-0}" 'BEGIN { printf "%d", rtt * 500 }')
    [ "$limit" -ge $((2 * mtu)) ] || limit=$((2 * mtu))
    ip link set lo mtu $mtu
    # netem only delays, and its limit counts every packet waiting out the delay; the queue is tbf's.
    tc qdisc add dev lo root handle 1: netem delay "${delay_us}us" limit 100000
    tc qdisc add dev lo parent 1:1 handle 10: tbf rate "${LINK_RATE_MBIT}mbit" burst $((2 * mtu)) limit "$limit"
    tc qdisc show dev lo >&2
fi
exec setpriv --reuid="${PROFILE_UID:-1000}" --regid="${PROFILE_GID:-1000}" --clear-groups \
    env HOME=/tmp python3 /src/tools/profiling/benchmark.py "$@"
