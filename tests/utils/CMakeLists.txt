function(AddShowTest name file_basename)
    add_test(
        NAME ${name}
        COMMAND
            ${CMAKE_COMMAND}
            -D retransmission_show:string=$<TARGET_FILE:retransmission-show>
            -D torrent_file:string=assets/${file_basename}.torrent
            -D reference_file:string=${CMAKE_CURRENT_SOURCE_DIR}/assets/${file_basename}.show
            -P "${CMAKE_CURRENT_SOURCE_DIR}/run_retransmission_show.cmake"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endfunction()

# disabled AddShowTest(retransmission-show-bittorrent-v2 bittorrent-v2-test)
AddShowTest(retransmission-show-bittorrent-v2-hybrid-test bittorrent-v2-hybrid-test)
AddShowTest(retransmission-show-inner-sanctum Inner_Sanctum_movie_archive)
AddShowTest(retransmission-show-thor Thor_and_the_Amazon_Women.avi)
AddShowTest(retransmission-show-ubuntu ubuntu-20.04.3-desktop-amd64.iso)
AddShowTest(retransmission-show-ubuntu-hybrid hybrid-single-ubuntu-20.04.3-desktop-amd64.iso)
AddShowTest(retransmission-show-bitcomet-path.utf8 bitcomet.utf-8.special)

if(TARGET retransmission-remote)
    include(GoogleTest)

    add_executable(retransmission-remote-test remote-test.cc)

    set_property(
        TARGET retransmission-remote-test
        PROPERTY FOLDER "tests")

    target_compile_definitions(retransmission-remote-test
        PRIVATE
            __TRANSMISSION__
            TR_REMOTE_EXE="$<TARGET_FILE:retransmission-remote>")

    target_link_libraries(retransmission-remote-test
        PRIVATE
            ${TR_NAME}
            GTest::gtest_main
            transmission::fmt-header-only
            libevent::core
            libevent::extra)

    add_dependencies(retransmission-remote-test retransmission-remote)

    tr_setup_gtest_target(retransmission-remote-test "UR.")
endif()
