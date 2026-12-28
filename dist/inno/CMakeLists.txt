string(TOLOWER "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}" ARCH)
if(NOT ARCH MATCHES "^(arm64|x64|x86)$")
    message(FATAL_ERROR "Unsupported target architecture: '${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}'")
endif()

set(SETUP_BASENAME "${CPACK_SOURCE_PACKAGE_FILE_NAME}")
if(NOT Qt_VERSION_MAJOR EQUAL 6)
    string(APPEND SETUP_BASENAME "-qt${Qt_VERSION_MAJOR}")
endif()
string(APPEND SETUP_BASENAME "-${ARCH}-setup")

set(TR_THIRD_PARTY_DIR "" CACHE PATH "Prefix containing third-party runtime DLLs")
set(TR_QT_DIR "" CACHE PATH "Prefix containing Qt runtime DLLs, plugins, and translations")

set(THIRD_PARTY_DIR "${TR_THIRD_PARTY_DIR}")
if(NOT THIRD_PARTY_DIR)
    set(THIRD_PARTY_DIR "$<TARGET_FILE_DIR:OpenSSL::SSL>/..")
endif()

set(QT_DIR "${TR_QT_DIR}")
if(NOT QT_DIR)
    set(QT_DIR "$<TARGET_FILE_DIR:Qt${Qt_VERSION_MAJOR}::Core>/..")
endif()

# The C++ runtime isn't part of Windows, so stage it for the installer.
set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
include(InstallRequiredSystemLibraries)
list(FILTER CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS EXCLUDE REGEX "concrt[^/\\\\]*\\.dll$")

if(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
    set(STAGE_RUNTIME_COMMAND
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_CURRENT_BINARY_DIR}/runtime"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/runtime"
        COMMAND "${CMAKE_COMMAND}" -E copy ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} "${CMAKE_CURRENT_BINARY_DIR}/runtime")
else()
    set(STAGE_RUNTIME_COMMAND
        COMMAND "${CMAKE_COMMAND}" -E echo "Visual C++ runtime DLLs were not found by InstallRequiredSystemLibraries"
        COMMAND "${CMAKE_COMMAND}" -E false)
endif()

find_program(ISCC_EXECUTABLE
    NAMES ISCC
    PATHS ENV LOCALAPPDATA
    PATH_SUFFIXES "Inno Setup 6" "Programs/Inno Setup 6")
if(NOT ISCC_EXECUTABLE)
    set(ISCC_EXECUTABLE ISCC)
endif()

if(ENABLE_NLS)
    set(NLS_ARGS /DEnableNls)
endif()

# A signed build runs pack-inno twice, because SignPath can't sign the files inside an installer.
# The first run writes an unsigned uninstaller (*.e32) into this build directory, then fails.
# Sign that and our programs, run pack-inno again, then sign the installer.
option(SIGN_INSTALLER "Build the Windows installer from signed files" OFF)
if(SIGN_INSTALLER)
    set(SIGNING_ARGS /DSigned)
endif()

# pack-inno needs an installed tree, so run the "install" target first
add_custom_target(pack-inno
    ${STAGE_RUNTIME_COMMAND}
    COMMAND "${ISCC_EXECUTABLE}"
        /Qp
        "/DAppName=${TR_PROJ_APPNAME_TITLECASE}"
        "/DVersion=${TR_VERSION_MAJOR}.${TR_VERSION_MINOR}.${TR_VERSION_PATCH}"
        "/DVersionFull=${TR_SEMVER} (${TR_VCS_REVISION})"
        "/DArch=${ARCH}"
        "/DQtMajorVer=${Qt_VERSION_MAJOR}"
        "/DBinDir=$<SHELL_PATH:${CMAKE_INSTALL_FULL_BINDIR}>"
        "/DSysConfDir=$<SHELL_PATH:${CMAKE_INSTALL_FULL_SYSCONFDIR}>"
        "/DDataDir=$<SHELL_PATH:${TR_DATA_INSTALL_FULL_DIR}>"
        "/DThirdPartyDir=$<SHELL_PATH:${THIRD_PARTY_DIR}>"
        "/DQtDir=$<SHELL_PATH:${QT_DIR}>"
        "/DRuntimeDir=$<SHELL_PATH:${CMAKE_CURRENT_BINARY_DIR}/runtime>"
        ${NLS_ARGS}
        ${SIGNING_ARGS}
        "/O$<SHELL_PATH:${CMAKE_CURRENT_BINARY_DIR}>"
        "/F${SETUP_BASENAME}"
        "$<SHELL_PATH:${CMAKE_CURRENT_SOURCE_DIR}/Retransmission.iss>"
    SOURCES Retransmission.iss
    VERBATIM)
