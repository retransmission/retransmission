include(CheckLibraryExists)
include(CheckSymbolExists)

set(LIBNAME ${TR_NAME}-app)

add_library(${LIBNAME} STATIC)
add_library(transmission::app ALIAS ${LIBNAME})

target_sources(${LIBNAME}
    PRIVATE
        add-data.cc
        add-data.h
        app.cc
        app.h
        converters.cc
        converters.h
        dbus-peer-record.cc
        dbus-peer-record.h
        display-modes.h
        duration.h
        favicon-cache.h
        filter-counts.cc
        filter-counts.h
        free-space.cc
        free-space.h
        interop-names.h
        interop.cc
        interop.h
        keyed-rows.h
        open-path.cc
        open-path.h
        option-ranges.h
        peer-list.cc
        peer-list.h
        prefs.cc
        prefs.h
        remove-prompt.cc
        remove-prompt.h
        rpc-client.cc
        rpc-client.h
        rpc-queue.h
        session-poller.cc
        session-poller.h
        session.cc
        session.h
        startup-coordinator.cc
        startup-coordinator.h
        sum.h
        torrent-creator.cc
        torrent-creator.h
        torrent-details.cc
        torrent-details.h
        torrent-filter.cc
        torrent-filter.h
        torrent-icon.h
        torrent-keys.h
        torrent-list.cc
        torrent-list.h
        torrent-sort.cc
        torrent-sort.h
        torrent-status.cc
        torrent-status.h
        torrent.cc
        torrent.h
        tracker-status.cc
        tracker-status.h
        transfer-stats.cc
        transfer-stats.h
        trash.cc
        trash.h
        uniform-value.h
        units.cc
        units.h
        watch-dir.cc
        watch-dir.h)

target_include_directories(${LIBNAME}
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/..
        ${CMAKE_CURRENT_BINARY_DIR}/..)

target_link_libraries(${LIBNAME}
    PUBLIC
        ${TR_NAME}
        transmission::fmt-header-only
        Pal::Sigslot
        transmission::small
        woke::woke)
