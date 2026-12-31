cmake_minimum_required(VERSION 3.20 FATAL_ERROR)

cmake_policy(SET CMP0090 NEW)
cmake_policy(SET CMP0092 NEW)
if(POLICY CMP0114)
    cmake_policy(SET CMP0114 NEW)
endif()

# Value should follow latest stable Xcode's RECOMMENDED_MACOSX_DEPLOYMENT_TARGET
# As of Xcode 27.0 RECOMMENDED_MACOSX_DEPLOYMENT_TARGET value is set to 12.0
# Also consult Qt docs for supported macOS versions: https://doc.qt.io/qt-6/macos.html#supported-versions
set(MACOS_SUPPORT_MINIMUM 12.0)

# The value of this variable should be set prior to the first project() command invocation.
# See: https://cmake.org/cmake/help/latest/variable/CMAKE_OSX_DEPLOYMENT_TARGET.html
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET ${MACOS_SUPPORT_MINIMUM}
        CACHE STRING "Minimum macOS version to target for deployment"
        FORCE)
endif()

if(VCPKG_TARGET_ANDROID)
    include(cmake/VcpkgAndroid.cmake)
endif()

project(transmission)

set(TR_THIRD_PARTY_DIR_NAME third-party)
set(TR_THIRD_PARTY_SOURCE_DIR ${PROJECT_SOURCE_DIR}/${TR_THIRD_PARTY_DIR_NAME})
set(TR_THIRD_PARTY_BINARY_DIR ${PROJECT_BINARY_DIR}/${TR_THIRD_PARTY_DIR_NAME})

list(APPEND CMAKE_MODULE_PATH
    "${PROJECT_SOURCE_DIR}/cmake"
    "${TR_THIRD_PARTY_SOURCE_DIR}/rpavlik-cmake-modules")

set(CMAKE_MACOSX_RPATH ON)

include(CMakeDependentOption)
include(CheckIncludeFile)
include(CheckIncludeFiles)
include(CheckFunctionExists)
include(CheckLibraryExists)
include(ExternalProject)
include(GNUInstallDirs)
include(TrMacros)

set(CURL_MINIMUM_MAJOR 7)
set(CURL_MINIMUM_MINOR 71)
set(CURL_MINIMUM_PATCH 0)
set(CURL_MINIMUM ${CURL_MINIMUM_MAJOR}.${CURL_MINIMUM_MINOR}.${CURL_MINIMUM_PATCH})
math(EXPR CURL_MINIMUM_VERSION_NUM "(${CURL_MINIMUM_MAJOR} << 16) | (${CURL_MINIMUM_MINOR} << 8) | ${CURL_MINIMUM_PATCH}"
    OUTPUT_FORMAT HEXADECIMAL)

# Vendored copy is pinned to the latest stable; accept an older system
# libarchive so distros that package 3.4+ (Debian/Ubuntu/Fedora/Alpine ship
# 3.6/3.7) can be used instead of building our bundled copy. We only need its
# stable read-side tar/zip/gzip API.
set(ARCHIVE_MINIMUM 3.4)
set(ZLIB_MINIMUM 1.2.1)
set(WOLFSSL_MINIMUM 3.4)
set(EVENT2_MINIMUM 2.1.0)
# fast_float's version file is configured with `COMPATIBILITY SameMajorVersion`
# The version range currently distributed varies greatly (e.g. Debian Trixie -> 8.0.0, Ubuntu 24.04 -> 3.9.0)
# set(FAST_FLOAT_MINIMUM 3...8)
# {fmt} < 11.1.0 fails to compile as C++20 with Clang 21 and 22
set(FMT_MINIMUM 11.1.0)
set(GIOMM_MINIMUM 2.26.0)
set(GLIBMM_MINIMUM 2.60.0)
set(GTKMM3_MINIMUM 3.24.0)
set(GTKMM4_MINIMUM 4.11.1)
set(OPENSSL_MINIMUM 1.1.0)
set(MBEDTLS_MINIMUM 2.7)
set(MINIUPNPC_MINIMUM 2.2.1)
set(PSL_MINIMUM 0.21.0)
set(QT_MINIMUM 5.15)
set(SIGSLOT_MINIMUM 1.2.3)
set(SMALL_MINIMUM 0.2.2)
set(YYJSON_MINIMUM 0.10.0)
# simdutf's version file is configured with `COMPATIBILITY SameMinorVersion`
# and does not support version range.
# set(SIMDUTF_MINIMUM 5.2.0)

option(ENABLE_DAEMON "Build daemon" ON)
tr_auto_option(ENABLE_GTK "Build GTK client" AUTO)
tr_auto_option(ENABLE_QT "Build Qt client" AUTO)
tr_auto_option(ENABLE_MAC "Build Mac client" AUTO)
option(REBUILD_WEB "Rebuild the web client's generated assets. Requires esbuild." OFF)
option(INSTALL_WEB "Install the web client's generated assets." ON)
option(ENABLE_UTILS "Build utils (create, edit, show)" ON)
option(ENABLE_CLI "Build command-line client" OFF)
option(ENABLE_TESTS "Build unit tests" ON)
option(ENABLE_BLOCK_PROFILING "Collect code-block wall times (TR_PROFILE_OUTPUT selects CSV output)" OFF)
option(ENABLE_UTP "Build µTP support" ON)
option(ENABLE_WERROR "Treat warnings as errors" OFF)
option(ENABLE_NLS "Enable native language support" ON)
tr_auto_option(ENABLE_IPO "Enable interprocedural optimization" AUTO)
option(INSTALL_DOC "Build/install documentation" ON)
cmake_dependent_option(INSTALL_TRANSMISSION_SYMLINKS
    "Also install symlinks from Transmission's program names, e.g. transmission-daemon. Conflicts with Transmission's own packages."
    OFF "NOT WIN32" OFF)
tr_auto_option(USE_SYSTEM_DEFAULT "Default value for USE_SYSTEM_* options" AUTO)
tr_auto_option(RUN_CLANG_TIDY "Run clang-tidy on the code" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_ARCHIVE "Use system libarchive library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_EVENT2 "Use system event2 library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_DHT "Use system dht library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_FAST_FLOAT "Use system fast_float library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_FMT "Use system fmt library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_MINIUPNPC "Use system miniupnpc library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_NATPMP "Use system natpmp library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_SIGSLOT "Use system sigslot library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_SIMDUTF "Use system simdutf library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_SMALL "Use system small library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_YYJSON "Use system yyjson library" ${USE_SYSTEM_DEFAULT})
tr_auto_option(USE_SYSTEM_PSL "Use system psl library" ${USE_SYSTEM_DEFAULT})
tr_list_option(USE_GTK_VERSION "Use specific GTK version" AUTO 3 4)
tr_list_option(USE_QT_VERSION "Use specific Qt version" AUTO 5 6)
tr_list_option(WITH_CRYPTO "Use specified crypto library" AUTO ccrypto mbedtls openssl wolfssl)
tr_auto_option(WITH_INOTIFY "Enable inotify support (on systems that support it)" AUTO)
tr_auto_option(WITH_KQUEUE "Enable kqueue support (on systems that support it)" AUTO)
tr_auto_option(WITH_APPINDICATOR "Use appindicator for system tray icon in GTK client (GTK+ 3 only)" AUTO)
tr_auto_option(WITH_SYSTEMD "Add support for systemd startup notification (on systems that support it)" AUTO)

