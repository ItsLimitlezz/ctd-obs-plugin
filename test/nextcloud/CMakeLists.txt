# Nextcloud upload tests: C only, no libobs. Built from the plugin's CMakeLists (targets not part of "all") or on their
# own:
#   cmake -S test/nextcloud -B build-nextcloud-tests && cmake --build build-nextcloud-tests && ctest --test-dir
#   build-nextcloud-tests
# The end-to-end test (nc-e2e, against a Nextcloud stand-in) needs libcurl and runs from e2e/nc-e2e.sh.
cmake_minimum_required(VERSION 3.28...3.30)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(ctd-nextcloud-tests LANGUAGES C)
  enable_testing()
  set(_ctd_nc_exclude "")
else()
  set(_ctd_nc_exclude EXCLUDE_FROM_ALL)
endif()

set(_ctd_nc_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")

add_executable(ctd-nextcloud-tests ${_ctd_nc_exclude})
target_sources(
  ctd-nextcloud-tests
  PRIVATE
    nc-core-test.c
    "${_ctd_nc_src}/nextcloud/nc-core.c"
    "${_ctd_nc_src}/show/json.c"
    "${_ctd_nc_src}/show/show-fs.c"
)
target_include_directories(ctd-nextcloud-tests PRIVATE "${_ctd_nc_src}/nextcloud")
if(MSVC)
  target_compile_definitions(ctd-nextcloud-tests PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  target_compile_options(ctd-nextcloud-tests PRIVATE /W3 /WX /utf-8)
  target_link_libraries(ctd-nextcloud-tests PRIVATE bcrypt)
else()
  target_compile_options(ctd-nextcloud-tests PRIVATE -Wall -Wextra -Werror)
  if(NOT APPLE)
    target_link_libraries(ctd-nextcloud-tests PRIVATE m)
  endif()
endif()
add_test(NAME ctd-nextcloud-tests COMMAND ctd-nextcloud-tests)

find_package(CURL QUIET)
if(CURL_FOUND)
  add_executable(ctd-nextcloud-e2e EXCLUDE_FROM_ALL)
  target_sources(
    ctd-nextcloud-e2e
    PRIVATE
      e2e/nc-e2e.c
      "${_ctd_nc_src}/nextcloud/nc-core.c"
      "${_ctd_nc_src}/nextcloud/nc-client.c"
      "${_ctd_nc_src}/show/json.c"
      "${_ctd_nc_src}/show/sha256.c"
      "${_ctd_nc_src}/show/show-fs.c"
  )
  target_include_directories(ctd-nextcloud-e2e PRIVATE "${_ctd_nc_src}/nextcloud")
  target_link_libraries(ctd-nextcloud-e2e PRIVATE CURL::libcurl)
  if(NOT MSVC)
    target_compile_options(ctd-nextcloud-e2e PRIVATE -Wall -Wextra -Werror)
    if(NOT APPLE)
      target_link_libraries(ctd-nextcloud-e2e PRIVATE m)
    endif()
  endif()
endif()

# Quitting while recording and uploading (shutdown/nc-shutdown-test.sh): the real uploader (nextcloud.c) in a real
# libobs, against the stand-in. Linux only, on its own (not from the plugin's build), with libobs and libcurl (dev).
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CURL_FOUND)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(CTD_NC_LIBOBS QUIET IMPORTED_TARGET libobs)
  endif()
  if(CTD_NC_LIBOBS_FOUND)
    add_executable(ctd-nextcloud-shutdown-test EXCLUDE_FROM_ALL)
    target_sources(
      ctd-nextcloud-shutdown-test
      PRIVATE
        shutdown/nc-shutdown-test.c
        "${_ctd_nc_src}/nextcloud/nextcloud.c"
        "${_ctd_nc_src}/nextcloud/nc-core.c"
        "${_ctd_nc_src}/nextcloud/nc-client.c"
        "${_ctd_nc_src}/nextcloud/nc-keychain.c"
        "${_ctd_nc_src}/show/json.c"
        "${_ctd_nc_src}/show/sha256.c"
        "${_ctd_nc_src}/show/show-fs.c"
    )
    target_include_directories(ctd-nextcloud-shutdown-test PRIVATE "${_ctd_nc_src}/nextcloud")
    target_link_libraries(ctd-nextcloud-shutdown-test PRIVATE PkgConfig::CTD_NC_LIBOBS CURL::libcurl m pthread)
    target_compile_options(ctd-nextcloud-shutdown-test PRIVATE -Wall -Wextra -Werror)
  endif()
endif()
