foreach(P create edit remote show)
    add_executable(${TR_PROJ_APPNAME}-${P})

    target_sources(${TR_PROJ_APPNAME}-${P}
        PRIVATE
            ${P}.cc)

    target_link_libraries(${TR_PROJ_APPNAME}-${P}
        PRIVATE
            ${TR_NAME}
            transmission::fmt-header-only
            libevent::core)

    tr_win32_app_info(${TR_PROJ_APPNAME}-${P}
        "Utility ('${P}')"
        "${TR_PROJ_APPNAME}-${P}"
        "${TR_PROJ_APPNAME}-${P}.exe")

    install(
        TARGETS ${TR_PROJ_APPNAME}-${P}
        DESTINATION ${CMAKE_INSTALL_BINDIR})

    if(INSTALL_DOC)
        install(
            FILES ${TR_PROJ_APPNAME}-${P}.1
            DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
    endif()
endforeach()