mark_as_advanced(USE_SYSTEM_DEFAULT)

set(TR_NAME ${PROJECT_NAME})

# The app's names, read from libtransmission/macros.h.
# The code looks up installed data under TR_PROJ_APPNAME, e.g. <datadir>/retransmission/public_html.
foreach(NAME IN ITEMS TR_PROJ_APPNAME TR_PROJ_APPNAME_TITLECASE TR_PROJ_DOMAIN_TLD TR_PROJ_DOMAIN_SLD TR_PROJ_PEER_ID_CODE)
    tr_read_header_define(${PROJECT_SOURCE_DIR}/libtransmission/macros.h ${NAME} ${NAME})
endforeach()

# The reverse-DNS app ID, built as macros.h builds TR_PROJ_APPNAME_RDNS.
# The macOS bundle ID and the GTK app ID both use it.
set(TR_PROJ_APPNAME_RDNS ${TR_PROJ_DOMAIN_TLD}.${TR_PROJ_DOMAIN_SLD}.${TR_PROJ_APPNAME})

# The app's installed data, such as the web client and the Qt client's translations.
set(TR_DATA_INSTALL_DIR ${CMAKE_INSTALL_DATADIR}/${TR_PROJ_APPNAME})
set(TR_DATA_INSTALL_FULL_DIR ${CMAKE_INSTALL_FULL_DATADIR}/${TR_PROJ_APPNAME})

# The app's installed docs, unless the user chose a dir.
# GNUInstallDirs names its default after the CMake project instead of the app,
# and leaves the cache entry empty while that default applies.
if("$CACHE{CMAKE_INSTALL_DOCDIR}" STREQUAL "")
    set(CMAKE_INSTALL_DOCDIR ${CMAKE_INSTALL_DATAROOTDIR}/doc/${TR_PROJ_APPNAME})
    set(CMAKE_INSTALL_FULL_DOCDIR ${CMAKE_INSTALL_FULL_DATAROOTDIR}/doc/${TR_PROJ_APPNAME})
endif()
set_property(CACHE CMAKE_INSTALL_DOCDIR PROPERTY HELPSTRING "Documentation root (DATAROOTDIR/doc/${TR_PROJ_APPNAME})")

# The gettext domain, which names each language's installed catalog.
set(TR_GETTEXT_DOMAIN ${TR_PROJ_APPNAME})

# major.minor.patch[-[beta.N.]dev]+commit_hash
# dev builds come between releases, e.g. autobuilds from CI

# these should be the only five lines you need to change
set(TR_VERSION_MAJOR "4")
set(TR_VERSION_MINOR "2")
set(TR_VERSION_PATCH "0")
set(TR_VERSION_BETA_NUMBER "") # empty string for not beta
set(TR_VERSION_DEV TRUE)

# derived from above: release type
if(NOT TR_VERSION_DEV AND "${TR_VERSION_BETA_NUMBER}" STREQUAL "")
    set(TR_STABLE_RELEASE 1)
endif()

# derived from above: CFBundleVersion
# note: CFBundleVersion only honors 3 numbers, so third number has to hold both patch and beta info.
# 5.0.1-dev     -> 14719.0.100
# 5.0.1-beta.1  -> 14719.0.101
# 5.0.1         -> 14719.0.199
math(EXPR CFBUNDLE_1 "${TR_VERSION_MAJOR} + 14714")
math(EXPR CFBUNDLE_2 "${TR_VERSION_MINOR}")
math(EXPR CFBUNDLE_3 "${TR_VERSION_PATCH} * 100 + 0${TR_STABLE_RELEASE} * 99 + 0${TR_VERSION_BETA_NUMBER}")
set(CFBUNDLE_VERSION "${CFBUNDLE_1}.${CFBUNDLE_2}.${CFBUNDLE_3}")
unset(CFBUNDLE_1)
unset(CFBUNDLE_2)
unset(CFBUNDLE_3)

# derived from above: semver version string. https://semver.org/
# '4.0.0-beta.1'
# '4.0.0-beta.1.dev' (a dev release between beta 1 and 2)
# '4.0.0-beta.2'
# '4.0.0'
set(TR_SEMVER "${TR_VERSION_MAJOR}.${TR_VERSION_MINOR}.${TR_VERSION_PATCH}")
if(TR_VERSION_DEV OR NOT "${TR_VERSION_BETA_NUMBER}" STREQUAL "")
    string(APPEND TR_SEMVER "-")
    if(NOT "${TR_VERSION_BETA_NUMBER}" STREQUAL "")
        string(APPEND TR_SEMVER "beta.${TR_VERSION_BETA_NUMBER}")
    endif()
    if(TR_VERSION_DEV AND NOT "${TR_VERSION_BETA_NUMBER}" STREQUAL "")
        string(APPEND TR_SEMVER ".")
    endif()
    if(TR_VERSION_DEV)
        string(APPEND TR_SEMVER "dev")
    endif()
endif()

# client name and version in the session's HTTP User-Agent and BEP 10 handshake
if(NOT DEFINED TR_USER_AGENT_NAME)
    set(TR_USER_AGENT_NAME "${TR_PROJ_APPNAME_TITLECASE}")
endif()
if(NOT DEFINED TR_USER_AGENT_VERSION)
    set(TR_USER_AGENT_VERSION "${TR_SEMVER}")
endif()

# derived from above: peer-id prefix. https://www.bittorrent.org/beps/bep_0020.html
# chars 4, 5, 6 are major, minor, patch in https://en.wikipedia.org/wiki/Base62
# char 7 is '0' for a stable release, 'B' for a beta release, or 'Z' for a dev build
# '-RE400B-' (4.0.0 Beta)
# '-RE400Z-' (4.0.0 Dev)
# '-RE4000-' (4.0.0)
if(NOT DEFINED TR_PEER_ID_PREFIX)
    set(TR_PEER_ID_PREFIX "-${TR_PROJ_PEER_ID_CODE}")
    set(BASE62 "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz")
    string(SUBSTRING "${BASE62}" "${TR_VERSION_MAJOR}" 1 TMPSTR)
    string(APPEND TR_PEER_ID_PREFIX "${TMPSTR}")
    string(SUBSTRING "${BASE62}" "${TR_VERSION_MINOR}" 1 TMPSTR)
    string(APPEND TR_PEER_ID_PREFIX "${TMPSTR}")
    string(SUBSTRING "${BASE62}" "${TR_VERSION_PATCH}" 1 TMPSTR)
    string(APPEND TR_PEER_ID_PREFIX "${TMPSTR}")
    if(TR_VERSION_DEV)
        string(APPEND TR_PEER_ID_PREFIX "Z")
    elseif(NOT "${TR_VERSION_BETA_NUMBER}" STREQUAL "")
        string(APPEND TR_PEER_ID_PREFIX "B")
    else()
        string(APPEND TR_PEER_ID_PREFIX "0")
    endif()
    string(APPEND TR_PEER_ID_PREFIX "-")
