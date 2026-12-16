# Properties schema serialiser, path sandbox and filter tests (GetPropertiesSchema, ListDirectory): C only, no libobs.
# Built from the plugin's CMakeLists (target ctd-props-schema-tests, not part of "all") or on its own:
#   cmake -S test/props-schema -B build-props-schema-tests && cmake --build build-props-schema-tests && ctest --test-dir
#   build-props-schema-tests
cmake_minimum_required(VERSION 3.28...3.30)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(ctd-props-schema-tests LANGUAGES C)
  enable_testing()
  set(_ctd_ps_exclude "")
else()
  set(_ctd_ps_exclude EXCLUDE_FROM_ALL)
endif()

set(_ctd_ps_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src/obs")

add_executable(ctd-props-schema-tests ${_ctd_ps_exclude})
target_sources(ctd-props-schema-tests PRIVATE props-schema-test.c "${_ctd_ps_src}/props-json.c")
target_include_directories(ctd-props-schema-tests PRIVATE "${_ctd_ps_src}")
if(MSVC)
  target_compile_definitions(ctd-props-schema-tests PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ctd-props-schema-tests PRIVATE /W3 /WX /utf-8)
else()
  target_compile_options(ctd-props-schema-tests PRIVATE -Wall -Wextra -Werror)
endif()
add_test(NAME ctd-props-schema-tests COMMAND ctd-props-schema-tests)
