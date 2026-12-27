# The native Xcode project links one archive from the bundled dependencies.
target_compile_definitions(${TR_NAME} PRIVATE BUILD_MAC_CLIENT)

file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/InfoPlist.h" CONTENT
"#define VERSION_STRING_INFOPLIST @TR_SEMVER@
#define BUILD_STRING_INFOPLIST @CFBUNDLE_VERSION@
" @ONLY)

# Only project-built static libraries contribute archives. CMake follows the
# client link graph through aliases, interface targets and private dependencies.
function(tr_expose_xcode_archives dir)
    get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        get_target_property(type "${target}" TYPE)
        if(type STREQUAL "STATIC_LIBRARY")
            set_property(TARGET "${target}" PROPERTY INTERFACE_TR_ARCHIVES "$<TARGET_FILE:${target}>")
        endif()
    endforeach()
    get_property(children DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(child IN LISTS children)
        tr_expose_xcode_archives("${child}")
    endforeach()
endfunction()
tr_expose_xcode_archives("${CMAKE_CURRENT_SOURCE_DIR}")

# The app also uses libwoke directly.
add_library(xcode_clients INTERFACE)
target_link_libraries(xcode_clients INTERFACE ${TR_NAME} woke::woke)
set_property(TARGET xcode_clients PROPERTY TRANSITIVE_LINK_PROPERTIES TR_ARCHIVES)
set(core_archives "$<REMOVE_DUPLICATES:$<TARGET_PROPERTY:xcode_clients,INTERFACE_TR_ARCHIVES>>")

add_custom_command(
    OUTPUT libtransmission-xcode.a
    COMMAND /usr/bin/libtool -static -o libtransmission-xcode.a "${core_archives}"
    DEPENDS "${core_archives}"
    COMMAND_EXPAND_LISTS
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
