#!/bin/bash
set -eu

# Xcode launched from the Dock doesn't inherit the shell's Homebrew paths.
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

case "$CONFIGURATION" in
    Release+Asserts) build_type=RelWithDebInfo ;;
    *) build_type="$CONFIGURATION" ;;
esac

# The macOS 27 SDK exposes pipe2 even when targeting older systems.
cmake -S "$SRCROOT" -B "$TR_CORE_DIR" -G Ninja \
    -DTR_XCODE_CORE=ON -DCMAKE_BUILD_TYPE="$build_type" \
    -DCMAKE_OSX_ARCHITECTURES="${ARCHS// /;}" \
    -DCMAKE_OSX_SYSROOT="$SDKROOT" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
    -DCMAKE_C_FLAGS=-g -DCMAKE_CXX_FLAGS=-g \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O2 -g" \
    -DEVENT__HAVE_PIPE2=OFF -DUSE_SYSTEM_DEFAULT=OFF -DWITH_CRYPTO=ccrypto \
    -DENABLE_IPO=OFF -DENABLE_NLS=OFF -DENABLE_TESTS=OFF \
    -DENABLE_DAEMON=OFF -DENABLE_UTILS=OFF \
    -DENABLE_MAC=OFF -DENABLE_QT=OFF -DENABLE_GTK=OFF
cmake --build "$TR_CORE_DIR" --target xcode-core
