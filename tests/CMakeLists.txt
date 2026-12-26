include(TrGTest)

# Everything a `ctest` run needs, for builds that skip the main `all` target.
# Defined before the subdirectories so each can add what its tests run.
add_custom_target(all-tests)

set_property(
    TARGET all-tests
    PROPERTY FOLDER "tests")

# The clients' desktop-file tests also run desktop-file-validate, when it's installed.
find_program(DESKTOP_FILE_VALIDATE desktop-file-validate)

add_subdirectory(libtransmission)
add_subdirectory(libtransmission-app)
if(ENABLE_GTK)
    add_subdirectory(gtk)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    add_subdirectory(macosx)
endif()
if(ENABLE_QT)
    add_subdirectory(qt)
endif()
add_subdirectory(interop)
if(ENABLE_UTILS)
    add_subdirectory(utils)
endif()

if(TARGET libtransmission-test)
    add_dependencies(all-tests libtransmission-test)
endif()

add_dependencies(all-tests libtransmission-app-test)

if(TARGET macosx-test)
    add_dependencies(all-tests macosx-test)
endif()

if(TARGET qt-tests)
    add_dependencies(all-tests qt-tests)
endif()

if(TARGET retransmission-show)
    add_dependencies(all-tests retransmission-show)
endif()

if(TARGET retransmission-remote-test)
    add_dependencies(all-tests retransmission-remote-test)
endif()
