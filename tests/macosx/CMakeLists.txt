include(GoogleTest)

set(mac_app_dir "${PROJECT_SOURCE_DIR}/macosx/App")

add_executable(macosx-test
    torrent-sort-descriptors-test.mm
    "${mac_app_dir}/TorrentSortDescriptors.mm")

set_property(TARGET macosx-test PROPERTY FOLDER "tests")
target_include_directories(macosx-test PRIVATE "${mac_app_dir}")
target_compile_options(macosx-test PRIVATE -fmodules -fcxx-modules -fobjc-arc)
target_link_libraries(macosx-test PRIVATE GTest::gtest_main "-framework Foundation")

tr_setup_gtest_target(macosx-test "Mac.")
