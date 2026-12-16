# CTD OBS F6 timecode sync tests (docs/timecode-sync.md): C only, no libobs, no FFmpeg. Built from the plugin's
# CMakeLists (target ctd-sync-tests, not part of "all") or on its own:
#   cmake -S test/sync -B build-sync-tests && cmake --build build-sync-tests && ctest --test-dir build-sync-tests
cmake_minimum_required(VERSION 3.28...3.30)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(ctd-sync-tests LANGUAGES C)
  enable_testing()
  set(_ctd_sync_exclude "")
else()
  set(_ctd_sync_exclude EXCLUDE_FROM_ALL)
endif()

set(_ctd_sync_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")

add_executable(ctd-sync-tests ${_ctd_sync_exclude})
target_sources(
  ctd-sync-tests
  PRIVATE
    sync-test.c
    "${_ctd_sync_src}/sync/sync-plan.c"
    "${_ctd_sync_src}/sync/relay-timing.c"
    "${_ctd_sync_src}/engine/sync-group.c"
    "${_ctd_sync_src}/engine/tc-text.c"
    "${_ctd_sync_src}/show/json.c"
    "${_ctd_sync_src}/show/show-fs.c"
)
target_include_directories(ctd-sync-tests PRIVATE "${_ctd_sync_src}/sync" "${_ctd_sync_src}/engine")
if(MSVC)
  target_compile_definitions(ctd-sync-tests PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ctd-sync-tests PRIVATE /W3 /WX /utf-8)
else()
  target_compile_options(ctd-sync-tests PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(ctd-sync-tests PRIVATE m)
endif()
add_test(NAME ctd-sync-tests COMMAND ctd-sync-tests)
