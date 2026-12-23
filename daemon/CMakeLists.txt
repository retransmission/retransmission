add_executable(${TR_PROJ_APPNAME}-daemon)

target_sources(${TR_PROJ_APPNAME}-daemon
    PRIVATE
        daemon.cc
        daemon.h
        daemon-posix.cc
        daemon-win32.cc)

tr_allow_compile_if(
    [=[[WIN32]]=]
        daemon-win32.cc
    [=[[NOT WIN32]]=]
        daemon-posix.cc)

target_compile_definitions(${TR_PROJ_APPNAME}-daemon
    PRIVATE
        $<$<BOOL:${WITH_SYSTEMD}>:WITH_SYSTEMD>)

tr_target_compile_definitions_for_headers(${TR_PROJ_APPNAME}-daemon
    PRIVATE
        sys/signalfd.h)

tr_target_compile_definitions_for_functions(${TR_PROJ_APPNAME}-daemon
    PRIVATE
        daemon
        syslog)

target_include_directories(${TR_PROJ_APPNAME}-daemon SYSTEM
    PRIVATE
        $<$<BOOL:${WITH_SYSTEMD}>:${SYSTEMD_INCLUDE_DIRS}>)

target_link_libraries(${TR_PROJ_APPNAME}-daemon
    PRIVATE
        ${TR_NAME}
        libevent::core
        transmission::fmt-header-only
        $<$<BOOL:${WITH_SYSTEMD}>:${SYSTEMD_LIBRARIES}>)

tr_win32_app_info(${TR_PROJ_APPNAME}-daemon
    "Daemon"
    "${TR_PROJ_APPNAME}-daemon"
    "${TR_PROJ_APPNAME}-daemon.exe")

install(
    TARGETS ${TR_PROJ_APPNAME}-daemon
    DESTINATION ${CMAKE_INSTALL_BINDIR})

if(INSTALL_DOC)
    install(
        FILES ${TR_PROJ_APPNAME}-daemon.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
endif()

if (WITH_SYSTEMD)
    configure_file("${TR_PROJ_APPNAME}-daemon.service.in" "${TR_PROJ_APPNAME}-daemon.service" @ONLY)

    install(
        FILES "${CMAKE_CURRENT_BINARY_DIR}/${TR_PROJ_APPNAME}-daemon.service"
        DESTINATION lib/systemd/system)
endif()
