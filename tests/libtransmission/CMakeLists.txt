include(GoogleTest)

add_executable(libtransmission-test)

target_sources(libtransmission-test
    PRIVATE
        announce-list-test.cc
        announcer-test.cc
        announcer-udp-test.cc
        api-compat-test.cc
        bandwidth-test.cc
        benc-test.cc
        bep55-holepunch-test.cc
        bep55-introducer-store-test.cc
        bep55-test-utils.h
        bitfield-test.cc
        block-info-test.cc
        blocklist-download-test.cc
        blocklist-test.cc
        buffer-test.cc
        clients-test.cc
        completion-test.cc
        config-dir-lock-test.cc
        copy-test.cc
        crypto-test.cc
        dht-test.cc
        error-test.cc
        env-test.cc
        fake-timer.h
        file-piece-map-test.cc
        file-utils-test.cc
        file-test.cc
        getopt-test.cc
        handshake-test.cc
        history-test.cc
        inout-test.cc
        ip-cache-test.cc
        json-test.cc
        local-data-test-utils.h
        local-data-test.cc
        lpd-test.cc
        magnet-metainfo-test.cc
        makemeta-test.cc
        move-test.cc
        net-test.cc
        open-files-test.cc
        peer-io-test.cc
        peer-mgr-test.cc
        peer-mgr-wishlist-test.cc
        peer-msgs-test.cc
        peer-socket-tcp-test.cc
        peer-socket-utp-test.cc
        platform-test.cc
        port-forwarding-natpmp-test.cc
        port-forwarding-test.cc
        quark-test.cc
        remove-test.cc
        rename-test.cc
        resume-test.cc
        rpc-server-test.cc
        rpc-test.cc
        serializer-tests.cc
        session-alt-speeds-test.cc
        session-fixtures.h
        session-test.cc
        settings-fixtures.h
        settings-test.cc
        shared-string-test.cc
        siphash-test.cc
        strbuf-test.cc
        string-utils-test.cc
        subprocess-test-script.cmd
        subprocess-test.cc
        test-fixtures.h
        timer-test.cc
        torrent-builder-test.cc
        torrent-disk-io-test.cc
        torrent-files-test.cc
        torrent-magnet-test.cc
        torrent-metainfo-test.cc
        torrent-queue-test.cc
        torrent-test.cc
        torrents-test.cc
        tr-peer-info-test.cc
        types-test.cc
        utils-test.cc
        values-test.cc
        variant-test.cc
        watchdir-test.cc
        web-test.cc
        web-utils-test.cc
        wildmat-test.cc)

if(APPLE)
    target_sources(libtransmission-test
        PRIVATE
            utils-apple-test.mm)
endif()

set_property(
    TARGET libtransmission-test
    PROPERTY FOLDER "tests")

# Where the build installs the web client, relative to the data dir.
# The platform test lays out a data dir the same way and expects the lookup to find it.
get_filename_component(WEB_CLIENT_DIR_NAME ${TR_WEB_ASSETS} NAME)
file(RELATIVE_PATH WEB_CLIENT_INSTALL_SUBDIR ${CMAKE_INSTALL_FULL_DATADIR} ${TR_DATA_INSTALL_FULL_DIR}/${WEB_CLIENT_DIR_NAME})

target_compile_definitions(libtransmission-test
    PRIVATE
        -DLIBTRANSMISSION_TEST_ASSETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets"
        LIBTRANSMISSION_TEST_WEB_CLIENT_INSTALL_SUBDIR="${WEB_CLIENT_INSTALL_SUBDIR}"
        __TRANSMISSION__
        $<$<BOOL:${ENABLE_UTP}>:WITH_UTP>)

target_compile_options(libtransmission-test
    PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-Wno-sign-compare> # patches welcomed
        # the disk-IO test files have more sections than an MSVC object holds by default
        $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)

target_link_libraries(libtransmission-test
    PRIVATE
        ${TR_NAME}
        GTest::gtest_main
        dht::dht
        libarchive::libarchive
        transmission::fmt-header-only
        libevent::core
        libevent::extra
        natpmp::natpmp
        $<$<BOOL:${ENABLE_UTP}>:libutp::libutp>
        wildmat)

tr_setup_gtest_target(libtransmission-test "LT.")

