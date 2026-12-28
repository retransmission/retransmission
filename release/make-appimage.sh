#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Makes an AppImage of the Qt client, in build/appimage/.
#
# usage: make-appimage.sh TAG
#
# TAG is the GitHub release that the AppImage is for, e.g. `nightly` or `4.2.0`.
#
# The AppImage needs the glibc of the distro it was made on, or a newer one.

set -eu

cd "$(dirname "$0")/.."
tag=$1
arch=$(uname -m)
name=Retransmission-$tag-$arch.AppImage

# Where updaters look for a newer AppImage.
# Betas have none, because updaters can't tell a new beta from a new nightly.
github='gh-releases-zsync|retransmission|retransmission'
case $tag in
    nightly) export LDAI_UPDATE_INFORMATION="$github|nightly|$name.zsync" ;;
    *-*) ;;
    *) export LDAI_UPDATE_INFORMATION="$github|latest|Retransmission-*-$arch.AppImage.zsync" ;;
esac

mkdir -p build/appimage
cd build/appimage

# The install prefix is compiled in. A path that users don't have
# keeps the app from loading the files of an installed Retransmission.
cmake -S ../.. -B obj -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PWD/AppDir/usr" \
    -DENABLE_DAEMON=OFF \
    -DENABLE_GTK=OFF \
    -DENABLE_IPO=OFF \
    -DENABLE_QT=ON \
    -DENABLE_TESTS=OFF \
    -DENABLE_UTILS=OFF \
    -DUSE_QT_VERSION=6 \
    -DUSE_SYSTEM_ARCHIVE=OFF
cmake --build obj
cmake --install obj --strip
(cd ../..; cp -r --parents licenses third-party/*/LICEN* third-party/*/COPYING build/appimage/AppDir/usr/share/doc/retransmission/)

# The app looks here for its translations and, because of XDG_DATA_DIRS below, for the web client
ln -sfn ../share/retransmission ../share/retransmission/translations AppDir/usr/bin

mkdir -p AppDir/apprun-hooks
cat > AppDir/apprun-hooks/retransmission.sh << 'EOF'
# The AppImage runtime sets this. zsh would use it as the name of every command that it runs.
unset ARGV0

# For the web client. Not usr/share: Qt would find the app's icon there and give trays its name,
# and trays that can't look up that name, such as GNOME's, wouldn't show the icon.
export XDG_DATA_DIRS="$this_dir/usr/bin:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"

# The bundled libcurl only knows the first of these. Setting that one would turn off its CA cache.
for ca in /etc/ssl/certs/ca-certificates.crt /etc/ssl/ca-bundle.pem /etc/pki/tls/certs/ca-bundle.crt; do
    [ ! -e "$ca" ] || break
done
[ "$ca" = /etc/ssl/certs/ca-certificates.crt ] || export CURL_CA_BUNDLE="${CURL_CA_BUNDLE:-$ca}"
EOF

# Qt's GTK plugin gives the app the desktop's icon theme.
# It uses the system's GTK, if there is one.
install -D -t AppDir/usr/plugins/platformthemes "$(qmake6 -query QT_INSTALL_PLUGINS)"/platformthemes/libqgtk3.so

for tool in \
    linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-"$arch".AppImage \
    linuxdeploy/linuxdeploy-plugin-qt/releases/download/1-alpha-20250213-1/linuxdeploy-plugin-qt-"$arch".AppImage \
    AppImage/type2-runtime/releases/download/20251108/runtime-"$arch"; do
    curl --fail --silent --show-error --location --remote-name "https://github.com/$tool"
done
sha256sum --check --ignore-missing << 'EOF'
620095110d693282b8ebeb244a95b5e911cf8f65f76c88b4b47d16ae6346fcff  linuxdeploy-aarch64.AppImage
c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d  linuxdeploy-x86_64.AppImage
bf1c24aff6d749b5cf423afad6f15abd4440f81dec1aab95706b25f6667cdcf1  linuxdeploy-plugin-qt-aarch64.AppImage
15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724  linuxdeploy-plugin-qt-x86_64.AppImage
00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444  runtime-aarch64
2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d  runtime-x86_64
EOF
chmod +x linuxdeploy-*

export APPIMAGE_EXTRACT_AND_RUN=1 # containers have no FUSE
export EXTRA_PLATFORM_PLUGINS='libqwayland-egl.so;libqwayland-generic.so'
export EXTRA_QT_MODULES='svg;waylandcompositor' # for the plugins that SVG icon themes and Wayland need
export LDAI_OUTPUT="$name"
export LDAI_RUNTIME_FILE="runtime-$arch"
export QMAKE=qmake6
./linuxdeploy-"$arch".AppImage --appdir AppDir --plugin qt
rm AppDir/usr/lib/libglib-2.0.so.0 # the system's GTK needs the system's GLib
./linuxdeploy-"$arch".AppImage --appdir AppDir --exclude-library 'libglib-2.0.so*' --output appimage