endif()

if(APPLE AND TR_XCODE_CORE)
    if(CMAKE_VERSION VERSION_LESS 3.30)
        message(FATAL_ERROR "The native Xcode build needs CMake 3.30 or later for transitive link properties.")
    endif()
    set(TR_VCS_REVISION_FILE "${PROJECT_BINARY_DIR}/REVISION")
else()
    set(TR_VCS_REVISION_FILE "${PROJECT_SOURCE_DIR}/REVISION")
endif()

## Compiler standard version

if(NOT CMAKE_C_STANDARD)
    set(CMAKE_C_STANDARD 11)
    set(CMAKE_C_STANDARD_REQUIRED ON)
endif()
if(NOT CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 23)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

if(EXISTS ${PROJECT_SOURCE_DIR}/.git)
    find_package(Git)
endif()

if(NOT "$ENV{JENKINS_URL}" STREQUAL "" AND NOT "$ENV{GIT_COMMIT}" STREQUAL "")
    set(TR_VCS_REVISION "$ENV{GIT_COMMIT}")
elseif(NOT "$ENV{TEAMCITY_PROJECT_NAME}" STREQUAL "" AND NOT "$ENV{BUILD_VCS_NUMBER}" STREQUAL "")
    set(TR_VCS_REVISION "$ENV{BUILD_VCS_NUMBER}")
elseif(GIT_FOUND)
    include(GetGitRevisionDescription)
    get_git_head_revision(TR_REFSPEC TR_VCS_REVISION)
    unset(TR_REFSPEC)
endif()

if(APPLE AND TR_XCODE_CORE AND "${TR_VCS_REVISION}" STREQUAL "" AND EXISTS "${PROJECT_SOURCE_DIR}/REVISION")
    file(READ "${PROJECT_SOURCE_DIR}/REVISION" TR_VCS_REVISION)
elseif("${TR_VCS_REVISION}" STREQUAL "" AND EXISTS "${TR_VCS_REVISION_FILE}")
    file(READ "${TR_VCS_REVISION_FILE}" TR_VCS_REVISION)
endif()

string(STRIP "${TR_VCS_REVISION}" TR_VCS_REVISION)

if(NOT "${TR_VCS_REVISION}" STREQUAL "")
    file(WRITE "${TR_VCS_REVISION_FILE}" "${TR_VCS_REVISION}\n")
else()
    set(TR_VCS_REVISION 0)
    file(REMOVE "${TR_VCS_REVISION_FILE}")
endif()

string(SUBSTRING "${TR_VCS_REVISION}" 0 10 TR_VCS_REVISION)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

if(WIN32)
    foreach(L C CXX)
        set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} -DWIN32")
        # Target version (Vista and up)
        set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} -DWINVER=0x0600 -D_WIN32_WINNT=0x0600")
        # Use Unicode API (although we always use W or A names explicitly)
        set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} -DUNICODE -D_UNICODE")
        # Ignore various deprecation and security warnings (at least for now)
        set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} -D_CRT_SECURE_NO_DEPRECATE -D_CRT_NONSTDC_NO_DEPRECATE -D_SCL_SECURE_NO_WARNINGS -D_WINSOCK_DEPRECATED_NO_WARNINGS")
        if(MSVC)
            # Set source file encoding and execution charset to UTF-8
            set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} /utf-8")
            # Reduce noise (at least for now)
            set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} /wd4244 /wd4267")
            # Correctly set __cplusplus macro value
            set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} /Zc:__cplusplus")
            # Make caching-friendly (store debug info inside object files)
            foreach(T IN ITEMS ${CMAKE_CONFIGURATION_TYPES} ${CMAKE_BUILD_TYPE})
                string(TOUPPER "${T}" T)
                string(REGEX REPLACE "[-/]Z[iI]" "-Z7" CMAKE_${L}_FLAGS_${T} "${CMAKE_${L}_FLAGS_${T}}")
            endforeach()
        endif()

        if(MINGW)
            set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} -D__USE_MINGW_ANSI_STDIO=1")
        endif()
    endforeach()
endif()

if(ENABLE_IPO)
    tr_get_required_flag(ENABLE_IPO IPO_IS_REQUIRED)

    include(CheckIPOSupported)
    if(IPO_IS_REQUIRED)
        check_ipo_supported() # Will fail with fatal error if IPO is not supported
    else()
        check_ipo_supported(
            RESULT IPO_SUPPORTED
            OUTPUT IPO_OUTPUT)
    endif()

    tr_fixup_auto_option(ENABLE_IPO IPO_SUPPORTED IPO_IS_REQUIRED)
endif()

set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ${ENABLE_IPO})
if(ENABLE_IPO)
    message(STATUS "IPO supported and enabled")
elseif(DEFINED IPO_OUTPUT)
    message(STATUS "IPO disabled (${IPO_OUTPUT})")
else()
    message(STATUS "IPO disabled")
endif()

set(CMAKE_FOLDER "${TR_THIRD_PARTY_DIR_NAME}")

set(SOURCE_ICONS_DIR "${PROJECT_SOURCE_DIR}/icons")

find_package(Threads)
find_package(PkgConfig QUIET)

find_package(CURL ${CURL_MINIMUM} REQUIRED)
find_package(ZLIB ${ZLIB_MINIMUM} REQUIRED)

set(CRYPTO_PKG "")
if(WITH_CRYPTO STREQUAL "AUTO" OR WITH_CRYPTO STREQUAL "ccrypto")
    tr_get_required_flag(WITH_CRYPTO CCRYPTO_IS_REQUIRED)
    find_path(CCRYPTO_INCLUDE_DIR
        NAMES CommonCrypto/CommonCrypto.h
        ${CCRYPTO_IS_REQUIRED})
    mark_as_advanced(CCRYPTO_INCLUDE_DIR)
    tr_fixup_list_option(WITH_CRYPTO "ccrypto" CCRYPTO_INCLUDE_DIR "AUTO" CCRYPTO_IS_REQUIRED)
    if(WITH_CRYPTO STREQUAL "ccrypto")
        set(CRYPTO_PKG "ccrypto")
        set(CRYPTO_INCLUDE_DIRS)
        set(CRYPTO_LIBRARIES)
    endif()
endif()
if(WITH_CRYPTO STREQUAL "AUTO" OR WITH_CRYPTO STREQUAL "openssl")
    tr_get_required_flag(WITH_CRYPTO OPENSSL_IS_REQUIRED)
    find_package(OpenSSL ${OPENSSL_MINIMUM} ${OPENSSL_IS_REQUIRED})
    tr_fixup_list_option(WITH_CRYPTO "openssl" OPENSSL_FOUND "AUTO" OPENSSL_IS_REQUIRED)
    if(WITH_CRYPTO STREQUAL "openssl")
        set(CRYPTO_PKG "openssl")
        set(CRYPTO_INCLUDE_DIRS ${OPENSSL_INCLUDE_DIR})
        set(CRYPTO_LIBRARIES ${OPENSSL_LIBRARIES})
    endif()
