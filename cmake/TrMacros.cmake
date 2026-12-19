include(CheckFunctionExists)
include(CheckIncludeFile)

macro(tr_setup_gtest_target TARGET_NAME TEST_PREFIX)
    if(NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR)
        # PRE_TEST enumerates at ctest time; the POST_BUILD default runs the
        # fresh binary during the build, where concurrent LTO links can starve
        # it past DISCOVERY_TIMEOUT.
        gtest_discover_tests(${TARGET_NAME}
            TEST_PREFIX "${TEST_PREFIX}"
            DISCOVERY_MODE PRE_TEST
            DISCOVERY_TIMEOUT 60)
    else()
        add_test(
            NAME ${TARGET_NAME}
            COMMAND ${TARGET_NAME})
    endif()
endmacro()

macro(tr_auto_option_changed NAME ACC VAL FIL STK)
    if(NOT ("${VAL}" STREQUAL "AUTO" OR "${VAL}" STREQUAL "ON" OR "${VAL}" STREQUAL "OFF"))
        if("${VAL}" STREQUAL "0" OR "${VAL}" STREQUAL "NO" OR "${VAL}" STREQUAL "FALSE" OR "${VAL}" STREQUAL "N")
            set_property(CACHE ${NAME} PROPERTY VALUE OFF)
        elseif("${VAL}" MATCHES "^[-+]?[0-9]+$" OR "${VAL}" STREQUAL "YES" OR "${VAL}" STREQUAL "TRUE" OR "${VAL}" STREQUAL "Y")
            set_property(CACHE ${NAME} PROPERTY VALUE ON)
        else()
            message(FATAL_ERROR "Option '${NAME}' set to unrecognized value '${VAL}'. Should be boolean or 'AUTO'.")
        endif()
    endif()
endmacro()

macro(tr_auto_option NAME DESC VAL)
    set(${NAME} "${VAL}"
        CACHE STRING "${DESC}")
    set_property(CACHE ${NAME} PROPERTY STRINGS "AUTO;ON;OFF")
    variable_watch(${NAME} tr_auto_option_changed)
endmacro()

macro(tr_fixup_auto_option NAME ISFOUND ISREQ)
    if(${ISFOUND})
        set_property(CACHE ${NAME} PROPERTY VALUE ON)
    elseif(NOT (${ISREQ}))
        set_property(CACHE ${NAME} PROPERTY VALUE OFF)
    endif()
endmacro()

function(tr_list_option_changed NAME ACC VAL FIL STK)
    get_property(VAR_STRINGS CACHE ${NAME} PROPERTY STRINGS)
    string(TOUPPER "${VAL}" VAL_UPCASE)
    foreach(X ${VAR_STRINGS})
        string(TOUPPER "${X}" X_UPCASE)
        if("${VAL_UPCASE}" STREQUAL "${X_UPCASE}")
            if(NOT "${VAL}" STREQUAL "${X}")
                set_property(CACHE ${NAME} PROPERTY VALUE "${X}")
                message(STATUS ">>> (list) ${NAME} -> ${X}")
            endif()
            return()
        endif()
    endforeach()
    string(REPLACE ";" "', '" VAR_STRINGS "${VAR_STRINGS}")
    message(FATAL_ERROR "Option '${NAME}' set to unrecognized value '${VAL}'. Should be one of '${VAR_STRINGS}'.")
endfunction()

macro(tr_list_option NAME DESC VAL)
    set(${NAME} "${VAL}" CACHE STRING "${DESC}")
    set_property(CACHE ${NAME} PROPERTY STRINGS "${VAL};${ARGN}")
    variable_watch(${NAME} tr_list_option_changed)
endmacro()

macro(tr_fixup_list_option NAME FVAL ISFOUND RVAL ISREQ)
    if(${ISFOUND})
        set_property(CACHE ${NAME} PROPERTY VALUE "${FVAL}")
    elseif(NOT (${ISREQ}))
        set_property(CACHE ${NAME} PROPERTY VALUE "${RVAL}")
    endif()
