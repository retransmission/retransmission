---
name: retransmission-build-test
description: Choose and run focused CMake builds and tests for a Retransmission change, including core, GTK, Qt, daemon and utility changes. Use retransmission-macos-build for the native app.
---

# Select a local test

From the repository root, check the [prerequisites](../../../docs/Building-Transmission.md)
and initialize submodules in a fresh checkout. Inspect the active build
cache before reusing it. For a fresh Ninja build of the core and shared
application tests, run the following.

```sh
cmake -S . -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_TESTS=ON -DENABLE_GTK=OFF -DENABLE_QT=OFF
cmake --build build/tests --target all-tests
ctest --test-dir build/tests -N
```

- For engine logic, rebuild `libtransmission-test` and select the relevant
  `LT.` cases. For shared GTK and Qt logic, rebuild `libtransmission-app-test`
  and select `LTA.` cases. Inspect [test targets](../../../tests/CMakeLists.txt)
  for helpers and integration coverage.
- For a client change, enable the affected toolkit explicitly in a separate
  build. Build the client itself. An AUTO setting can omit a missing toolkit.
- For the daemon or a utility, build the affected executable too. Exercise
  the changed command with temporary data and a separate configuration.

CTest discovers cases at test time. For example, after a handshake edit run
`ctest --test-dir build/tests -R '^LT[.]HandshakeTest[.]' --output-on-failure --no-tests=error`.
For a broader run omit the filter. Inspect the first failure for missing
fixtures or denied loopback access before attributing it to the change.
Report the selected configuration, filter, counts and untested clients.