endif()
if(WITH_CRYPTO STREQUAL "AUTO" OR WITH_CRYPTO STREQUAL "wolfssl")
    tr_get_required_flag(WITH_CRYPTO WOLFSSL_IS_REQUIRED)
    find_package(WolfSSL ${WOLFSSL_MINIMUM} ${WOLFSSL_IS_REQUIRED})
    tr_fixup_list_option(WITH_CRYPTO "wolfssl" WOLFSSL_FOUND "AUTO" WOLFSSL_IS_REQUIRED)
    if(WITH_CRYPTO STREQUAL "wolfssl")
        set(CRYPTO_PKG "wolfssl")
        set(CRYPTO_INCLUDE_DIRS ${WOLFSSL_INCLUDE_DIRS})
        set(CRYPTO_LIBRARIES ${WOLFSSL_LIBRARIES})
    endif()
endif()
if(WITH_CRYPTO STREQUAL "AUTO" OR WITH_CRYPTO STREQUAL "mbedtls")
    tr_get_required_flag(WITH_CRYPTO MBEDTLS_IS_REQUIRED)
    find_package(MbedTLS ${MBEDTLS_MINIMUM} ${MBEDTLS_IS_REQUIRED})
    tr_fixup_list_option(WITH_CRYPTO "mbedtls" MBEDTLS_FOUND "AUTO" MBEDTLS_IS_REQUIRED)
    if(WITH_CRYPTO STREQUAL "mbedtls")
        set(CRYPTO_PKG "mbedtls")
        set(CRYPTO_LIBRARIES MbedTLS::mbedtls MbedTLS::mbedcrypto)
    endif()
endif()

# We should have found the library by now
if(CRYPTO_PKG STREQUAL "")
    if(WITH_CRYPTO STREQUAL "AUTO")
        message(FATAL_ERROR "Unable to find any supported crypto library.")
    else()
        message(FATAL_ERROR "Requested crypto library '${WITH_CRYPTO}' is not supported.")
    endif()
else()
    add_library(transmission::crypto_impl INTERFACE IMPORTED)

    target_include_directories(transmission::crypto_impl
        INTERFACE
            ${CRYPTO_INCLUDE_DIRS})

    target_link_libraries(transmission::crypto_impl
        INTERFACE
            ${CRYPTO_LIBRARIES})
endif()

if(ENABLE_GTK)
    tr_get_required_flag(ENABLE_GTK GTK_IS_REQUIRED)

    if(USE_GTK_VERSION STREQUAL "AUTO" OR USE_GTK_VERSION EQUAL 4)
        pkg_check_modules(GTK4
            gtkmm-4.0>=${GTKMM4_MINIMUM}
            glibmm-2.68>=${GLIBMM_MINIMUM}
            giomm-2.68>=${GIOMM_MINIMUM})
        set(GTK_VERSION 4)
        set(GTK_FOUND ${GTK4_FOUND})
        set(GTKMM_MINIMUM ${GTKMM4_MINIMUM})
    endif()

    if(NOT GTK_FOUND AND (USE_GTK_VERSION STREQUAL "AUTO" OR USE_GTK_VERSION EQUAL 3))
        pkg_check_modules(GTK3
            gtkmm-3.0>=${GTKMM3_MINIMUM}
            glibmm-2.4>=${GLIBMM_MINIMUM}
            giomm-2.4>=${GIOMM_MINIMUM})
        set(GTK_VERSION 3)
        set(GTK_FOUND ${GTK3_FOUND})
        set(GTKMM_MINIMUM ${GTKMM3_MINIMUM})
    endif()

    if(GTK_IS_REQUIRED AND NOT GTK_FOUND)
        message(FATAL_ERROR "GTK is required but wasn't found")
    endif()

    tr_fixup_auto_option(ENABLE_GTK GTK_FOUND GTK_IS_REQUIRED)

    if(ENABLE_GTK AND WITH_APPINDICATOR AND GTK_VERSION EQUAL 3)
        tr_get_required_flag(WITH_APPINDICATOR APPINDICATOR_IS_REQUIRED)
        find_package(APPINDICATOR ${APPINDICATOR_IS_REQUIRED})
        tr_fixup_auto_option(WITH_APPINDICATOR APPINDICATOR_FOUND APPINDICATOR_IS_REQUIRED)
    else()
        set(WITH_APPINDICATOR OFF)
    endif()
else()
    set(WITH_APPINDICATOR OFF)
endif()

if(GTK_FOUND)
    add_library(transmission::gtk_impl INTERFACE IMPORTED)

    target_compile_options(transmission::gtk_impl
        INTERFACE
            ${GTK${GTK_VERSION}_CFLAGS_OTHER})

    target_include_directories(transmission::gtk_impl
        INTERFACE
            ${GTK${GTK_VERSION}_INCLUDE_DIRS})

    target_link_directories(transmission::gtk_impl
        INTERFACE
            ${GTK${GTK_VERSION}_LIBRARY_DIRS})

    target_link_libraries(transmission::gtk_impl
        INTERFACE
            ${GTK${GTK_VERSION}_LIBRARIES})

    if(GTKMM_MINIMUM MATCHES "^([0-9]+)\.([0-9]+)\.")
        # GDK_VERSION_x_y is only defined for stable versions, i.e. even minor version numbers
        math(EXPR GTKMM_MINIMUM_MINOR_STABLE "(${CMAKE_MATCH_2} + 1) / 2 * 2")
        target_compile_definitions(transmission::gtk_impl
            INTERFACE
                GDK_VERSION_MIN_REQUIRED=GDK_VERSION_${CMAKE_MATCH_1}_${GTKMM_MINIMUM_MINOR_STABLE})
    endif()
endif()

