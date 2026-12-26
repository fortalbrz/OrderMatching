cmake_minimum_required(VERSION 3.20)

project(CachedOrders LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ORDERCACHE_NATIVE "Optimize for this machine's CPU (binaries may not run elsewhere)" OFF)
set(ORDERCACHE_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined (GCC/Clang)")

find_package(Threads REQUIRED)

add_library(ordercache STATIC OrderCache.cpp OrderCache.h)
target_include_directories(ordercache PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ordercache PUBLIC Threads::Threads)

if(MSVC)
  target_compile_options(ordercache PRIVATE /W4)
else()
  target_compile_options(ordercache PRIVATE -Wall -Wextra)
  if(ORDERCACHE_NATIVE)
    target_compile_options(ordercache PUBLIC -march=native)
  endif()
  if(ORDERCACHE_SANITIZE)
    target_compile_options(ordercache PUBLIC -fsanitize=${ORDERCACHE_SANITIZE} -fno-omit-frame-pointer -g)
    target_link_options(ordercache PUBLIC -fsanitize=${ORDERCACHE_SANITIZE})
  endif()
endif()

add_executable(runBenchmark OrderCacheBenchmark.cpp)
target_link_libraries(runBenchmark PRIVATE ordercache)

include(CTest)
if(BUILD_TESTING)
  find_package(GTest QUIET)
  if(NOT GTest_FOUND)
    message(STATUS "GoogleTest not found, downloading it")
    include(FetchContent)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(googletest URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.zip)
    FetchContent_MakeAvailable(googletest)
    if(NOT TARGET GTest::gtest)
      add_library(GTest::gtest ALIAS gtest)
    endif()
  endif()

  add_executable(runUnitTests OrderCacheTests.cpp)
  target_compile_definitions(runUnitTests PRIVATE EXTENDED_TESTING)
  target_link_libraries(runUnitTests PRIVATE ordercache GTest::gtest)

  if(ORDERCACHE_SANITIZE AND NOT WIN32)
    target_compile_definitions(runUnitTests PRIVATE KEEP_LIBRARY_NEW)
  endif()
  if(MINGW AND NOT ORDERCACHE_SANITIZE)
    # runs without the compiler's DLLs, and lets the tests replace every operator new
    target_link_options(runUnitTests PRIVATE -static)
  endif()

  include(GoogleTest)
  gtest_discover_tests(runUnitTests)
endif()