endmacro()

macro(tr_get_required_flag IVAR OVAR)
    set(${OVAR})
    if(${IVAR} AND NOT ${IVAR} STREQUAL "AUTO")
        set(${OVAR} REQUIRED)
    endif()
endmacro()

function(tr_make_id INPUT OVAR)
    string(TOUPPER "${INPUT}" ID)
    string(REGEX REPLACE "[^A-Z0-9]+" "_" ID "${ID}")
    # string(REGEX REPLACE "^_+|_+$" "" ID "${ID}")
    set(${OVAR} "${ID}" PARENT_SCOPE)
endfunction()

function(tr_string_unindent RESULT_VAR TEXT)
    if(TEXT MATCHES [==[^([ ]+)]==])
        string(REGEX REPLACE "(^|\n)${CMAKE_MATCH_1}($|.)" "\\1\\2" TEXT "${TEXT}")
    endif()
    set(${RESULT_VAR} "${TEXT}" PARENT_SCOPE)
endfunction()

function(tr_process_list_conditions VAR_PREFIX)
    set(ALLOWED_ITEMS)
    set(DISALLOWED_ITEMS)

    set(ALLOW TRUE)
    foreach(ARG IN LISTS ARGN)
        if(ARG MATCHES [==[^\[(.+)\]$]==])
            set(COND "${CMAKE_MATCH_1}")
            string(STRIP "${COND}" COND)
            cmake_language(EVAL CODE "\
                if(${COND})
                    set(ALLOW TRUE)
                else()
                    set(ALLOW FALSE)
                endif()")
        elseif(ALLOW)
            list(APPEND ALLOWED_ITEMS "${ARG}")
        else()
            list(APPEND DISALLOWED_ITEMS "${ARG}")
        endif()
    endforeach()

    set(${VAR_PREFIX}_ALLOWED "${ALLOWED_ITEMS}" PARENT_SCOPE)
    set(${VAR_PREFIX}_DISALLOWED "${DISALLOWED_ITEMS}" PARENT_SCOPE)
endfunction()

function(tr_add_external_auto_library ID PACKAGENAME)
    cmake_parse_arguments(PARSE_ARGV 2 _TAEAL_ARG
        "SUBPROJECT;HEADER_ONLY"
        "LIBNAME;SOURCE_DIR;TARGET"
        "CMAKE_ARGS;COMPONENTS")

    set(_TAEAL_SOURCE_DIR "${TR_THIRD_PARTY_SOURCE_DIR}")
    set(_TAEAL_BINARY_DIR "${TR_THIRD_PARTY_BINARY_DIR}")
    if (_TAEAL_ARG_SOURCE_DIR)
        string(APPEND _TAEAL_SOURCE_DIR "/${_TAEAL_ARG_SOURCE_DIR}")
        string(APPEND _TAEAL_BINARY_DIR "/${_TAEAL_ARG_SOURCE_DIR}.bld")
    else()
        string(APPEND _TAEAL_SOURCE_DIR "/${PACKAGENAME}")
        string(APPEND _TAEAL_BINARY_DIR "/${PACKAGENAME}.bld")
    endif()

    if(USE_SYSTEM_${ID})
        tr_get_required_flag(USE_SYSTEM_${ID} SYSTEM_${ID}_IS_REQUIRED)
        set(_TAEAL_QUIET)
        if(NOT SYSTEM_${ID}_IS_REQUIRED)
            set(_TAEAL_QUIET QUIET)
        endif()
        # Fail here rather than via find_package(REQUIRED) so the error can name the way out.
        # find_package() still reports why it rejected the system copy.
        find_package(${PACKAGENAME} ${${ID}_MINIMUM} ${_TAEAL_QUIET}
            COMPONENTS ${_TAEAL_ARG_COMPONENTS})
        if(SYSTEM_${ID}_IS_REQUIRED AND NOT ${PACKAGENAME}_FOUND)
            message(FATAL_ERROR
                "USE_SYSTEM_${ID} is ON, but no suitable system ${PACKAGENAME} was found. "
                "Pass -DUSE_SYSTEM_${ID}=OFF to build the bundled copy instead.")
        endif()
        tr_fixup_auto_option(USE_SYSTEM_${ID} ${PACKAGENAME}_FOUND SYSTEM_${ID}_IS_REQUIRED)
    endif()

    if(USE_SYSTEM_${ID})
        unset(${PACKAGENAME}_UPSTREAM_TARGET)
    elseif(_TAEAL_ARG_SUBPROJECT)
        foreach(ARG IN LISTS _TAEAL_ARG_CMAKE_ARGS)
            if(ARG MATCHES "^-D([^=: ]+)(:[^= ]+)?=(.*)$")
                set(${CMAKE_MATCH_1} ${CMAKE_MATCH_3} CACHE INTERNAL "")
            endif()
        endforeach()

        set(_TAEAL_SUBDIR_SYSTEM)
        if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.25)
            set(_TAEAL_SUBDIR_SYSTEM SYSTEM)
        endif()
        add_subdirectory("${_TAEAL_SOURCE_DIR}" "${_TAEAL_BINARY_DIR}" EXCLUDE_FROM_ALL ${_TAEAL_SUBDIR_SYSTEM})
    else()
        if(NOT _TAEAL_ARG_LIBNAME)
            message(FATAL_ERROR "LIBNAME must be specified if not SUBPROJECT")
        endif ()

        set(${PACKAGENAME}_UPSTREAM_TARGET "_${_TAEAL_ARG_LIBNAME}")
        set(${PACKAGENAME}_PREFIX "${_TAEAL_BINARY_DIR}/pfx")

        set(${PACKAGENAME}_INCLUDE_DIR "${${PACKAGENAME}_PREFIX}/include"
            CACHE INTERNAL "")
        set(${PACKAGENAME}_INCLUDE_DIRS ${${PACKAGENAME}_INCLUDE_DIR})

        if(NOT _TAEAL_ARG_HEADER_ONLY)
            set(${PACKAGENAME}_LIBRARY "${${PACKAGENAME}_PREFIX}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}${_TAEAL_ARG_LIBNAME}${CMAKE_STATIC_LIBRARY_SUFFIX}"
                CACHE INTERNAL "")
            set(${PACKAGENAME}_LIBRARIES ${${PACKAGENAME}_LIBRARY})
        endif()

        set(${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS)

        if(APPLE)
            string(REPLACE ";" "$<SEMICOLON>" ${PACKAGENAME}_CMAKE_OSX_ARCHITECTURES "${CMAKE_OSX_ARCHITECTURES}")
            list(APPEND ${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS
                "-DCMAKE_OSX_ARCHITECTURES:STRING=${${PACKAGENAME}_CMAKE_OSX_ARCHITECTURES}"
                "-DCMAKE_OSX_DEPLOYMENT_TARGET:STRING=${CMAKE_OSX_DEPLOYMENT_TARGET}"
                "-DCMAKE_OSX_SYSROOT:PATH=${CMAKE_OSX_SYSROOT}")
        endif()

        if(ANDROID)
            list(APPEND ${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS
                "-DANDROID_PLATFORM=${ANDROID_PLATFORM}"
                "-DANDROID_NDK=${ANDROID_NDK}"
                "-DANDROID_ABI=${ANDROID_ABI}"
                "-DANDROID_STL=${ANDROID_STL}"
                "-DCMAKE_ANDROID_NDK=${CMAKE_ANDROID_NDK}"
                "-DCMAKE_ANDROID_ARCH_ABI=${CMAKE_ANDROID_ARCH_ABI}")
        endif()

        if(VCPKG_CHAINLOAD_TOOLCHAIN_FILE)
            list(APPEND ${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS
                "-DVCPKG_CHAINLOAD_TOOLCHAIN_FILE=${VCPKG_CHAINLOAD_TOOLCHAIN_FILE}")
        endif()

        if(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT)
            list(APPEND ${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS
                "-DCMAKE_POLICY_DEFAULT_CMP0141:STRING=NEW"
                "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT:STRING=${CMAKE_MSVC_DEBUG_INFORMATION_FORMAT}")
        endif()

        set(_TAEAL_ESCAPED_CMAKE_ARGS)
        foreach(ARG IN LISTS _TAEAL_ARG_CMAKE_ARGS)
            # ExternalProject_Add() forwards CMAKE_ARGS as a list, so preserve
            # semicolons that belong to individual -D values.
            string(REPLACE ";" "$<SEMICOLON>" _TAEAL_ESCAPED_ARG "${ARG}")
            list(APPEND _TAEAL_ESCAPED_CMAKE_ARGS "${_TAEAL_ESCAPED_ARG}")
        endforeach()

        if(APPLE AND TR_XCODE_CORE)
            # The installed archive must exist before Ninja checks its timestamp.
            set(_TAEAL_BUILD_OPTIONS
                BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> --target install
                INSTALL_COMMAND "${CMAKE_COMMAND}" -E true)
            list(APPEND ${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS
                "-DCMAKE_C_FLAGS_RELWITHDEBINFO:STRING=${CMAKE_C_FLAGS_RELWITHDEBINFO}"
                "-DCMAKE_CXX_FLAGS_RELWITHDEBINFO:STRING=${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
        endif()

        ExternalProject_Add(
            ${${PACKAGENAME}_UPSTREAM_TARGET}
            ${_TAEAL_BUILD_OPTIONS}
            PREFIX "${_TAEAL_BINARY_DIR}"
            SOURCE_DIR "${_TAEAL_SOURCE_DIR}"
            INSTALL_DIR "${${PACKAGENAME}_PREFIX}"
            CMAKE_ARGS
                -Wno-dev # We don't want to be warned over unused variables
                --no-warn-unused-cli
                "-DCMAKE_TOOLCHAIN_FILE:PATH=${CMAKE_TOOLCHAIN_FILE}"
                "-DCMAKE_USER_MAKE_RULES_OVERRIDE=${CMAKE_USER_MAKE_RULES_OVERRIDE}"
                "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
                "-DCMAKE_C_FLAGS:STRING=${CMAKE_C_FLAGS}"
                "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                "-DCMAKE_CXX_FLAGS:STRING=${CMAKE_CXX_FLAGS}"
                "-DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}"
                "-DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}"
                "-DCMAKE_AR=${CMAKE_AR}"
                "-DCMAKE_NM=${CMAKE_NM}"
                "-DCMAKE_RANLIB=${CMAKE_RANLIB}"
                "-DCMAKE_BUILD_TYPE:STRING=${CMAKE_BUILD_TYPE}"
                "-DCMAKE_INSTALL_PREFIX:PATH=<INSTALL_DIR>"
                "-DCMAKE_INSTALL_LIBDIR:STRING=lib"
                "-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=${CMAKE_INTERPROCEDURAL_OPTIMIZATION}"
                ${${PACKAGENAME}_EXT_PROJ_CMAKE_ARGS}
                ${_TAEAL_ESCAPED_CMAKE_ARGS}
            BUILD_BYPRODUCTS "${${PACKAGENAME}_LIBRARY}")

        if(APPLE AND TR_XCODE_CORE)
            # ExternalProject stamps do not track edits inside local submodules.
            # Running every build unconditionally regenerates libpsl's suffix table.
            file(GLOB_RECURSE inputs CONFIGURE_DEPENDS
                "${_TAEAL_SOURCE_DIR}/*.c" "${_TAEAL_SOURCE_DIR}/*.h"
                "${_TAEAL_SOURCE_DIR}/*.in" "${_TAEAL_SOURCE_DIR}/*.cmake"
                "${_TAEAL_SOURCE_DIR}/CMakeLists.txt")
            if(ID STREQUAL "PSL")
                list(APPEND inputs "${_TAEAL_SOURCE_DIR}/src/psl-make-dafsa"
                    "${_TAEAL_SOURCE_DIR}/list/public_suffix_list.dat")
            endif()
            ExternalProject_Add_StepDependencies(${${PACKAGENAME}_UPSTREAM_TARGET} build ${inputs})
            if(ID STREQUAL "PSL" OR ID STREQUAL "NATPMP")
                # Both projects read version files at configure time.
                if(ID STREQUAL "PSL")
                    set(version_file version.txt)
                else()
                    set(version_file VERSION)
                endif()
                ExternalProject_Add_StepDependencies(${${PACKAGENAME}_UPSTREAM_TARGET}
                    configure "${_TAEAL_SOURCE_DIR}/${version_file}")
            endif()
        endif()

        set_property(TARGET ${${PACKAGENAME}_UPSTREAM_TARGET} PROPERTY FOLDER "${TR_THIRD_PARTY_DIR_NAME}")

        # Imported target (below) requires include directories to be present at configuration time
        file(MAKE_DIRECTORY ${${PACKAGENAME}_INCLUDE_DIRS})
    endif()

    if(NOT _TAEAL_ARG_SUBPROJECT AND _TAEAL_ARG_TARGET AND NOT TARGET ${_TAEAL_ARG_TARGET})
        add_library(${_TAEAL_ARG_TARGET} INTERFACE IMPORTED)

        target_include_directories(${_TAEAL_ARG_TARGET}
            INTERFACE
                ${${PACKAGENAME}_INCLUDE_DIRS})

        if(NOT _TAEAL_ARG_HEADER_ONLY)
            target_link_libraries(${_TAEAL_ARG_TARGET}
                INTERFACE
                    ${${PACKAGENAME}_LIBRARIES})
        endif()

        if(${PACKAGENAME}_UPSTREAM_TARGET)
            add_dependencies(${_TAEAL_ARG_TARGET} ${${PACKAGENAME}_UPSTREAM_TARGET})
        endif()
    endif()

    if(_TAEAL_ARG_TARGET AND NOT TARGET ${_TAEAL_ARG_TARGET})
        message(FATAL_ERROR "Build system is misconfigured, this shouldn't happen! Can't find target '${_TAEAL_ARG_TARGET}'")
    endif()
endfunction()

function(tr_append_target_property TGT PROP VAL)
    get_target_property(OVAL ${TGT} ${PROP})
    if(OVAL)
        set(VAL "${OVAL} ${VAL}")
    endif()
    set_target_properties(${TGT} PROPERTIES ${PROP} "${VAL}")
endfunction()

# Reads the quoted string on the line of HEADER that matches LINE_REGEX,
# so that CMake uses the code's spelling of a name instead of repeating it.
# Editing HEADER reruns the configure.
# A name that cannot be read is fatal, because a guess would silently disagree with the code.
function(tr_read_header_string HEADER LINE_REGEX OVAR)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HEADER}")
    file(STRINGS "${HEADER}" MATCHED REGEX "${LINE_REGEX}")
    if(NOT MATCHED MATCHES "\"([^\"]+)\"")
        message(FATAL_ERROR "couldn't read a string matching '${LINE_REGEX}' from ${HEADER}")
    endif()
    set(${OVAR} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

# Reads the value of `#define NAME "value"` in HEADER.
function(tr_read_header_define HEADER NAME OVAR)
    tr_read_header_string("${HEADER}" "^#define +${NAME} +\"" VALUE)
    set(${OVAR} "${VALUE}" PARENT_SCOPE)
endfunction()

function(tr_target_compile_definitions_for_headers TGT)
    cmake_parse_arguments(ARG "" "" "PRIVATE;PUBLIC" ${ARGN})
    foreach(VISIBILITY IN ITEMS PRIVATE PUBLIC)
        foreach(H IN LISTS ARG_${VISIBILITY})
            tr_make_id("HAVE_${H}" H_ID)
            check_include_file(${H} ${H_ID})
            target_compile_definitions(${TGT}
                ${VISIBILITY}
                    $<$<BOOL:${${H_ID}}>:${H_ID}>)
        endforeach()
    endforeach()
endfunction()

function(tr_target_compile_definitions_for_functions TGT)
    cmake_parse_arguments(ARG "" "" "PRIVATE;PUBLIC;REQUIRED_LIBS" ${ARGN})
    set(CMAKE_REQUIRED_LIBRARIES "${ARG_REQUIRED_LIBS}")
    foreach(VISIBILITY IN ITEMS PRIVATE PUBLIC)
        foreach(F IN LISTS ARG_${VISIBILITY})
            tr_make_id("HAVE_${F}" F_ID)
            check_function_exists(${F} ${F_ID})
            target_compile_definitions(${TGT}
                ${VISIBILITY}
                    $<$<BOOL:${${F_ID}}>:${F_ID}>)
        endforeach()
    endforeach()
endfunction()

function(tr_disable_source_files_compile)
    if(ARGN)
        set_property(
            SOURCE ${ARGN}
            PROPERTY HEADER_FILE_ONLY ON)
    endif()
endfunction()

function(tr_allow_compile_if)
    tr_process_list_conditions(FILES ${ARGN})
    tr_disable_source_files_compile(${FILES_DISALLOWED})
endfunction()

# Embeds version info in a Windows program. TGT is both its target's name and its file name.
function(tr_win32_app_info TGT DESCR)
    if(NOT WIN32)
        return()
    endif()

    set(TR_FILE_DESCRIPTION "${DESCR}")
    set(TR_INTERNAL_NAME "${TGT}")
    set(TR_ORIGINAL_FILENAME "${TGT}.exe")
    if(ARGN)
        set(TR_MAIN_ICON "${ARGN}")
    endif()

    configure_file("${PROJECT_SOURCE_DIR}/cmake/app-info.rc.in" "${TGT}-app-info.rc")

    target_sources(${TGT}
        PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/${TGT}-app-info.rc")
endfunction()

function(tr_select_library LIBNAMES FUNCNAME DIRS OVAR)
    set(LIBNAME)
    foreach(X ${LIBNAMES})
        set(VAR_NAME "HAVE_${FUNCNAME}_IN_LIB${X}")
        string(TOUPPER "${VAR_NAME}" VAR_NAME)
        check_library_exists("${X}" "${FUNCNAME}" "${DIRS}" ${VAR_NAME})
        if(${VAR_NAME})
            set(LIBNAME "${X}")
            break()
        endif()
    endforeach()
    set(${OVAR} "${LIBNAME}" PARENT_SCOPE)
endfunction()

function(tr_fixup_bundle_item BUNDLE_DIR BUNDLE_ITEMS DEP_DIRS)
    while(BUNDLE_ITEMS)
        list(GET BUNDLE_ITEMS 0 ITEM)
        list(REMOVE_AT BUNDLE_ITEMS 0)

        set(ITEM_FULL_BUNDLE_PATH "${BUNDLE_DIR}/${ITEM}")
        get_filename_component(ITEM_FULL_BUNDLE_DIR "${ITEM_FULL_BUNDLE_PATH}" PATH)

        unset(ITEM_DEPS)
        get_prerequisites("${ITEM_FULL_BUNDLE_PATH}" ITEM_DEPS 1 0 "${ITEM_FULL_BUNDLE_PATH}" "${DEP_DIRS}")

        foreach(DEP IN LISTS ITEM_DEPS)
            gp_resolve_item("${ITEM_FULL_BUNDLE_PATH}" "${DEP}" "${ITEM_FULL_BUNDLE_DIR}" "${DEP_DIRS}" DEP_FULL_PATH)

            if(DEP_FULL_PATH MATCHES "[.]dylib$")
                get_filename_component(DEP_NAME "${DEP_FULL_PATH}" NAME)
                file(COPY "${DEP_FULL_PATH}" DESTINATION "${BUNDLE_DIR}/Contents/MacOS/")
                set(DEP_BUNDLE_PATH "Contents/MacOS/${DEP_NAME}")
            elseif(DEP_FULL_PATH MATCHES "^(.+)/(([^/]+[.]framework)/.+)$")
                set(DEP_NAME "${CMAKE_MATCH_2}")
                file(
                    COPY "${CMAKE_MATCH_1}/${CMAKE_MATCH_3}"
                    DESTINATION "${BUNDLE_DIR}/Contents/Frameworks/"
                    PATTERN "Headers" EXCLUDE)
                set(DEP_BUNDLE_PATH "Contents/Frameworks/${DEP_NAME}")
            else()
                message(FATAL_ERROR "Don't know how to fixup '${DEP_FULL_PATH}'")
            endif()

            execute_process(COMMAND install_name_tool -change "${DEP}" "@rpath/${DEP_NAME}" "${ITEM_FULL_BUNDLE_PATH}")

            set(DEP_FULL_BUNDLE_PATH "${BUNDLE_DIR}/${DEP_BUNDLE_PATH}")
            execute_process(COMMAND chmod u+w "${DEP_FULL_BUNDLE_PATH}")
            execute_process(COMMAND install_name_tool -id "@rpath/${DEP_NAME}" "${DEP_FULL_BUNDLE_PATH}")

            list(REMOVE_ITEM BUNDLE_ITEMS "${DEP_BUNDLE_PATH}")
            list(APPEND BUNDLE_ITEMS "${DEP_BUNDLE_PATH}")
        endforeach()
    endwhile()
endfunction()

function(tr_glib_compile_resources TGT NAME INPUT_DIR INPUT_FILE OUTPUT_FILE_BASE)
    if(NOT GLIB_COMPILE_RESOURCES_EXECUTABLE)
        execute_process(
            COMMAND ${PKG_CONFIG_EXECUTABLE} gio-2.0 --variable glib_compile_resources
            OUTPUT_VARIABLE GLIB_COMPILE_RESOURCES_EXECUTABLE
            OUTPUT_STRIP_TRAILING_WHITESPACE)

        if(NOT GLIB_COMPILE_RESOURCES_EXECUTABLE)
            message(SEND_ERROR "Unable to find glib-compile-resources executable")
        endif()

        set(GLIB_COMPILE_RESOURCES_EXECUTABLE "${GLIB_COMPILE_RESOURCES_EXECUTABLE}"
            CACHE STRING "glib-compile-resources executable")
    endif()

    set_property(
        DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${INPUT_DIR}/${INPUT_FILE}")

    file(STRINGS "${INPUT_DIR}/${INPUT_FILE}" INPUT_LINES)
    set(OUTPUT_DEPENDS)
    foreach(INPUT_LINE IN LISTS INPUT_LINES)
        if(INPUT_LINE MATCHES ">([^<]+)</file>")
            list(APPEND OUTPUT_DEPENDS "${INPUT_DIR}/${CMAKE_MATCH_1}")
        endif()
    endforeach()

    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.c"
        COMMAND
            "${GLIB_COMPILE_RESOURCES_EXECUTABLE}"
            "--target=${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.c"
            "--sourcedir=${INPUT_DIR}"
            --generate-source
            --c-name "${NAME}"
            "${INPUT_DIR}/${INPUT_FILE}"
        DEPENDS
            "${INPUT_DIR}/${INPUT_FILE}"
            ${OUTPUT_DEPENDS}
        WORKING_DIRECTORY "${INPUT_DIR}")

    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.h"
        COMMAND
            "${GLIB_COMPILE_RESOURCES_EXECUTABLE}"
            "--target=${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.h"
            "--sourcedir=${INPUT_DIR}"
            --generate-header
            --c-name "${NAME}"
            "${INPUT_DIR}/${INPUT_FILE}"
        DEPENDS
            "${INPUT_DIR}/${INPUT_FILE}"
            ${OUTPUT_DEPENDS}
        WORKING_DIRECTORY "${INPUT_DIR}")

    target_sources(${TGT}
        PRIVATE
            "${INPUT_DIR}/${INPUT_FILE}"
            "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.c"
            "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.h")

    source_group("Generated Files"
        FILES
            "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.c"
            "${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.h")
endfunction()

function(tr_target_glib_resources TGT)
    foreach(ARG IN LISTS ARGN)
        get_filename_component(ARG_PATH "${ARG}" ABSOLUTE)
        string(SHA1 ARG_HASH "${ARG_PATH}")
        string(SUBSTRING "${ARG_HASH}" 0 10 ARG_HASH)

        get_filename_component(ARG_NAME_WE "${ARG}" NAME_WE)
        string(MAKE_C_IDENTIFIER "${ARG_NAME_WE}" ARG_ID)

        get_filename_component(ARG_DIR "${ARG_PATH}" DIRECTORY)
        get_filename_component(ARG_NAME "${ARG}" NAME)

        tr_glib_compile_resources(${TGT}
            "${ARG_ID}_${ARG_HASH}"
            "${ARG_DIR}"
            "${ARG_NAME}"
            "${ARG_ID}-${ARG_HASH}")
    endforeach()
endfunction()

function(tr_gettext_msgfmt TGT OUTPUT_FILE INPUT_FILE)
    get_filename_component(OUTPUT_FILE_EXT "${OUTPUT_FILE}" LAST_EXT)
    if(OUTPUT_FILE_EXT STREQUAL ".desktop")
        set(MODE_ARG "--desktop")
    elseif(OUTPUT_FILE_EXT STREQUAL ".xml")
        set(MODE_ARG "--xml")
    else()
        message(FATAL_ERROR "Unsupported output file extension: '${OUTPUT_FILE_EXT}'")
    endif()

    add_custom_command(
        OUTPUT ${OUTPUT_FILE}
        COMMAND ${GETTEXT_MSGFMT_EXECUTABLE} ${MODE_ARG} -d ${PROJECT_SOURCE_DIR}/po --template ${INPUT_FILE} -o ${OUTPUT_FILE}
        DEPENDS ${INPUT_FILE}
        VERBATIM)

    target_sources(${TGT}
        PRIVATE
            "${INPUT_FILE}"
            "${OUTPUT_FILE}")

    source_group("Generated Files"
        FILES
            "${OUTPUT_FILE}")
endfunction()

macro(tr_qt_add_translation OUTPUT_FILES_VAR)
    if(Qt_VERSION_MAJOR EQUAL 6)
        qt6_add_translation(${OUTPUT_FILES_VAR} ${ARGN} OPTIONS -silent)
    else()
        qt5_add_translation(${OUTPUT_FILES_VAR} ${ARGN} OPTIONS -silent)
    endif()

    source_group("Generated Files"
        FILES ${${OUTPUT_FILES_VAR}})
endmacro()

function(tr_wrap_idl TGT INPUT_FILE OUTPUT_FILE_BASE)
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb
        COMMAND ${MIDL_EXECUTABLE} /tlb ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb ${INPUT_FILE}
        DEPENDS ${INPUT_FILE}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    configure_file("${PROJECT_SOURCE_DIR}/cmake/typelib.rc.in" ${OUTPUT_FILE_BASE}.tlb.rc)

    target_sources(${TGT}
        PRIVATE
            ${INPUT_FILE}
            ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb
            ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb.rc)

    source_group("Generated Files"
        FILES
            ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb
            ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb.rc)

    tr_disable_source_files_compile(
        ${INPUT_FILE}
        ${CMAKE_CURRENT_BINARY_DIR}/${OUTPUT_FILE_BASE}.tlb)
endfunction()

function(tr_target_idl_files TGT)
    foreach(ARG IN LISTS ARGN)
        get_filename_component(ARG_PATH "${ARG}" ABSOLUTE)
        string(SHA1 ARG_HASH "${ARG_PATH}")
        string(SUBSTRING "${ARG_HASH}" 0 10 ARG_HASH)

        get_filename_component(ARG_NAME_WE "${ARG}" NAME_WE)
        string(MAKE_C_IDENTIFIER "${ARG_NAME_WE}" ARG_ID)

        tr_wrap_idl(${TGT}
            "${ARG}"
            "${ARG_ID}-${ARG_HASH}")
    endforeach()
endfunction()