if(ENABLE_QT)
    tr_get_required_flag(ENABLE_QT QT_IS_REQUIRED)

    if(POLICY CMP0020)
        cmake_policy(SET CMP0020 NEW)
    endif()

    set(QT_TARGETS)
    set(ENABLE_QT_COM_INTEROP OFF)
    set(ENABLE_QT_DBUS_INTEROP OFF)

    set(QT_REQUIRED_MODULES
        Core
        Gui
        Widgets
        Network
        Svg
        LinguistTools)
    if(ENABLE_TESTS)
        list(APPEND QT_REQUIRED_MODULES Test)
    endif()
    set(QT_OPTIONAL_MODULES
        DBus
        AxContainer
        AxServer)
    set(MISSING_QT_MODULE)

    set(Qt_NAMES Qt6 Qt5)
    if(NOT USE_QT_VERSION STREQUAL "AUTO")
        set(Qt_NAMES Qt${USE_QT_VERSION})
    endif()

    find_package(Qt NAMES ${Qt_NAMES} ${QT_MINIMUM} QUIET)
    if(Qt_FOUND)
        if(WIN32 AND Qt_VERSION_MAJOR EQUAL 5)
            list(APPEND QT_REQUIRED_MODULES WinExtras)
        endif()

        foreach(M ${QT_REQUIRED_MODULES})
            find_package(Qt${Qt_VERSION_MAJOR}${M} ${QT_MINIMUM} QUIET)
            if(Qt${Qt_VERSION_MAJOR}${M}_FOUND)
                if(NOT M STREQUAL "LinguistTools" AND NOT M STREQUAL "Test")
                    list(APPEND QT_TARGETS Qt${Qt_VERSION_MAJOR}::${M})
                endif()
            else()
                set(QT_TARGETS)
                set(MISSING_QT_MODULE "${M}")
                break()
            endif()
        endforeach()
    endif()

    if(QT_TARGETS)
        foreach(M ${QT_OPTIONAL_MODULES})
            find_package(Qt${Qt_VERSION_MAJOR}${M} ${QT_MINIMUM} QUIET)
            if(Qt${Qt_VERSION_MAJOR}${M}_FOUND)
                list(APPEND QT_TARGETS Qt${Qt_VERSION_MAJOR}::${M})
            endif()
        endforeach()

        if(WIN32 AND Qt${Qt_VERSION_MAJOR}AxContainer_FOUND AND Qt${Qt_VERSION_MAJOR}AxServer_FOUND)
            set(ENABLE_QT_COM_INTEROP ON)

            find_program(MIDL_EXECUTABLE midl)
            if(NOT MIDL_EXECUTABLE)
                set(ENABLE_QT_COM_INTEROP OFF)
            endif()
        elseif(NOT WIN32 AND Qt${Qt_VERSION_MAJOR}DBus_FOUND)
            set(ENABLE_QT_DBUS_INTEROP ON)
        endif()
    endif()

    set(QT_FOUND ON)
    if(NOT QT_TARGETS OR NOT (ENABLE_QT_COM_INTEROP OR ENABLE_QT_DBUS_INTEROP))
        if(QT_IS_REQUIRED)
            message(FATAL_ERROR "Unable to find required Qt libraries (Qt${Qt_VERSION_MAJOR}${MISSING_QT_MODULE})")
        endif()
        set(QT_FOUND OFF)
    endif()

    tr_fixup_auto_option(ENABLE_QT QT_FOUND QT_IS_REQUIRED)
endif()

if(QT_FOUND)
    add_library(transmission::qt_impl INTERFACE IMPORTED)

    target_link_libraries(transmission::qt_impl
        INTERFACE
            ${QT_TARGETS})
endif()

if(ENABLE_MAC)
    tr_get_required_flag(ENABLE_MAC MAC_IS_REQUIRED)

    if(APPLE)
        set(MAC_FOUND ON)
    else()
        set(MAC_FOUND OFF)
        if(MAC_IS_REQUIRED)
            message(SEND_ERROR "Mac build is impossible on non-Mac system.")
        endif()
    endif()

    tr_fixup_auto_option(ENABLE_MAC MAC_FOUND MAC_IS_REQUIRED)
endif()

if(APPLE AND TR_XCODE_CORE)
    include(cmake/XcodeDependencies.cmake)
    add_subdirectory(third-party/libpsl EXCLUDE_FROM_ALL)
else()
    # libarchive gives us cross-platform tar/zip/gzip decompression. Built via
    # ExternalProject (not a subdirectory) because its CMakeLists.txt mutates global
    # CMAKE_* variables. Only the tar/zip/raw formats + the gzip (zlib) filter are
    # enabled; everything else is turned off to keep it lean. Its gzip support needs
    # zlib, so forward our prefix path (where the Windows build stages zlib) to the
    # sub-build's find_package(ZLIB).
    tr_add_external_auto_library(ARCHIVE libarchive
        LIBNAME archive
        TARGET libarchive::libarchive
        CMAKE_ARGS
            "-DCMAKE_PREFIX_PATH:STRING=${CMAKE_PREFIX_PATH}"
            -DBUILD_SHARED_LIBS:BOOL=OFF
            -DENABLE_INSTALL:BOOL=ON
            -DENABLE_TEST:BOOL=OFF
            -DENABLE_COVERAGE:BOOL=OFF
            # libarchive's own code is warning-noisy (its ENABLE_WERROR defaults ON
            # in Debug); don't let its warnings fail our build (e.g. Android/NDK).
            -DENABLE_WERROR:BOOL=OFF
            -DENABLE_TAR:BOOL=OFF
            -DENABLE_CPIO:BOOL=OFF
            -DENABLE_CAT:BOOL=OFF
            -DENABLE_UNZIP:BOOL=OFF
            -DENABLE_ACL:BOOL=OFF
            -DENABLE_XATTR:BOOL=OFF
            -DENABLE_ICONV:BOOL=OFF
            -DENABLE_ZLIB:BOOL=ON
            -DENABLE_BZip2:BOOL=OFF
            -DENABLE_LZMA:BOOL=OFF
            -DENABLE_LZO:BOOL=OFF
            -DENABLE_LZ4:BOOL=OFF
            -DENABLE_ZSTD:BOOL=OFF
            -DENABLE_LIBB2:BOOL=OFF
            -DENABLE_OPENSSL:BOOL=OFF
            -DENABLE_MBEDTLS:BOOL=OFF
            -DENABLE_NETTLE:BOOL=OFF
            -DENABLE_LIBXML2:BOOL=OFF
            -DENABLE_EXPAT:BOOL=OFF
            # We don't use libarchive's match/regex API; disabling POSIX regex
            # detection avoids its libgcc-fallback FATAL on MSVC (which has no
            # libc regex, so AUTO falls through to the PCRE/libgcc path).
            -DPOSIX_REGEX_LIB:STRING=NONE
            -DENABLE_PCREPOSIX:BOOL=OFF
            -DENABLE_PCRE2POSIX:BOOL=OFF
            -DENABLE_LIBGCC:BOOL=OFF
            -DENABLE_CNG:BOOL=OFF
            -DENABLE_WIN32_XMLLITE:BOOL=OFF)

    # archive.h decorates its API with __declspec(dllimport) on Windows unless this
    # is defined. We always link the static libarchive, so tell consumers not to
    # expect a DLL (harmless elsewhere; only __declspec on MSVC cares).
    target_compile_definitions(libarchive::libarchive
        INTERFACE
            LIBARCHIVE_STATIC)

    if(WIN32)
        # libarchive's archive_util.c seeds its RNG with BCryptGenRandom (bcrypt.h),
        # so anything linking the static archive.lib must also link bcrypt.
        target_link_libraries(libarchive::libarchive
            INTERFACE
                bcrypt)
    endif()

    tr_add_external_auto_library(EVENT2 Libevent
        SUBPROJECT
        SOURCE_DIR libevent
        COMPONENTS core extra
        CMAKE_ARGS
            -DEVENT__DISABLE_OPENSSL:BOOL=ON
            -DEVENT__DISABLE_BENCHMARK:BOOL=ON
            -DEVENT__DISABLE_TESTS:BOOL=ON
            -DEVENT__DISABLE_REGRESS:BOOL=ON
            -DEVENT__DISABLE_SAMPLES:BOOL=ON
            -DEVENT__LIBRARY_TYPE:STRING=STATIC)
    # Workaround, perm fix: https://github.com/libevent/libevent/pull/1791
    if(NOT TARGET libevent::core)
        add_library(libevent::core ALIAS event_core)
        add_library(libevent::extra ALIAS event_extra)
    endif()

    tr_add_external_auto_library(NATPMP libnatpmp
        LIBNAME natpmp
        TARGET natpmp::natpmp
        CMAKE_ARGS
            -DBUILD_SHARED_LIBS=OFF)
    if(NOT USE_SYSTEM_NATPMP)
        target_compile_definitions(natpmp::natpmp
            INTERFACE
                NATPMP_STATICLIB)
    endif()

    if(WIN32)
        # https://github.com/miniupnp/miniupnp/pull/304
        set(TR_MINIUPNPC_LIBNAME libminiupnpc)
    else()
        set(TR_MINIUPNPC_LIBNAME miniupnpc)
    endif()
    tr_add_external_auto_library(MINIUPNPC miniupnpc
        LIBNAME ${TR_MINIUPNPC_LIBNAME}
        SOURCE_DIR miniupnp/miniupnpc
        TARGET miniupnpc::miniupnpc
        CMAKE_ARGS
            -DUPNPC_BUILD_STATIC=ON
            -DUPNPC_BUILD_SHARED=OFF
            -DUPNPC_BUILD_TESTS=OFF)
    if(NOT USE_SYSTEM_MINIUPNPC)
        target_compile_definitions(miniupnpc::miniupnpc
            INTERFACE
                MINIUPNP_STATICLIB)
    endif()
    unset(TR_MINIUPNPC_LIBNAME)

    tr_add_external_auto_library(DHT dht
        LIBNAME dht
        TARGET dht::dht)

    tr_add_external_auto_library(PSL libpsl
        LIBNAME psl
        TARGET psl::psl)
