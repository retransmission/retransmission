# The native project targets a known macOS SDK and ships Darwin feature
# headers for both libraries. Use libarchive's own source list directly.
add_subdirectory(third-party/libarchive/libarchive EXCLUDE_FROM_ALL)
target_compile_definitions(archive_static PRIVATE HAVE_CONFIG_H PUBLIC LIBARCHIVE_STATIC)
target_include_directories(archive_static PRIVATE third-party/libarchive-config)
add_library(libarchive::libarchive ALIAS archive_static)

set(event_config "${CMAKE_CURRENT_BINARY_DIR}/event-config")
configure_file(third-party/macosx-libevent-event-config.h "${event_config}/event2/event-config.h" COPYONLY)
configure_file(third-party/macosx-libevent-evconfig-private.h "${event_config}/evconfig-private.h" COPYONLY)

add_library(event_static STATIC)
foreach(source IN ITEMS
    buffer bufferevent bufferevent_filter bufferevent_pair bufferevent_ratelim bufferevent_sock
    evdns event evmap evthread evutil evutil_rand evutil_time http kqueue listener log poll select signal)
    target_sources(event_static PRIVATE third-party/libevent/${source}.c)
endforeach()
target_include_directories(event_static PUBLIC "${event_config}" third-party/libevent/include)
add_library(libevent::core ALIAS event_static)
add_library(libevent::extra ALIAS event_static)

function(tr_add_xcode_network_dependencies)
    # Match the include paths used by installed packages.
    set(network_headers "${CMAKE_CURRENT_BINARY_DIR}/network-headers")
    add_subdirectory(third-party/dht EXCLUDE_FROM_ALL)
    configure_file(third-party/dht/dht.h "${network_headers}/dht/dht.h" COPYONLY)
    target_include_directories(dht INTERFACE "${network_headers}")
    add_library(dht::dht ALIAS dht)

    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS third-party/libnatpmp/VERSION)
    # Make libnatpmp's option() respect the local static build setting.
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(BUILD_SHARED_LIBS OFF)
    add_subdirectory(third-party/libnatpmp EXCLUDE_FROM_ALL)
    # On case-insensitive volumes libnatpmp's VERSION shadows C++ <version>.
    foreach(header IN ITEMS natpmp.h natpmp_declspec.h)
        configure_file("third-party/libnatpmp/${header}" "${network_headers}/${header}" COPYONLY)
    endforeach()
    set_property(TARGET natpmp PROPERTY INTERFACE_INCLUDE_DIRECTORIES "${network_headers}")
    target_compile_definitions(natpmp INTERFACE NATPMP_STATICLIB)
    add_library(natpmp::natpmp ALIAS natpmp)

    set(UPNPC_BUILD_STATIC ON)
    set(UPNPC_BUILD_SHARED OFF)
    set(UPNPC_BUILD_TESTS OFF)
    set(UPNPC_BUILD_SAMPLE OFF)
    set(UPNPC_NO_INSTALL ON)
    add_subdirectory(third-party/miniupnp/miniupnpc EXCLUDE_FROM_ALL)
    file(CREATE_LINK "${TR_THIRD_PARTY_SOURCE_DIR}/miniupnp/miniupnpc/include"
        "${network_headers}/miniupnpc" SYMBOLIC)
    target_include_directories(libminiupnpc-static INTERFACE "${network_headers}")
endfunction()
tr_add_xcode_network_dependencies()
