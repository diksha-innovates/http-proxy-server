cmake_minimum_required(VERSION 3.20)
project(http_proxy_server CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

option(PROXY_BUILD_TESTS "Build the GoogleTest unit-test suite" ON)
option(ENABLE_ASAN "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)

add_library(proxy_warnings INTERFACE)
target_compile_options(proxy_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)

add_library(proxy_sanitizers INTERFACE)
if(ENABLE_ASAN AND ENABLE_TSAN)
  message(FATAL_ERROR "ENABLE_ASAN and ENABLE_TSAN are mutually exclusive")
endif()
if(ENABLE_ASAN)
  target_compile_options(proxy_sanitizers INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(proxy_sanitizers INTERFACE -fsanitize=address,undefined)
endif()
if(ENABLE_TSAN)
  target_compile_options(proxy_sanitizers INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(proxy_sanitizers INTERFACE -fsanitize=thread)
endif()

find_package(Threads REQUIRED)

add_library(proxy_core
  src/socket.cpp
  src/http_parser.cpp
  src/thread_pool.cpp
  src/lru_cache.cpp
  src/metrics.cpp
  src/config.cpp
  src/upstream_client.cpp
  src/connection_handler.cpp
  src/server.cpp
)
target_include_directories(proxy_core PUBLIC include)
target_link_libraries(proxy_core PUBLIC Threads::Threads PRIVATE proxy_warnings proxy_sanitizers)
target_link_libraries(proxy_core PUBLIC proxy_sanitizers)

add_executable(proxy_server src/main.cpp)
target_link_libraries(proxy_server PRIVATE proxy_core proxy_warnings)

if(PROXY_BUILD_TESTS)
  include(FetchContent)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
  )
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(proxy_tests
    tests/unit/test_http_parser.cpp
    tests/unit/test_lru_cache.cpp
    tests/unit/test_thread_pool.cpp
  )
  target_link_libraries(proxy_tests PRIVATE proxy_core gtest gtest_main proxy_warnings)
  include(GoogleTest)
  gtest_discover_tests(proxy_tests)
endif()
