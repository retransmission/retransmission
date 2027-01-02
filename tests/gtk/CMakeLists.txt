# Gettext builds the desktop file as part of the client, so `all-tests` must build it.
add_dependencies(all-tests ${TR_PROJ_APPNAME}-gtk)

# The desktop file is data a desktop reads, so no client test can reach it.
add_test(
    NAME GTK.desktop-file
    COMMAND ${CMAKE_COMMAND}
        -Ddesktop_file=${PROJECT_BINARY_DIR}/gtk/${TR_PROJ_APPNAME}-gtk.desktop
        -Dapp_name=${TR_PROJ_APPNAME_TITLECASE}
        -Dicon_name=${TR_GTK_ICON_NAME}
        -Dexe=$<TARGET_FILE_BASE_NAME:${TR_PROJ_APPNAME}-gtk>
        -Dapp_id=${TR_GTK_APP_ID}
        -Dvalidator=${DESKTOP_FILE_VALIDATE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/../desktop-file-test.cmake)

# The domain attribute lives in the .ui sources, which no client test reads.
add_test(
    NAME GTK.ui-translation-domain
    COMMAND ${CMAKE_COMMAND}
        -Dui_dir=${PROJECT_SOURCE_DIR}/gtk
        -P ${CMAKE_CURRENT_SOURCE_DIR}/ui-translation-domain-test.cmake)

# ---

include(GoogleTest)

# One gtest executable per source file, linked against the client library.
# A test that loads the client's UI must also add the resources the
# executable in gtk/ registers, with tr_target_glib_resources().
function(add_trgtk_test source)
    get_filename_component(name_no_ext ${source} NAME_WE)
    string(REGEX REPLACE "-test$" "" test_name ${name_no_ext})
    set(target gtk-test-${test_name})

    add_executable(${target} ${source} test-fixtures.h)
    target_link_libraries(${target}
        PRIVATE
            ${TR_NAME}-gtk-lib
            GTest::gtest_main)
    set_property(TARGET ${target} PROPERTY FOLDER "tests")

    tr_setup_gtest_target(${target} "GTK.")
    add_dependencies(all-tests ${target})
endfunction()

add_trgtk_test(about-dialog-test.cc)

add_trgtk_test(dir-monitor-test.cc)

add_trgtk_test(resources-test.cc)
tr_target_glib_resources(gtk-test-resources
    ${PROJECT_SOURCE_DIR}/gtk/transmission.gresource.xml)

add_trgtk_test(serializer-test.cc)

add_trgtk_test(rpc-client-test.cc)

add_trgtk_test(session-test.cc)
target_compile_definitions(gtk-test-session
    PRIVATE
        -DLIBTRANSMISSION_TEST_ASSETS_DIR="${PROJECT_SOURCE_DIR}/tests/libtransmission/assets")

add_trgtk_test(shutdown-status-test.cc)

add_trgtk_test(timer-test.cc)

add_trgtk_test(utils-test.cc)
