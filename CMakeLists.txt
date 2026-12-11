cmake_minimum_required(VERSION 3.21)
project(hyperliquid-cpp VERSION 0.5.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(HYPERLIQUID_BUILD_TESTS "Build hyperliquid unit and integration tests" ${PROJECT_IS_TOP_LEVEL})
option(HYPERLIQUID_BUILD_EXAMPLES "Build hyperliquid example programs" ${PROJECT_IS_TOP_LEVEL})

if(WIN32)
    add_compile_definitions(_WIN32_WINNT=0x0A00)  # Windows 10
endif()

find_package(nlohmann_json CONFIG REQUIRED)
find_package(OpenSSL CONFIG REQUIRED)
find_package(ZLIB REQUIRED)

set(SLICK_NET_MIN_VERSION 4.3.1)

find_package(slick-net ${SLICK_NET_MIN_VERSION} CONFIG QUIET)
if (NOT slick-net_FOUND)
    message(STATUS "Fetching slick-net...")
    include(FetchContent)
    set(BUILD_SLICK_NET_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_NET_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-net
        GIT_REPOSITORY https://github.com/SlickQuant/slick-net.git
        GIT_TAG v${SLICK_NET_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-net)
else()
    message(STATUS "Found slick-net ${slick-net_VERSION}: ${slick-net_DIR}")
endif()

add_library(hyperliquid STATIC
    src/api.cpp
    src/info.cpp
    src/exchange.cpp
    src/session_pool.cpp
    src/websocket_manager.cpp
    src/utils/l2_diff.cpp
    src/utils/signing.cpp
)

target_include_directories(hyperliquid PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_compile_features(hyperliquid PUBLIC cxx_std_20)

target_link_libraries(hyperliquid PUBLIC
    nlohmann_json::nlohmann_json
    OpenSSL::SSL
    OpenSSL::Crypto
    ZLIB::ZLIB
    slick::net
)

if(HYPERLIQUID_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(HYPERLIQUID_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ── Install ────────────────────────────────────────────────────────────────────

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS hyperliquid
    EXPORT hyperliquid-targets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(EXPORT hyperliquid-targets
    FILE hyperliquid-targets.cmake
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/hyperliquid
)

configure_package_config_file(
    cmake/hyperliquid-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/hyperliquid-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/hyperliquid
)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/hyperliquid-config-version.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/hyperliquid-config.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/hyperliquid-config-version.cmake
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/hyperliquid
)
