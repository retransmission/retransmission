#!/bin/bash
set -eu

# Xcode launched from the Dock doesn't inherit the shell's Homebrew paths.
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

for tool in cmake ninja; do
    if ! command -v "$tool" >/dev/null; then
        echo "error: $tool is missing from PATH. Install the build tools with 'brew install cmake ninja'." >&2
        exit 1
    fi
done

case "$CONFIGURATION" in
    Release+Asserts) build_type=RelWithDebInfo ;;
    *) build_type="$CONFIGURATION" ;;
esac

flags=-g
if [[ ${ENABLE_ADDRESS_SANITIZER:-} == YES ]]; then flags+=" -fsanitize=address"; fi
if [[ ${ENABLE_THREAD_SANITIZER:-} == YES ]]; then flags+=" -fsanitize=thread"; fi
if [[ ${ENABLE_UNDEFINED_BEHAVIOR_SANITIZER:-} == YES ]]; then flags+=" -fsanitize=undefined"; fi

# TOOLCHAIN_DIR can point to the Metal toolchain, which has no C or C++ compiler.
cc=$(xcrun --find clang)
cxx=$(xcrun --find clang++)

args=(
    -DCMAKE_C_COMPILER="$cc"
    -DCMAKE_CXX_COMPILER="$cxx"
    -DTR_XCODE_CORE=ON -DCMAKE_BUILD_TYPE="$build_type"
    -DCMAKE_OSX_ARCHITECTURES="${ARCHS// /;}"
    -DCMAKE_OSX_SYSROOT="$SDKROOT"
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET"
    -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags"
    -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O2 -g" -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O2 -g"
    -DUSE_SYSTEM_DEFAULT=OFF -DWITH_CRYPTO=ccrypto
    -DENABLE_IPO=OFF -DENABLE_NLS=OFF -DENABLE_TESTS=OFF
    -DENABLE_DAEMON=OFF -DENABLE_UTILS=OFF
    -DENABLE_MAC=OFF -DENABLE_QT=OFF -DENABLE_GTK=OFF
)
for key in TR_USER_AGENT_NAME TR_USER_AGENT_VERSION TR_PEER_ID_PREFIX; do
    if [[ -n ${!key:-} ]]; then
        args+=("-D$key:STRING=${!key}")
    else
        args+=("-U$key")
    fi
done

# Ninja tracks CMake files. Reconfigure explicitly when Xcode settings change.
mkdir -p "$TR_CORE_DIR"
settings="$TR_CORE_DIR/xcode-settings"
# Ninja embeds the versioned CMake path behind Homebrew's symlink.
cmake_path=$(realpath "$(command -v cmake)")
printf '%s\0' "$SRCROOT" "$TR_CORE_DIR" "$cmake_path" "${args[@]}" > "$settings.new"
if [[ ! -f "$TR_CORE_DIR/build.ninja" || ! -f "$TR_CORE_DIR/CMakeCache.txt" ]] || ! cmp -s "$settings.new" "$settings"; then
    # CMake caches absolute paths and SDK checks across reconfigurations.
    rm -f "$settings" "$TR_CORE_DIR/CMakeCache.txt"
    rm -rf "${TR_CORE_DIR:?}/CMakeFiles"
    cmake -S "$SRCROOT" -B "$TR_CORE_DIR" -G Ninja "${args[@]}"
    mv "$settings.new" "$settings"
fi
if [[ ${ACTION:-} == indexbuild ]]; then
    cmake --build "$TR_CORE_DIR" --target xcode-headers
else
    cmake --build "$TR_CORE_DIR" --target xcode-core
fi
