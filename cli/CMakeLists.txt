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

tr_install_program(${TR_PROJ_APPNAME}-cli)