endif()

add_subdirectory(${TR_THIRD_PARTY_SOURCE_DIR}/madler-crcany)
add_subdirectory(${TR_THIRD_PARTY_SOURCE_DIR}/wildmat)

if(ENABLE_UTP)
    # always our libutp fork, which has performance fixes that system copies lack,
    # whatever USE_SYSTEM_UTP the cache or a parent project holds
    set(USE_SYSTEM_UTP OFF)
    tr_add_external_auto_library(UTP libutp
        SUBPROJECT
        CMAKE_ARGS
            -DLIBUTP_SHARED:BOOL=OFF)
endif()

tr_add_external_auto_library(FAST_FLOAT FastFloat
    SUBPROJECT
    SOURCE_DIR fast_float
    CMAKE_ARGS
        -DFASTFLOAT_INSTALL=OFF
        -DFASTFLOAT_TEST=OFF
        -DFASTFLOAT_SANITIZE=OFF
        -DFASTFLOAT_CXX_STANDARD=${CMAKE_CXX_STANDARD})

tr_add_external_auto_library(FMT fmt
    SUBPROJECT
    CMAKE_ARGS
        -DFMT_INSTALL=OFF
        -DFMT_SYSTEM_HEADERS=ON)
if(NOT TARGET transmission::fmt-header-only)
    add_library(transmission::fmt-header-only INTERFACE IMPORTED)
    target_link_libraries(transmission::fmt-header-only
        INTERFACE
            fmt::fmt-header-only)
    target_compile_definitions(transmission::fmt-header-only
        INTERFACE
            FMT_USE_EXCEPTIONS=0 # {fmt} >= 11.2.0
            FMT_EXCEPTIONS=0 # {fmt} < 11.2.0
    )
endif()

tr_add_external_auto_library(SIGSLOT PalSigslot
    SUBPROJECT
    SOURCE_DIR sigslot)

tr_add_external_auto_library(SIMDUTF simdutf
    SUBPROJECT
    CMAKE_ARGS
        -DSIMDUTF_TESTS:BOOL=OFF
        -DSIMDUTF_TOOLS:BOOL=OFF
        -DSIMDUTF_ICONV:BOOL=OFF
        -DSIMDUTF_CXX_STANDARD=${CMAKE_CXX_STANDARD})

# libwoke: desktop-sleep and App-Nap inhibition for the GUI clients.
set(BUILD_SHARED_LIBS OFF)
tr_add_external_auto_library(WOKE woke
    SUBPROJECT
    SOURCE_DIR libwoke
    CMAKE_ARGS
        -DWOKE_BUILD_TESTS:BOOL=OFF
        -DWOKE_BUILD_EXAMPLES:BOOL=OFF)
unset(BUILD_SHARED_LIBS)

tr_add_external_auto_library(SMALL small
    SUBPROJECT
    CMAKE_ARGS
        -DSMALL_BUILD_WITH_EXCEPTIONS=OFF)
add_library(transmission::small INTERFACE IMPORTED)
target_link_libraries(transmission::small
    INTERFACE
        small::small)
target_compile_definitions(transmission::small
    INTERFACE
        SMALL_DISABLE_EXCEPTIONS=1)

# The bundled yyjson is never installed, so it must be static.
set(BUILD_SHARED_LIBS OFF)
tr_add_external_auto_library(YYJSON yyjson
    SUBPROJECT
    CMAKE_ARGS
        -DYYJSON_BUILD_TESTS=OFF
        -DYYJSON_BUILD_FUZZER=OFF
        -DYYJSON_BUILD_MISC=OFF
        -DYYJSON_BUILD_DOC=OFF
        -DYYJSON_DISABLE_INCR_READER=ON
        -DYYJSON_DISABLE_FILE=ON
        -DYYJSON_DISABLE_UTILS=ON
        -DYYJSON_DISABLE_NON_STANDARD=ON
        -DYYJSON_INSTALL=OFF)
unset(BUILD_SHARED_LIBS)
if(NOT TARGET transmission::yyjson)
    add_library(transmission::yyjson INTERFACE IMPORTED)
    target_link_libraries(transmission::yyjson
        INTERFACE
            $<IF:$<TARGET_EXISTS:yyjson::yyjson>,yyjson::yyjson,yyjson>
    )
endif()

set(TR_WEB_ASSETS ${PROJECT_SOURCE_DIR}/web/public_html)
if(REBUILD_WEB)
    add_subdirectory(web)
endif()

if(WITH_INOTIFY)
    tr_get_required_flag(WITH_INOTIFY INOTIFY_IS_REQUIRED)

    set(INOTIFY_FOUND OFF)
    check_include_file(sys/inotify.h HAVE_SYS_INOTIFY_H)
    check_function_exists(inotify_init HAVE_INOTIFY_INIT)
    if(HAVE_SYS_INOTIFY_H AND HAVE_INOTIFY_INIT)
        set(INOTIFY_FOUND ON)
    endif()

    tr_fixup_auto_option(WITH_INOTIFY INOTIFY_FOUND INOTIFY_IS_REQUIRED)
endif()

if(WITH_KQUEUE)
    tr_get_required_flag(WITH_KQUEUE KQUEUE_IS_REQUIRED)

    set(KQUEUE_FOUND OFF)
    check_include_files("sys/types.h;sys/event.h" HAVE_SYS_EVENT_H)
    check_function_exists(kqueue HAVE_KQUEUE)
    if(HAVE_SYS_EVENT_H AND HAVE_KQUEUE)
        set(KQUEUE_FOUND ON)
    endif()

    tr_fixup_auto_option(WITH_KQUEUE KQUEUE_FOUND KQUEUE_IS_REQUIRED)
