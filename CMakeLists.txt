cmake_minimum_required(VERSION 3.16)

project(ravensight
    VERSION 0.7.0
    DESCRIPTION "Official C++ SDK for Ravensight player analytics"
    HOMEPAGE_URL "https://ravensight.io"
    LANGUAGES CXX)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(RAVENSIGHT_MAIN_PROJECT ON)
else()
    set(RAVENSIGHT_MAIN_PROJECT OFF)
endif()

option(RAVENSIGHT_BUILD_TESTS "Build the ravensight unit tests" ${RAVENSIGHT_MAIN_PROJECT})
option(RAVENSIGHT_BUILD_EXAMPLES "Build the ravensight examples" ${RAVENSIGHT_MAIN_PROJECT})

# BUILD_SHARED_LIBS decides static vs shared, as usual for CMake.
add_library(ravensight
    src/remote_config.cpp
    src/campaign_link.cpp
    src/client.cpp
    src/curl_transport.cpp
    src/error_capture.cpp
    src/delivery.cpp
    src/health.cpp
    src/identify.cpp
    src/json.cpp
    src/playtest_control.cpp
    src/queue.cpp
    src/storage.cpp
    src/transport.cpp
    src/typed_events.cpp
    src/upload_host.cpp)
add_library(ravensight::ravensight ALIAS ravensight)

target_compile_features(ravensight PUBLIC cxx_std_17)
set_target_properties(ravensight PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    POSITION_INDEPENDENT_CODE ON)

target_include_directories(ravensight PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)
target_link_libraries(ravensight
    PRIVATE CURL::libcurl
    PUBLIC Threads::Threads)
# zlib compresses request bodies of 1 KB or more. libcurl already depends on
# it nearly everywhere; without it bodies are sent uncompressed.
find_package(ZLIB)
if(ZLIB_FOUND)
    target_link_libraries(ravensight PRIVATE ZLIB::ZLIB)
    target_compile_definitions(ravensight PRIVATE RAVENSIGHT_HAVE_ZLIB=1)
endif()
if(WIN32)
    # BCryptGenRandom, the device id random source on Windows.
    target_link_libraries(ravensight PRIVATE bcrypt)
    # windows.h (pulled in by curl.h and bcrypt.h) must not define min/max.
    target_compile_definitions(ravensight PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    # Winsock, for the playtest pause hook's loopback socket.
    target_link_libraries(ravensight PRIVATE ws2_32)
endif()

if(MSVC)
    target_compile_options(ravensight PRIVATE /W4)
else()
    target_compile_options(ravensight PRIVATE -Wall -Wextra)
endif()

# --- Tests -------------------------------------------------------------------

if(RAVENSIGHT_BUILD_TESTS)
    enable_testing()
    add_executable(ravensight_tests
        tests/test_main.cpp
        tests/json_tests.cpp
        tests/queue_tests.cpp
        tests/remote_config_tests.cpp
        tests/client_tests.cpp
        tests/storage_tests.cpp
        tests/conformance_tests.cpp
        tests/typed_events_tests.cpp
        tests/error_capture_tests.cpp
        tests/error_capture_client_tests.cpp
        tests/delivery_tests.cpp
        tests/wave_client_tests.cpp
        tests/identify_tests.cpp
        tests/campaign_link_tests.cpp
        tests/upload_host_tests.cpp
        tests/position_tests.cpp
        tests/playtest_control_tests.cpp)
    target_link_libraries(ravensight_tests PRIVATE ravensight::ravensight)
    target_include_directories(ravensight_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_definitions(ravensight_tests PRIVATE
        RAVENSIGHT_TEST_FIXTURES="${PROJECT_SOURCE_DIR}/tests/fixtures"
        RAVENSIGHT_VECTORS_FILE="${PROJECT_SOURCE_DIR}/tests/fixtures/delivery-vectors.json")
    if(ZLIB_FOUND)
        target_compile_definitions(ravensight_tests PRIVATE RAVENSIGHT_HAVE_ZLIB=1)
    endif()
    if(MSVC)
        target_compile_options(ravensight_tests PRIVATE /W4)
    else()
        target_compile_options(ravensight_tests PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME ravensight_tests COMMAND ravensight_tests)
endif()

# --- Examples ----------------------------------------------------------------

if(RAVENSIGHT_BUILD_EXAMPLES)
    add_executable(ravensight_example examples/track_events.cpp)
    target_link_libraries(ravensight_example PRIVATE ravensight::ravensight)
endif()

# --- Install -----------------------------------------------------------------

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS ravensight
    EXPORT ravensightTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(DIRECTORY include/ravensight DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(EXPORT ravensightTargets
    NAMESPACE ravensight::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ravensight)

configure_package_config_file(
    cmake/ravensightConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/ravensightConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ravensight)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/ravensightConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/ravensightConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/ravensightConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ravensight)
