find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

add_executable(hyperliquid_tests
    test_keccak.cpp
    test_types.cpp
    test_signing.cpp
    test_l2_diff.cpp
    test_exchange.cpp
    test_websocket_utils.cpp
    test_websocket_dispatch.cpp
    test_websocket_reconnect.cpp
    test_rest_session.cpp
)

target_link_libraries(hyperliquid_tests PRIVATE
    hyperliquid
    GTest::gtest
    GTest::gtest_main
)
if(MSVC)
    target_compile_options(hyperliquid_tests PRIVATE /bigobj)
endif()

gtest_discover_tests(hyperliquid_tests
    TEST_PREFIX unit.
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 60
    PROPERTIES
        LABELS unit
)

# Process-level: the transport at exit, see the source
add_executable(test_transport_exit_order test_transport_exit_order.cpp)
target_include_directories(test_transport_exit_order PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(test_transport_exit_order PRIVATE hyperliquid)
if(MSVC)
    target_compile_options(test_transport_exit_order PRIVATE /bigobj)
endif()
add_test(NAME unit.RestSession.ExitWithRequestInFlight COMMAND test_transport_exit_order)
add_test(NAME unit.RestSession.PostFromStaticDestructor COMMAND test_transport_exit_order static-destructor)
set_tests_properties(unit.RestSession.ExitWithRequestInFlight unit.RestSession.PostFromStaticDestructor
    PROPERTIES TIMEOUT 30 LABELS unit)

add_executable(hyperliquid_integration_tests
    test_info_integration.cpp
    test_websocket_integration.cpp
)

target_link_libraries(hyperliquid_integration_tests PRIVATE
    hyperliquid
    GTest::gtest
    GTest::gtest_main
)

gtest_discover_tests(hyperliquid_integration_tests
    TEST_PREFIX integration.
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 60
    PROPERTIES
        LABELS integration
)
