# syntax=docker/dockerfile:1
# The swarm rig's libtorrent peer. The build context is this directory alone.
FROM debian:trixie-slim

RUN rm -f /etc/apt/apt.conf.d/docker-clean
RUN --mount=type=cache,id=swarm-peer-apt-cache,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,id=swarm-peer-apt-lists,target=/var/lib/apt/lists,sharing=locked \
    apt-get update && apt-get install -y --no-install-recommends python3 python3-libtorrent

COPY peer.py /opt/swarm/peer.py
ENTRYPOINT ["python3", "/opt/swarm/peer.py"]
