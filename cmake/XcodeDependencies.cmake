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