# appended after the discovery include, so it sees the discovered tests
set_property(DIRECTORY APPEND
    PROPERTY TEST_INCLUDE_FILES ${CMAKE_CURRENT_SOURCE_DIR}/port-forwarding-natpmp-tests.cmake)

# TCP against µTP throughput through the peer IO alone; see the comment atop the source.
add_executable(transport-benchmark transport-benchmark.cc)

set_property(
    TARGET transport-benchmark
    PROPERTY FOLDER "tests")

target_compile_definitions(transport-benchmark
    PRIVATE
        __TRANSMISSION__
        $<$<BOOL:${ENABLE_UTP}>:WITH_UTP>)

target_link_libraries(transport-benchmark
    PRIVATE
        ${TR_NAME}
        dht::dht
        transmission::fmt-header-only
        libevent::core
        libevent::extra
        $<$<BOOL:${ENABLE_UTP}>:libutp::libutp>)

add_dependencies(all-tests transport-benchmark)

# A small transfer per transport, so the benchmark keeps building and working.
# Some µTP connections idle for libutp's 30 s keepalive interval before sending,
# so µTP's timeout leaves room for that wait.
add_test(
    NAME transport-benchmark-tcp-smoke
    COMMAND transport-benchmark --transport tcp --size-mib 4 --timeout 30)

# --idle-seconds reads getrusage(), which Windows lacks.
if(NOT WIN32)
    add_test(
        NAME transport-benchmark-idle-smoke
        COMMAND transport-benchmark --transport tcp --size-mib 4 --timeout 30 --idle-seconds 1)
endif()

if(ENABLE_UTP)
    add_test(
        NAME transport-benchmark-utp-smoke
        COMMAND transport-benchmark --transport utp --size-mib 4 --timeout 90)
endif()

# Re-run the disk-IO tests in ways that a plain run doesn't cover.
# A plain run takes the session's default, worker threads.
#
# A suite belongs here only if it drives a tr::LocalData op through a
# tr_session. A suite that issues no such op re-runs byte-identical, and
# the LocalData unit tests pick their backend themselves, so neither would
# gain anything from being listed.
if(NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR)
    set(DISK_IO_SUITES *IncompleteDirTest.*:MoveTest.*:RenameTest.*:RpcTest.*:UploadTest.*)

    # Without threads: the session thread does the workers' and the admin
    # lanes' work in an order that TR_LOCAL_DATA_SHUFFLE seeds. Completions
    # arrive late and out of order, as the ordering contract allows. Each
    # seed is a different schedule. A failure replays under its seed only
    # if the test's own events are deterministic: sockets and timers can
    # change which work is waiting at each pick.
    foreach(SEED 1 2 3)
        if(SEED EQUAL 1)
            set(TEST_NAME LT.ShuffledDiskIo)
        else()
            set(TEST_NAME LT.ShuffledDiskIo.seed${SEED})
        endif()

        add_test(
            NAME ${TEST_NAME}
            COMMAND libtransmission-test --gtest_filter=${DISK_IO_SUITES})

        set_tests_properties(${TEST_NAME}
            PROPERTIES
                ENVIRONMENT TR_LOCAL_DATA_SHUFFLE=${SEED})
    endforeach()

    # ...and once more on the synchronous backend, where the session
    # thread does each disk op inside the call that asks for it.
    add_test(
        NAME LT.SynchronousDiskIo
        COMMAND libtransmission-test --gtest_filter=${DISK_IO_SUITES})

    set_tests_properties(LT.SynchronousDiskIo
        PROPERTIES
            ENVIRONMENT TR_LOCAL_DATA_WORKERS=0)
endif()

add_custom_command(
    TARGET libtransmission-test
    PRE_BUILD
    COMMAND
        ${CMAKE_COMMAND}
        -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/subprocess-test-script.cmd
        $<TARGET_FILE_DIR:libtransmission-test>/subprocess-test.cmd)

add_executable(subprocess-test)

target_sources(subprocess-test
    PRIVATE
        subprocess-test-program.cc)

set_property(
    TARGET subprocess-test
    PROPERTY FOLDER "tests")

target_link_libraries(subprocess-test
    PRIVATE
        ${TR_NAME})

add_dependencies(libtransmission-test
    subprocess-test)