endif()

if(WITH_SYSTEMD)
    tr_get_required_flag(WITH_SYSTEMD SYSTEMD_IS_REQUIRED)
    find_package(SYSTEMD)
    tr_fixup_auto_option(WITH_SYSTEMD SYSTEMD_FOUND SYSTEMD_IS_REQUIRED)
endif()

if(WIN32)
    foreach(L C CXX)
        # Filter out needless definitions
        set(CMAKE_${L}_FLAGS "${CMAKE_${L}_FLAGS} -DWIN32_LEAN_AND_MEAN -DNOMINMAX")
    endforeach()
endif()

unset(CMAKE_FOLDER)

### Compiler Warnings

set(C_WARNING_FLAGS)
set(CXX_WARNING_FLAGS)

include(CheckCCompilerFlag)
include(CheckCXXCompilerFlag)

if(APPLE AND TR_XCODE_CORE)
    # AppleClang supports these without per-flag compiler probes.
    set(C_WARNING_FLAGS -Wall -Wextra)
    set(CXX_WARNING_FLAGS -Wall -Wextra)
elseif(MSVC)
    set(WARNING_CANDIDATES /W4)

    foreach(FLAG ${WARNING_CANDIDATES})
        list(APPEND C_WARNING_FLAGS ${FLAG})
        list(APPEND CXX_WARNING_FLAGS ${FLAG})
    endforeach()

    # Silence C4373: it only warns that MSVC 2008 and earlier
    # did not treat a function as an override when a by-value param added const.
    # Project style puts const on by-value params in definitions.
    list(APPEND CXX_WARNING_FLAGS /wd4373)
else()
    set(WARNING_CANDIDATES
        -W
        -Wall
        -Wextra
        -Warc-unsafe-retained-assign
        -Wcast-align
        -Wduplicated-branches
        -Wduplicated-cond
        -Wextra-semi
        -Wextra-semi-stmt
        -Wextra-tokens
        -Wfloat-equal
        -Wgnu
        -Wimplicit-fallthrough
        -Winit-self
        -Wint-in-bool-context
        -Wlifetime-safety-permissive
        -Wlogical-op
        -Wmissing-format-attribute
        -Wnon-virtual-dtor
        -Wnull-dereference
        -Woverloaded-virtual
        -Wpointer-arith
        -Wredundant-decls
        -Wredundant-move
        -Wreorder-ctor
        -Wrestrict
        -Wreturn-std-move
        -Wself-assign
        -Wself-move
        -Wsemicolon-before-method-body
        -Wsentinel
        -Wshadow
        -Wsign-compare
        -Wsometimes-uninitialized
        -Wstring-conversion
        -Wsuggest-destructor-override
        -Wsuggest-override
        -Wundef
        -Wuninitialized
        -Wunreachable-code
        -Wunused
        -Wunused-const-variable
        -Wunused-parameter
        -Wunused-result
        -Wwrite-strings)

    if(MINGW)
        # Disable excessive warnings since we're using __USE_MINGW_ANSI_STDIO
        # Hopefully, any potential issues will be spotted on other platforms
        list(APPEND WARNING_CANDIDATES -Wno-format)
    else()
        list(APPEND WARNING_CANDIDATES -Wformat-security)
    endif()

    set(CMAKE_REQUIRED_FLAGS)

    foreach(FLAG -Werror /WX)
        tr_make_id("${FLAG}" FLAG_ID)
        set(CACHE_ID "${CMAKE_C_COMPILER_ID}_C_HAS${FLAG_ID}")
        string(TOLOWER "${CACHE_ID}" CACHE_ID)
        check_c_compiler_flag(${FLAG} ${CACHE_ID})
        if(${CACHE_ID})
            # Make sure the next loop only adds flags that are relevant for a particular language
            set(CMAKE_REQUIRED_FLAGS ${FLAG})
            break()
        endif()
    endforeach()

    foreach(FLAG ${WARNING_CANDIDATES})
        tr_make_id("${FLAG}" FLAG_ID)

        # if available, add to C warnings
        set(CACHE_ID "${CMAKE_C_COMPILER_ID}_C_HAS${FLAG_ID}")
        string(TOLOWER "${CACHE_ID}" CACHE_ID)
        check_c_compiler_flag(${FLAG} ${CACHE_ID})
        if(${CACHE_ID})
            list(APPEND C_WARNING_FLAGS ${FLAG})
        endif()

        # if available, add to CXX warnings
        set(CACHE_ID "${CMAKE_CXX_COMPILER_ID}_CXX_HAS${FLAG_ID}")
        string(TOLOWER "${CACHE_ID}" CACHE_ID)
        check_cxx_compiler_flag(${FLAG} ${CACHE_ID})
        if(${CACHE_ID})
            list(APPEND CXX_WARNING_FLAGS ${FLAG})
        endif()

        unset(CACHE_ID)
        unset(FLAG_ID)
    endforeach()

    unset(CMAKE_REQUIRED_FLAGS)
endif()

string(REPLACE ";" "$<SEMICOLON>" C_WARNING_FLAGS_GENEX "${C_WARNING_FLAGS}")
string(REPLACE ";" "$<SEMICOLON>" CXX_WARNING_FLAGS_GENEX "${CXX_WARNING_FLAGS}")
add_compile_options(
    $<$<COMPILE_LANGUAGE:C>:${C_WARNING_FLAGS_GENEX}>
    $<$<COMPILE_LANGUAGE:CXX>:${CXX_WARNING_FLAGS_GENEX}>)

###

include(LargeFileSupport)

check_library_exists(m sqrt "" HAVE_LIBM)
if(HAVE_LIBM)
    set(LIBM_LIBRARY m)
endif()

check_library_exists(quota quotacursor_skipidtype "" HAVE_LIBQUOTA)
if(HAVE_LIBQUOTA)
    set(LIBQUOTA_LIBRARY quota)
endif()

set(TR_NETWORK_LIBRARIES)
if(WIN32)
    list(APPEND TR_NETWORK_LIBRARIES iphlpapi ws2_32)
else()
    tr_select_library("c;socket;net" socket "" LIB)
    if(NOT LIB MATCHES "^(|c)$")
        list(APPEND TR_NETWORK_LIBRARIES ${LIB})
    endif()

    tr_select_library("c;nsl;bind" gethostbyname "" LIB)
    if(NOT LIB MATCHES "^(|c)$")
        list(APPEND TR_NETWORK_LIBRARIES ${LIB})
    endif()
endif()

# Keep generated sources in in-tree build directories from inheriting the
# source tree's clang-tidy checks.
if(NOT PROJECT_BINARY_DIR STREQUAL PROJECT_SOURCE_DIR)
    file(WRITE "${PROJECT_BINARY_DIR}/.clang-tidy" "InheritParentConfig: false\nChecks: '-*'\n")
endif()

if(RUN_CLANG_TIDY STREQUAL "AUTO" AND (DEFINED ENV{LGTM_SRC} OR DEFINED ENV{APPVEYOR})) # skip clang-tidy on LGTM/appveyor
    set(RUN_CLANG_TIDY OFF)
