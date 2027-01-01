# Running tests locally

Start at the root of a Git checkout with the [build prerequisites](../Building-Transmission.md)
and Ninja installed. Use a separate build directory for each configuration.

## Build and run the test suite

This configuration exercises the core and the shared application layer
without requiring GTK or Qt.

```sh
git submodule update --init --recursive
cmake -S . -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_TESTS=ON -DENABLE_GTK=OFF -DENABLE_QT=OFF
cmake --build build/tests --target all-tests
ctest --test-dir build/tests --output-on-failure --no-tests=error
```

The [all-tests target](../../tests/CMakeLists.txt) builds the executables
that CTest needs, including helpers and transport benchmarks.
CTest discovers GoogleTest cases when it runs. Build before listing tests
with `ctest --test-dir build/tests -N`.

## Shorten the edit and test cycle

Rebuild the affected executable after each edit. For example, to check
connection retries in the core, run the handshake suite.

```sh
cmake --build build/tests --target libtransmission-test
ctest --test-dir build/tests -R '^LT[.]HandshakeTest[.]' --output-on-failure --no-tests=error
```

For polling in the GTK and Qt application layer, run the session poller suite.
Its mock RPC server needs permission to listen on `127.0.0.1`.

```sh
cmake --build build/tests --target libtransmission-app-test
ctest --test-dir build/tests -R '^LTA[.]AppSessionPollerTest[.]' --output-on-failure --no-tests=error
```

The prefixes belong to CTest. A GoogleTest filter passed directly to
a test executable uses the suite and case names without `LT.` or `LTA.`.
Keep `--no-tests=error` so a misspelled CTest filter fails the run.

## Check client-specific behavior

For GTK or Qt, repeat the configuration in a fresh directory, changing
the corresponding option to `-DENABLE_GTK=ON` or `-DENABLE_QT=ON`.
Build the client as well as `all-tests` and check which tests CTest lists.
Shared application tests cannot verify widget behavior.

For AppKit changes, [build the native app with Xcode](../Building-Transmission.md#on-macos)
and exercise the affected interaction. When reporting a failure, include
the revision, platform, configuration, selected tests and first failing output.
