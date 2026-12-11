# OBS uplink tests (CTD Relay API §12.3, docs/obs-uplink.md): C only, no libobs. Built from the plugin's CMakeLists
# (targets not part of "all") or on their own:
#   cmake -S test/uplink -B build-uplink-tests && cmake --build build-uplink-tests && ctest --test-dir build-uplink-tests
# The end-to-end test (ctd-uplink-e2e, against a stand-in CTD Relay and a stand-in OBS) needs libcurl and runs from
# e2e/uplink-e2e.sh.
cmake_minimum_required(VERSION 3.28...3.30)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(ctd-uplink-tests LANGUAGES C)
  enable_testing()
  set(_ctd_ul_exclude "")
else()
  set(_ctd_ul_exclude EXCLUDE_FROM_ALL)
endif()

set(_ctd_ul_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
set(
  _ctd_ul_core
  "${_ctd_ul_src}/uplink/ws-core.c"
  "${_ctd_ul_src}/uplink/uplink-core.c"
  "${_ctd_ul_src}/show/json.c"
  "${_ctd_ul_src}/show/sha256.c"
  "${_ctd_ul_src}/show/show-fs.c"
)

function(_ctd_ul_flags target)
  target_include_directories(${target} PRIVATE "${_ctd_ul_src}/uplink")
  if(MSVC)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
    target_compile_options(${target} PRIVATE /W3 /WX /utf-8)
    target_link_libraries(${target} PRIVATE bcrypt)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
    if(NOT APPLE)
      target_link_libraries(${target} PRIVATE m)
    endif()
  endif()
endfunction()

add_executable(ctd-uplink-tests ${_ctd_ul_exclude})
target_sources(ctd-uplink-tests PRIVATE uplink-test.c ${_ctd_ul_core})
_ctd_ul_flags(ctd-uplink-tests)
add_test(NAME ctd-uplink-tests COMMAND ctd-uplink-tests)

find_package(CURL QUIET)
find_package(Threads QUIET)
if(CURL_FOUND AND Threads_FOUND AND NOT WIN32)
  add_executable(ctd-uplink-e2e EXCLUDE_FROM_ALL)
  target_sources(ctd-uplink-e2e PRIVATE e2e/uplink-e2e.c "${_ctd_ul_src}/uplink/uplink-engine.c" ${_ctd_ul_core})
  _ctd_ul_flags(ctd-uplink-e2e)
  target_link_libraries(ctd-uplink-e2e PRIVATE CURL::libcurl Threads::Threads)
endif()
