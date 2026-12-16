# Supervised mode (Relay Pro Max) rules tests: C only, no libobs. Built from the plugin's CMakeLists (target
# ctd-supervised-tests, not part of "all") or on its own:
#   cmake -S test/supervised -B build-supervised-tests && cmake --build build-supervised-tests && ctest --test-dir
#   build-supervised-tests
cmake_minimum_required(VERSION 3.28...3.30)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(ctd-supervised-tests LANGUAGES C)
  enable_testing()
  set(_ctd_sv_exclude "")
else()
  set(_ctd_sv_exclude EXCLUDE_FROM_ALL)
endif()

set(_ctd_sv_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")

add_executable(ctd-supervised-tests ${_ctd_sv_exclude})
target_sources(ctd-supervised-tests PRIVATE supervised-test.c "${_ctd_sv_src}/supervised-core.c")
target_include_directories(ctd-supervised-tests PRIVATE "${_ctd_sv_src}")
if(MSVC)
  target_compile_definitions(ctd-supervised-tests PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ctd-supervised-tests PRIVATE /W3 /WX /utf-8)
else()
  target_compile_options(ctd-supervised-tests PRIVATE -Wall -Wextra -Werror)
endif()
add_test(NAME ctd-supervised-tests COMMAND ctd-supervised-tests WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
