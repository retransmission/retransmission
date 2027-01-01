# Runs at ctest time, after gtest discovery has filled libtransmission-test_TESTS.
#
# Every PortForwardingNatpmpTest binds its fake router to UDP 127.0.0.1:5351,
# so two of them in parallel processes collide.
foreach(test IN LISTS libtransmission-test_TESTS)
    if(test MATCHES "^LT\\.PortForwardingNatpmpTest\\.")
        set_tests_properties("${test}" PROPERTIES RESOURCE_LOCK natpmp_port)
    endif()
endforeach()
