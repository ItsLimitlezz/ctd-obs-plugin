# CTD Relay Feed source rules tests: C only, no libobs. Built from the plugin's CMakeLists (target ctd-relay-feed-tests, not part
# of "all") or on its own:
#   cmake -S test/relay-feed -B build-relay-feed-tests && cmake --build build-relay-feed-tests && ctest --test-dir
#   build-relay-feed-tests
cmake_minimum_required(VERSION 3.28...3.30)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(ctd-relay-feed-tests LANGUAGES C)
  enable_testing()
  set(_ctd_rf_exclude "")
else()
  set(_ctd_rf_exclude EXCLUDE_FROM_ALL)
endif()

set(_ctd_rf_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src/obs")

add_executable(ctd-relay-feed-tests ${_ctd_rf_exclude})
target_sources(ctd-relay-feed-tests PRIVATE relay-feed-test.c "${_ctd_rf_src}/relay-feed-core.c")
target_include_directories(ctd-relay-feed-tests PRIVATE "${_ctd_rf_src}")
if(MSVC)
  target_compile_definitions(ctd-relay-feed-tests PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ctd-relay-feed-tests PRIVATE /W3 /WX /utf-8)
else()
  target_compile_options(ctd-relay-feed-tests PRIVATE -Wall -Wextra -Werror)
endif()
add_test(NAME ctd-relay-feed-tests COMMAND ctd-relay-feed-tests)
