foreach(P create edit remote show)
    add_executable(${TR_PROJ_APPNAME}-${P})

    target_sources(${TR_PROJ_APPNAME}-${P}
        PRIVATE
            ${P}.cc)

    if(P STREQUAL "remote")
        target_sources(${TR_PROJ_APPNAME}-${P}
            PRIVATE
                remote-args.cc
                remote-options.cc
                remote-print-torrent.cc
                remote-print.cc
                remote-rpc.cc
                remote-set.cc
                remote.h)
    endif()

    target_link_libraries(${TR_PROJ_APPNAME}-${P}
        PRIVATE
            ${TR_NAME}
            transmission::fmt-header-only
            libevent::core)

    tr_win32_app_info(${TR_PROJ_APPNAME}-${P}
        "Utility ('${P}')")

    tr_install_program(${TR_PROJ_APPNAME}-${P})
endforeach()