endif()

if(RUN_CLANG_TIDY)
    tr_get_required_flag(RUN_CLANG_TIDY CLANG_TIDY_IS_REQUIRED)

    message(STATUS "Looking for clang-tidy")
    find_program(CLANG_TIDY NAMES clang-tidy-23 clang-tidy)
    if(CLANG_TIDY STREQUAL "CLANG_TIDY-NOTFOUND")
        message(STATUS "Looking for clang-tidy - not found")
        if(CLANG_TIDY_IS_REQUIRED)
            message(FATAL_ERROR "clang-tidy is required but wasn't found")
        endif()
    else()
        message(STATUS "Looking for clang-tidy - found: ${CLANG_TIDY}")
        set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY}" --allow-no-checks)
    endif()
endif()

# Names the clients' desktop entries carry, set here so that tests/ can check the entries against them.
# The GTK client and its desktop entry share the app id.
# Each client installs its icon under its own name, so that packages of different clients don't conflict.
set(TR_GTK_APP_ID ${TR_PROJ_APPNAME_RDNS} CACHE INTERNAL "the app id the client and its desktop file share")
set(TR_GTK_ICON_NAME ${TR_PROJ_APPNAME}-gtk)
set(TR_QT_ICON_NAME ${TR_PROJ_APPNAME}-qt)

# Installs a symlink to FILE, which is installed in DESTINATION, under Transmission's name for it.
function(tr_install_transmission_symlink FILE DESTINATION)
    if(NOT INSTALL_TRANSMISSION_SYMLINKS)
        return()
    endif()

    string(REPLACE "${TR_PROJ_APPNAME}-" "transmission-" LINK "${FILE}")
    # A relative link, so that it still works after a DESTDIR install is moved into place.
    file(CREATE_LINK ${FILE} ${CMAKE_CURRENT_BINARY_DIR}/${LINK} SYMBOLIC)
    install(
        FILES ${CMAKE_CURRENT_BINARY_DIR}/${LINK}
        DESTINATION ${DESTINATION})
endfunction()

# Installs a program, its man page, and, if INSTALL_TRANSMISSION_SYMLINKS is on, a symlink to each.
# PROGRAM is both its target's name and its file name.
function(tr_install_program PROGRAM)
    install(
        TARGETS ${PROGRAM}
        DESTINATION ${CMAKE_INSTALL_BINDIR})
    tr_install_transmission_symlink(${PROGRAM} ${CMAKE_INSTALL_BINDIR})

    if(INSTALL_DOC)
        install(
            FILES ${PROGRAM}.1
            DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
        tr_install_transmission_symlink(${PROGRAM}.1 ${CMAKE_INSTALL_MANDIR}/man1)
    endif()
endfunction()

# Installs the app's icons into the hicolor theme, renamed to ICON_NAME.
# Source files are named <theme>_<context>_<size>_transmission<variant>.svg.
function(tr_install_app_icons ICON_NAME)
    set(ICON_FILE_REGEX "^([^_]+)_([^_]+)_([^_]+)_transmission(.*)$")
    foreach(ICON IN ITEMS
            hicolor_apps_scalable_transmission.svg
            hicolor_apps_scalable_transmission-devel.svg
            hicolor_apps_symbolic_transmission-symbolic.svg)
        if(NOT ICON MATCHES "${ICON_FILE_REGEX}")
            message(FATAL_ERROR "can't tell where to install icon '${ICON}'")
        endif()
        install(
            FILES ${SOURCE_ICONS_DIR}/${ICON}
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/${CMAKE_MATCH_1}/${CMAKE_MATCH_3}/${CMAKE_MATCH_2}/
            RENAME ${ICON_NAME}${CMAKE_MATCH_4})
    endforeach()
endfunction()

function(tr_install_web DST_DIR)
    if(INSTALL_WEB)
        install(
            DIRECTORY ${TR_WEB_ASSETS}
            DESTINATION ${DST_DIR})
    endif()
endfunction()

add_subdirectory(libtransmission)
if(APPLE AND TR_XCODE_CORE)
    include(cmake/XcodeCore.cmake)
    return()
endif()
add_subdirectory(libtransmission-app)

set(MAC_PROJECT_DIR macosx)

if(ENABLE_GTK AND ENABLE_NLS)
    find_package(Gettext 0.19.7 REQUIRED)
    add_subdirectory(po)
endif()

foreach(P cli daemon gtk mac qt utils)
    string(TOUPPER "${P}" P_ID)
    if(ENABLE_${P_ID})
        if(DEFINED ${P_ID}_PROJECT_DIR)
            set(P ${${P_ID}_PROJECT_DIR})
        endif()
        add_subdirectory(${P})
    endif()
endforeach()

if(ENABLE_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(ENABLE_DAEMON OR ENABLE_GTK OR ENABLE_QT)
    tr_install_web(${TR_DATA_INSTALL_DIR})
endif()

if(INSTALL_DOC)
    install(
        FILES
            AUTHORS
            COPYING
            README.md
            docs/rpc-spec.md
            extras/send-email-when-torrent-done.sh
        DESTINATION ${CMAKE_INSTALL_DOCDIR})
    install(
        DIRECTORY news
        DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()

set(CPACK_SOURCE_GENERATOR TXZ)
set(CPACK_SOURCE_PACKAGE_FILE_NAME "${TR_PROJ_APPNAME}-${TR_SEMVER}")
if(NOT TR_STABLE_RELEASE AND NOT "${TR_VCS_REVISION}" STREQUAL "")
    # https://semver.org/#spec-item-11
    # Build metadata MAY be denoted by appending a plus sign and a series of dot
    # separated identifiers immediately following the patch or pre-release version.
    # Identifiers MUST comprise only ASCII alphanumerics and hyphens [0-9A-Za-z-].
    # Identifiers MUST NOT be empty.
    string(APPEND CPACK_SOURCE_PACKAGE_FILE_NAME "+r${TR_VCS_REVISION}")
endif()
list(APPEND CPACK_SOURCE_IGNORE_FILES
    "${PROJECT_BINARY_DIR}"
    "[.]git"
    "node_modules")

if(MSVC AND ENABLE_DAEMON AND ENABLE_QT AND ENABLE_UTILS AND WITH_CRYPTO STREQUAL "openssl" AND INSTALL_WEB)
    add_subdirectory(dist/inno)
endif()

## Code Formatting

if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --show-toplevel
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
        OUTPUT_VARIABLE TR_GIT_ROOT
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(TR_GIT_ROOT AND IS_DIRECTORY "${TR_GIT_ROOT}/.git")
        configure_file("${PROJECT_SOURCE_DIR}/extras/pre-commit" "${TR_GIT_ROOT}/.git/hooks/pre-commit" COPYONLY)
        add_custom_target(check-format
            COMMAND "${PROJECT_SOURCE_DIR}/code_style.sh" --check
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
        add_custom_target(format
            COMMAND "${PROJECT_SOURCE_DIR}/code_style.sh"
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
        set_property(
            TARGET check-format format
            PROPERTY FOLDER "utility")
    endif()
    unset(TR_GIT_ROOT)
endif()

include(CPack)
