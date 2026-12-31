include(GoogleTest)

set(mac_app_dir "${PROJECT_SOURCE_DIR}/macosx/App")

add_executable(macosx-test
    session-settings-test.mm
    torrent-action-test.mm
    torrent-completion-test.mm
    torrent-filter-test.mm
    torrent-queue-test.mm
    torrent-removal-test.mm
    "${mac_app_dir}/SessionSettings.mm"
    "${mac_app_dir}/TorrentActionsController.mm"
    "${mac_app_dir}/TorrentActionAvailability.mm"
    "${mac_app_dir}/TorrentCompletionController.mm"
    "${mac_app_dir}/TorrentFilter.mm"
    "${mac_app_dir}/TorrentQueueController.mm"
    "${mac_app_dir}/TorrentRemovalController.mm")

set_property(TARGET macosx-test PROPERTY FOLDER "tests")
target_include_directories(macosx-test PRIVATE "${mac_app_dir}" "${PROJECT_SOURCE_DIR}")
target_compile_options(macosx-test PRIVATE -fmodules -fcxx-modules -fobjc-arc)
target_link_libraries(macosx-test PRIVATE ${TR_NAME} GTest::gtest_main "-framework Foundation" "-framework AppKit")

tr_setup_gtest_target(macosx-test "Mac.")
add_dependencies(all-tests macosx-test)
