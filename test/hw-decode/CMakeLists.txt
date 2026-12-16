# CTD OBS F8 hardware decoding tests (docs/macos-gpu.md): src/engine/hw-decode.c against FFmpeg, no libobs. On its own:
#   cmake -S test/hw-decode -B build-hw-decode && cmake --build build-hw-decode
#   build-hw-decode/ctd-hw-decode-tests <clip>... [--expect-gpu]
# (the workflow hw-decode-tests.yaml makes the clips with the ffmpeg command line)
cmake_minimum_required(VERSION 3.28...3.30)
project(ctd-hw-decode-tests LANGUAGES C)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil)

set(_ctd_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
add_executable(ctd-hw-decode-tests hw-decode-test.c "${_ctd_src}/engine/hw-decode.c")
target_include_directories(ctd-hw-decode-tests PRIVATE "${_ctd_src}/engine")
target_link_libraries(ctd-hw-decode-tests PRIVATE PkgConfig::FFMPEG)
set_target_properties(ctd-hw-decode-tests PROPERTIES C_STANDARD 11)
if(NOT MSVC)
  target_compile_options(ctd-hw-decode-tests PRIVATE -Wall -Wextra)
endif()
