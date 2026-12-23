add_executable(${TR_PROJ_APPNAME}-cli)

target_sources(${TR_PROJ_APPNAME}-cli
    PRIVATE
        cli.cc)

target_link_libraries(${TR_PROJ_APPNAME}-cli
    PRIVATE
        ${TR_NAME}
        transmission::fmt-header-only)

tr_win32_app_info(${TR_PROJ_APPNAME}-cli
    "Utility ('cli', obsolete)"
    "${TR_PROJ_APPNAME}-cli"
    "${TR_PROJ_APPNAME}-cli.exe")

install(
    TARGETS ${TR_PROJ_APPNAME}-cli
    DESTINATION ${CMAKE_INSTALL_BINDIR})

if(INSTALL_DOC)
    install(
        FILES ${TR_PROJ_APPNAME}-cli.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
endif()
