cmake_minimum_required(VERSION 3.14)

set(TEST_PROJECT_NAME "mcp_tests")

# Set C++ standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Find required packages
find_package(Threads REQUIRED)

# Fetch Google Test if not already available
include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.14.0
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Test sources
set(TEST_SOURCES
    mcp_test.cpp
    mcp_lifecycle_test.cpp
    mcp_sse_client_test.cpp
    mcp_stdio_client_test.cpp
    mcp_stdio_server_test.cpp
    mcp_thread_pool_test.cpp
)

# Create test executable
add_executable(${TEST_PROJECT_NAME} ${TEST_SOURCES})

target_link_libraries(${TEST_PROJECT_NAME} PRIVATE
    mcp
    gtest
    gtest_main
    Threads::Threads
)

# The server that the stdio client tests run
add_executable(stdio_test_server stdio_test_server.cpp)
target_link_libraries(stdio_test_server PRIVATE mcp)
add_dependencies(${TEST_PROJECT_NAME} stdio_test_server)
target_compile_definitions(${TEST_PROJECT_NAME} PRIVATE
    STDIO_TEST_SERVER="$<TARGET_FILE:stdio_test_server>")

# Real mcp::server::start_stdio() executable for end-to-end stdio_client tests
add_executable(stdio_real_server ../examples/stdio_server_example.cpp)
target_link_libraries(stdio_real_server PRIVATE mcp)
add_dependencies(${TEST_PROJECT_NAME} stdio_real_server)
target_compile_definitions(${TEST_PROJECT_NAME} PRIVATE
    STDIO_REAL_SERVER="$<TARGET_FILE:stdio_real_server>")

# Suppress warnings in test code for external library headers
target_compile_options(${TEST_PROJECT_NAME} PRIVATE -w)

if(APPLE)
    set_target_properties(${TEST_PROJECT_NAME} PROPERTIES LINK_FLAGS "-Wl,-no_warn_duplicate_libraries")
endif()

# If OpenSSL is found, link OpenSSL libraries
if(OPENSSL_FOUND)
    target_link_libraries(${TEST_PROJECT_NAME} PRIVATE ${OPENSSL_LIBRARIES})
endif()

enable_testing()
add_test(NAME ${TEST_PROJECT_NAME} COMMAND ${TEST_PROJECT_NAME})

add_custom_target(run_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --verbose
    DEPENDS ${TEST_PROJECT_NAME}
)
