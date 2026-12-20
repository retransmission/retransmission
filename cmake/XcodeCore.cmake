# The native Xcode project links one archive from the bundled dependencies.
target_compile_definitions(${TR_NAME} PRIVATE BUILD_MAC_CLIENT)

file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/InfoPlist.h" CONTENT
"#define VERSION_STRING_INFOPLIST @TR_SEMVER@
#define BUILD_STRING_INFOPLIST @CFBUNDLE_VERSION@
" @ONLY)

set(core_archives
    $<TARGET_FILE:${TR_NAME}>
    $<TARGET_FILE:woke::woke>
    $<TARGET_FILE:event_static>
    $<TARGET_FILE:libutp::libutp>
    $<TARGET_FILE:MadlerCrcany>
    $<TARGET_FILE:yyjson>
    $<TARGET_FILE:simdutf::simdutf>
    $<TARGET_FILE:archive_static>
    $<TARGET_FILE:dht::dht>
    $<TARGET_FILE:miniupnpc::miniupnpc>
    $<TARGET_FILE:natpmp::natpmp>
    $<TARGET_FILE:psl::psl>)

add_custom_command(
    OUTPUT libtransmission-xcode.a
    COMMAND /usr/bin/libtool -static -o libtransmission-xcode.a ${core_archives}
    DEPENDS ${core_archives}
    VERBATIM)
# Generator expressions resolve transitive definitions at generation time.
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/core-definitions.txt"
    CONTENT "$<JOIN:$<TARGET_PROPERTY:${TR_NAME},INTERFACE_COMPILE_DEFINITIONS>,\n>\n")

set(header_script "${CMAKE_CURRENT_LIST_DIR}/XcodeCoreHeader.cmake")
add_custom_command(
    OUTPUT CoreConfig.h
    COMMAND "${CMAKE_COMMAND}" -P "${header_script}"
    DEPENDS core-definitions.txt "${header_script}"
    VERBATIM)
add_custom_target(xcode-headers DEPENDS CoreConfig.h)
add_custom_target(xcode-core DEPENDS libtransmission-xcode.a CoreConfig.h)
