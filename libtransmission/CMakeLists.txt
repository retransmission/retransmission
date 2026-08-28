include(CheckAtomic)
include(CheckLibraryExists)
include(CMakePushCheckState)
include(CheckSymbolExists)

if(ENABLE_NLS)
    find_package(Intl)
endif()

check_symbol_exists(SO_REUSEPORT "sys/types.h;sys/socket.h" HAVE_SO_REUSEPORT)
cmake_push_check_state()
list(APPEND CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
check_symbol_exists(recvmmsg "sys/types.h;sys/socket.h" HAVE_RECVMMSG)
check_symbol_exists(sendmmsg "sys/types.h;sys/socket.h" HAVE_SENDMMSG)
cmake_pop_check_state()

add_compile_options(
    # equivalent of XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES for this directory
    $<$<AND:$<BOOL:${APPLE}>,$<OR:$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:Clang>>,$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>>:-fobjc-arc>)

add_library(${TR_NAME} STATIC)

if(ENABLE_BLOCK_PROFILING)
    target_compile_definitions(${TR_NAME} PRIVATE TR_ENABLE_BLOCK_PROFILING)
endif()

set(IS_APPLE_CLANG FALSE)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(IS_APPLE_CLANG TRUE)
endif()

target_sources(${TR_NAME}
    PRIVATE
        announce-list.cc
        announce-list.h
        announcer-common.cc
        announcer-common.h
        announcer-http.cc
        announcer-udp.cc
        announcer.cc
        announcer.h
        local-data-internal.h
        local-data-workers.cc
        local-data.cc
        local-data.h
        api-compat.cc
        api-compat.h
        bandwidth.cc
        bandwidth.h
        benc.h
        bep55-holepunch.cc
        bep55-holepunch.h
        bep55-introducer-store.h
        bitfield.cc
        bitfield.h
        block-data.h
        block-info.cc
        block-info.h
        blocklist-download.cc
        blocklist-download.h
        blocklist.cc
        blocklist.h
        clients.cc
        clients.h
        completion.cc
        completion.h
        config-dir-lock.cc
        config-dir-lock.h
        constants.h
        crypto-utils-ccrypto.cc
        crypto-utils-mbedtls.cc
        crypto-utils-openssl.cc
        crypto-utils-wolfssl.cc
        crypto-utils.cc
        crypto-utils.h
        converters.cc
        converters.h
        digest.h
        disk-activity-board.h
        error.cc
        error.h
        env.cc
        env.h
        file-piece-map.cc
        file-piece-map.h
        file-posix.cc
        file-utils.cc
        file-utils.h
        file-win32.cc
        file.cc
        file.h
        handshake.cc
        handshake.h
        history.h
        inout.cc
        inout.h
        ip-cache.cc
        ip-cache.h
        lock-file.cc
        lock-file.h
        log.cc
        log.h
        lru-cache.h
        magnet-metainfo.cc
        magnet-metainfo.h
        makemeta.cc
        makemeta.h
        mime-types.h
        net-interface.cc
        net-interface.h
        net.cc
        net.h
        open-files.cc
        open-files.h
        parsed-url.h
        peer-common.h
        peer-io.cc
        peer-io.h
        peer-mgr-wishlist.cc
        peer-mgr-wishlist.h
        peer-mgr.cc
        peer-mgr.h
        peer-mse.cc
        peer-mse.h
        peer-msgs.cc
        peer-msgs.h
        peer-socket-tcp.cc
        peer-socket-tcp.h
        peer-socket-utp.cc
        peer-socket-utp.h
        peer-socket.cc
        peer-socket.h
        platform.cc
        platform.h
        port-forwarding-natpmp.cc
        port-forwarding-natpmp.h
        port-forwarding-upnp.cc
        port-forwarding-upnp.h
        port-forwarding.cc
        port-forwarding.h
        profile.h
        quark.cc
        quark.h
        resume.cc
        resume.h
        retained-blocks.h
        rpc-server.cc
        rpc-server.h
        rpcimpl.cc
        rpcimpl.h
        serializer.h
        session-alt-speeds.cc
        session-alt-speeds.h
        session-id.cc
        session-id.h
        session-network.cc
        session-settings.h
        session-thread.cc
        session-thread.h
        session.cc
        session.h
        shared-string.cc
        shared-string.h
        siphash.cc
        siphash.h
        stats.cc
        stats.h
        storage-descriptor.cc
        storage-descriptor.h
        string-utils.cc
        string-utils.h
        $<$<BOOL:${IS_APPLE_CLANG}>:string-utils.mm>
        subprocess-posix.cc
        subprocess-win32.cc
        subprocess.h
        timer-ev.cc
        timer-ev.h
        timer.h
        torrent-builder.cc
        torrent-builder.h
        torrent-files.cc
        torrent-files.h
        torrent-magnet.cc
        torrent-magnet.h
        torrent-metainfo.cc
        torrent-metainfo.h
        torrent-queue.cc
        torrent-queue.h
        torrent.cc
        torrent.h
        torrents.cc
        torrents.h
        tr-assert.cc
        tr-assert.h
        tr-buffer.h
        tr-dht.cc
        tr-dht.h
        tr-getopt.cc
        tr-getopt.h
        tr-lpd.cc
        tr-lpd.h
        macros.h
        tr-strbuf.h
        tr-udp.cc
        tr-utp.cc
        tr-utp.h
        transmission.h
        types.h
        utils-ev.cc
        utils-ev.h
        utils.cc
        utils.h
        values.cc
        values.h
        variant-benc.cc
        variant-common.h
        variant-json.cc
        variant.cc
        variant.h
        verify.cc
        verify.h
        version.h.in
        watchdir-base.h
        watchdir-generic.cc
        watchdir-inotify.cc
        watchdir-kqueue.cc
        watchdir-win32.cc
        watchdir.cc
        watchdir.h
        web-utils.cc
        web-utils.h
        web.cc
        web.h
        webseed.cc
        webseed.h)

configure_file(version.h.in version.h)

target_sources(${TR_NAME}
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/version.h)

tr_allow_compile_if(
    [=[[CRYPTO_PKG STREQUAL "ccrypto"]]=]
        crypto-utils-ccrypto.cc
    [=[[CRYPTO_PKG STREQUAL "mbedtls"]]=]
        crypto-utils-mbedtls.cc
    [=[[CRYPTO_PKG STREQUAL "openssl"]]=]
        crypto-utils-openssl.cc
    [=[[CRYPTO_PKG STREQUAL "wolfssl"]]=]
        crypto-utils-wolfssl.cc
    [=[[WITH_INOTIFY]]=]
        watchdir-inotify.cc
    [=[[WITH_KQUEUE]]=]
        watchdir-kqueue.cc
    [=[[WIN32]]=]
        file-win32.cc
        subprocess-win32.cc
        watchdir-win32.cc
    [=[[NOT WIN32]]=]
        file-posix.cc
        subprocess-posix.cc)

target_compile_definitions(${TR_NAME}
    PRIVATE
        __TRANSMISSION__
        PACKAGE_DATA_DIR="${CMAKE_INSTALL_FULL_DATADIR}"
        $<$<BOOL:${WITH_INOTIFY}>:WITH_INOTIFY>
        $<$<BOOL:${WITH_KQUEUE}>:WITH_KQUEUE>
        $<$<BOOL:${ENABLE_UTP}>:WITH_UTP>
        $<$<BOOL:${HAVE_SO_REUSEPORT}>:HAVE_SO_REUSEPORT=1>
        $<$<BOOL:${HAVE_RECVMMSG}>:HAVE_RECVMMSG=1>
        $<$<BOOL:${HAVE_SENDMMSG}>:HAVE_SENDMMSG=1>
        # macOS declares IPV6_DONTFRAG only in its RFC 3542 socket API
        $<$<PLATFORM_ID:Darwin>:__APPLE_USE_RFC_3542>
    PUBLIC
        $<$<STREQUAL:${CRYPTO_PKG},ccrypto>:WITH_CCRYPTO>
        $<$<STREQUAL:${CRYPTO_PKG},mbedtls>:WITH_MBEDTLS>
        $<$<STREQUAL:${CRYPTO_PKG},openssl>:WITH_OPENSSL>
        $<$<STREQUAL:${CRYPTO_PKG},wolfssl>:WITH_WOLFSSL>
        $<$<BOOL:${Intl_FOUND}>:ENABLE_GETTEXT>)

tr_target_compile_definitions_for_functions(${TR_NAME}
    PRIVATE
        copyfile
        copy_file_range
        fallocate
        flock
        htonll
        ntohll
        posix_fadvise
        posix_fallocate
        pwritev
        sendfile64)

target_include_directories(${TR_NAME}
    PUBLIC
        ${CMAKE_CURRENT_BINARY_DIR}/..
        ${CMAKE_CURRENT_SOURCE_DIR}/..
        ${Intl_INCLUDE_DIRS})

if(ANDROID)
    find_library(log-lib log)
endif()

target_link_libraries(${TR_NAME}
    PRIVATE
        Threads::Threads
        libarchive::libarchive
        ZLIB::ZLIB
        CURL::libcurl
        FastFloat::fast_float
        psl::psl
        natpmp::natpmp
        miniupnpc::miniupnpc
        dht::dht
        $<$<BOOL:${ENABLE_UTP}>:libutp::libutp>
        ${Intl_LIBRARIES}
        ${LIBM_LIBRARY}
        ${LIBQUOTA_LIBRARY}
        ${TR_NETWORK_LIBRARIES}
        simdutf::simdutf
        wildmat
        transmission::yyjson
        MadlerCrcany
        $<$<BOOL:${WIN32}>:crypt32>
        $<$<BOOL:${WIN32}>:shlwapi>
        "$<$<BOOL:${APPLE}>:-framework Foundation>"
        "$<$<BOOL:${ANDROID}>:${log-lib}>"
        $<$<BOOL:${HAVE_LIBATOMIC}>:atomic>
    PUBLIC
        transmission::crypto_impl
        transmission::fmt-header-only
        Pal::Sigslot
        transmission::small
        libevent::core
        libevent::extra)
