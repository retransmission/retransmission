#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Makes the unsigned Ubuntu source packages that a Launchpad PPA builds from,
# in build/ubuntu/.
#
# usage: make-ubuntu-source.sh [REBUILD]
#
# To upload a version again, give a higher REBUILD number each time.

set -eu

cd "$(dirname "$0")/.."
date=$(TZ=UTC git log -1 --date=format-local:%Y%m%d.%H%M --format=%cd)
cmake -S . -B build/ubuntu/obj
cmake --build build/ubuntu/obj --target package_source

mkdir build/ubuntu/src
cd build/ubuntu/src
tar -xf ../obj/retransmission-*.tar.xz --strip-components=1
mv dist/debian .

# apt sorts '~' before everything: 4.2.0~~dev.DATE < 4.2.0~beta.1 < 4.2.0
version=$(basename ../obj/retransmission-*.tar.xz .tar.xz |
    sed "s/^retransmission-//; s/+r.*//; s/dev$/dev.$date/; s/-dev/~~dev/; s/-/~/")

for ubuntu in 26.04:resolute 26.10:stonking; do
    cat > debian/changelog << EOF
retransmission ($version~ubuntu${ubuntu%:*}${1:+.$1}) ${ubuntu#*:}; urgency=medium

  * Build of $(cd ../../..; git rev-parse HEAD).

 -- $(sed -n 's/^Maintainer: //p' debian/control)  $(date -R)
EOF
    dpkg-buildpackage --build=source --no-pre-clean --no-check-builddeps --unsigned-source --unsigned-changes
done
