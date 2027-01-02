include(GoogleTest)

add_executable(libtransmission-app-test)

target_sources(libtransmission-app-test
	PRIVATE
		add-data-test.cc
		add-prompt-test.cc
		closing-status-test.cc
		converter-tests.cc
		dbus-peer-record-test.cc
		duration-test.cc
		favicon-cache-test.cc
		file-tree-controller-test.cc
		file-tree-test.cc
		filter-counts-test.cc
		free-space-test.cc
		interop-test.cc
		keyed-rows-test.cc
		limit-menu-test.cc
		mock-rpc-server.h
		mock-rpc-session-test.h
		notices-test.cc
		open-path-test.cc
		option-field-test.cc
		option-ranges-test.cc
		peer-list-test.cc
		prefs-form-test.cc
		prefs-test.cc
		remove-prompt-test.cc
		rpc-client-test.cc
		rpc-whitelist-test.cc
		session-change-source-test.cc
		session-connection-test.cc
		session-error-reply-test.cc
		session-fixtures.h
		session-lifecycle-add-test.cc
		session-lifecycle-test.cc
		session-poller-test.cc
		session-rpc-add-test.cc
		session-rpc-test.cc
		session-shutdown-test.cc
		session-source-test.cc
		session-test-fixtures.cc
		session-test-fixtures.h
		session-test.cc
		test-fixtures.h
		test-prefs.h
		torrent-actions-test.cc
		torrent-creator-test.cc
		torrent-details-test.cc
		torrent-filter-test.cc
		torrent-get-helpers.h
		torrent-icon-test.cc
		torrent-info-test.cc
		torrent-keys-test.cc
		torrent-list-test.cc
		torrent-sort-test.cc
		torrent-status-test.cc
		torrent-test.cc
		tracker-edits-test.cc
		tracker-status-test.cc
		transfer-stats-test.cc
		trash-test.cc
		uniform-value-test.cc
		units-test.cc
		watch-dir-test.cc
		window-presence-test.cc
		window-refresh-test.cc)

set_property(
	TARGET libtransmission-app-test
	PROPERTY FOLDER "tests")

# These tests reach libtransmission internals: the heavier sandbox fixture from
# tests/libtransmission/, and headers such as net.h that guard on this macro.
# Spelled without "..": Windows opens paths under the \\?\ prefix, which
# leaves ".." unnormalized and fails the open with ERROR_INVALID_NAME.
target_compile_definitions(libtransmission-app-test
	PRIVATE
		-DLIBTRANSMISSION_TEST_ASSETS_DIR="${PROJECT_SOURCE_DIR}/tests/libtransmission/assets"
		__TRANSMISSION__)

target_compile_options(libtransmission-app-test
	PRIVATE
		# a session-*-test.cc can have more sections than an MSVC object holds by default
		$<$<CXX_COMPILER_ID:MSVC>:/bigobj>)

target_link_libraries(libtransmission-app-test
	PRIVATE
		${TR_NAME}-app
		${TR_NAME}
		GTest::gtest_main
		transmission::fmt-header-only
		dht::dht
		libevent::core
		libevent::extra)

tr_setup_gtest_target(libtransmission-app-test "LTA.")
