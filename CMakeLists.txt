cmake_minimum_required(VERSION 3.20)
project(The_Vidalizer VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Third-party dependencies
# ---------------------------------------------------------------------------
include(FetchContent)

# SDL3 is built from source as a static library so the build doesn't depend on
# the MSYS2 install and there's no DLL to ship.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(SDL3
  GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
  GIT_TAG        release-3.4.8
  GIT_SHALLOW    TRUE
)
FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG        v1.92.9b-docking
  GIT_SHALLOW    TRUE
)
FetchContent_Declare(implot
  GIT_REPOSITORY https://github.com/epezent/implot.git
  GIT_TAG        v1.1
  GIT_SHALLOW    TRUE
)
# spdlog uses std::format (C++20) instead of its bundled fmt library.
set(SPDLOG_USE_STD_FORMAT ON CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog.git
  GIT_TAG        v1.15.3
  GIT_SHALLOW    TRUE
)
# libsrt, built static. Encryption (passphrase) uses MSYS2's OpenSSL, linked
# statically so there's no DLL to ship.
set(ENABLE_APPS OFF CACHE BOOL "" FORCE)
set(ENABLE_SHARED OFF CACHE BOOL "" FORCE)
set(ENABLE_STATIC ON CACHE BOOL "" FORCE)
set(ENABLE_ENCRYPTION ON CACHE BOOL "" FORCE)
set(USE_ENCLIB openssl-evp CACHE STRING "" FORCE)
set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "" FORCE)
if(NOT OPENSSL_ROOT_DIR) # the toolchain prefix, e.g. C:/msys64/mingw64
  get_filename_component(_toolchain_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
  get_filename_component(OPENSSL_ROOT_DIR "${_toolchain_bin}/.." ABSOLUTE)
endif()
# Not the C++11 sync layer: it keeps the per-thread error in a `thread_local` object,
# and with MinGW's emulated TLS its destructor can run after the TLS block is freed
# (heap corruption when a thread that called libsrt exits). The POSIX layer uses a
# pthread key (winpthreads), whose destructor runs safely.
set(ENABLE_STDCXX_SYNC OFF CACHE BOOL "" FORCE)
set(ENABLE_UNITTESTS OFF CACHE BOOL "" FORCE)
set(ENABLE_BONDING OFF CACHE BOOL "" FORCE)
set(ENABLE_CXX_DEPS OFF CACHE BOOL "" FORCE)
# srt's cmake_minimum_required predates what CMake 4 still accepts.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_Declare(srt
  GIT_REPOSITORY https://github.com/Haivision/srt.git
  GIT_TAG        v1.5.4
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(SDL3 imgui implot spdlog srt)

# Dear ImGui + SDL3 backends + ImPlot, built as one static library.
add_library(imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_demo.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp
  ${implot_SOURCE_DIR}/implot.cpp
  ${implot_SOURCE_DIR}/implot_items.cpp
  ${implot_SOURCE_DIR}/implot_demo.cpp
)
target_include_directories(imgui SYSTEM PUBLIC
  ${imgui_SOURCE_DIR}
  ${imgui_SOURCE_DIR}/backends
  ${implot_SOURCE_DIR}
)
target_link_libraries(imgui PUBLIC SDL3::SDL3-static)

# Minimal static FFmpeg (video and audio decoders for the video window), built with its own
# configure script through MSYS2's bash. Always optimised, whatever the build type.
include(ExternalProject)
set(VID_MSYS_BASH "C:/msys64/usr/bin/bash.exe" CACHE FILEPATH "MSYS2 bash, used to build FFmpeg")
set(VID_FFMPEG_PREFIX "${CMAKE_BINARY_DIR}/ffmpeg")
cmake_host_system_information(RESULT _vid_cores QUERY NUMBER_OF_LOGICAL_CORES)
ExternalProject_Add(ffmpeg_ext
  GIT_REPOSITORY    https://github.com/FFmpeg/FFmpeg.git
  GIT_TAG           n7.1.1
  GIT_SHALLOW       TRUE
  GIT_PROGRESS      FALSE
  UPDATE_DISCONNECTED TRUE
  PREFIX            ${CMAKE_BINARY_DIR}/_deps/ffmpeg
  CONFIGURE_COMMAND ""
  BUILD_COMMAND     ${VID_MSYS_BASH} ${CMAKE_SOURCE_DIR}/cmake/build_ffmpeg.sh
                    <SOURCE_DIR> <BINARY_DIR> ${VID_FFMPEG_PREFIX} ${_vid_cores}
  INSTALL_COMMAND   ""
  BUILD_BYPRODUCTS  ${VID_FFMPEG_PREFIX}/lib/libavcodec.a
                    ${VID_FFMPEG_PREFIX}/lib/libswscale.a
                    ${VID_FFMPEG_PREFIX}/lib/libavutil.a
)
# Rebuild (and reconfigure, if its options changed) when the script changes.
ExternalProject_Add_StepDependencies(ffmpeg_ext build ${CMAKE_SOURCE_DIR}/cmake/build_ffmpeg.sh)
file(MAKE_DIRECTORY ${VID_FFMPEG_PREFIX}/include)
add_library(vid_ffmpeg INTERFACE)
add_dependencies(vid_ffmpeg ffmpeg_ext)
target_include_directories(vid_ffmpeg SYSTEM INTERFACE ${VID_FFMPEG_PREFIX}/include)
target_link_libraries(vid_ffmpeg INTERFACE
  ${VID_FFMPEG_PREFIX}/lib/libavcodec.a
  ${VID_FFMPEG_PREFIX}/lib/libswscale.a
  ${VID_FFMPEG_PREFIX}/lib/libavutil.a
)
if(WIN32)
  target_link_libraries(vid_ffmpeg INTERFACE bcrypt ole32 user32)
endif()
target_link_libraries(vid_ffmpeg INTERFACE m atomic)

# libsrt with its headers (srt doesn't export include directories) and the
# system libraries static OpenSSL needs.
add_library(vid_srt INTERFACE)
target_include_directories(vid_srt SYSTEM INTERFACE
  ${srt_SOURCE_DIR}/srtcore
  ${srt_SOURCE_DIR}/common
  ${srt_BINARY_DIR}
)
target_link_libraries(vid_srt INTERFACE srt_static)
if(WIN32)
  target_link_libraries(vid_srt INTERFACE crypt32 ws2_32 user32 advapi32)
endif()

function(vid_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  # Debug: bounds-checked std::span/vector/deque/string indexing in our code.
  target_compile_definitions(${target} PRIVATE $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>)
endfunction()

# Static-link the MinGW runtime so executables run without MSYS2 on PATH.
function(vid_static_runtime target)
  target_link_options(${target} PRIVATE -static-libgcc -static-libstdc++ -static)
endfunction()

# ---------------------------------------------------------------------------
# Analysis engine (no UI dependencies)
# ---------------------------------------------------------------------------
add_library(vidalizer_core STATIC
  src/core/alarm_log.cpp
  src/core/analyzer.cpp
  src/core/capture.cpp
  src/core/crc32.cpp
  src/core/describe.cpp
  src/core/file_input.cpp
  src/core/file_probe.cpp
  src/core/pcr_clock.cpp
  src/core/psi.cpp
  src/core/scte35.cpp
  src/core/section.cpp
  src/core/si.cpp
  src/core/ts_framer.cpp
  src/core/srt_input.cpp
  src/core/ts_packet.cpp
  src/core/udp_input.cpp
)
target_include_directories(vidalizer_core PUBLIC src)
target_link_libraries(vidalizer_core PUBLIC spdlog::spdlog PRIVATE vid_srt)
if(WIN32)
  target_link_libraries(vidalizer_core PUBLIC ws2_32 iphlpapi) # Winsock, adapter list
endif()
vid_warnings(vidalizer_core)

# ---------------------------------------------------------------------------
# Video decoding for the video window (FFmpeg; no UI code)
# ---------------------------------------------------------------------------
add_library(vidalizer_video STATIC
  src/video/audio_decoder.cpp
  src/video/audio_meter.cpp
  src/video/content.cpp
  src/video/ffmpeg_common.cpp
  src/video/jpeg_encoder.cpp
  src/video/video_decoder.cpp
)
target_include_directories(vidalizer_video PUBLIC src)
target_link_libraries(vidalizer_video PUBLIC vidalizer_core PRIVATE vid_ffmpeg)
vid_warnings(vidalizer_video)

# ---------------------------------------------------------------------------
# App layer shared by the GUI and the CLI: diagnostic logging setup and the
# threaded analysis session (no UI code)
# ---------------------------------------------------------------------------
add_library(vidalizer_app STATIC
  src/app/logging.cpp
  src/app/session.cpp
)
target_include_directories(vidalizer_app PUBLIC src)
target_link_libraries(vidalizer_app PUBLIC vidalizer_core vidalizer_video spdlog::spdlog)
target_compile_definitions(vidalizer_app PUBLIC
  VIDALIZER_VERSION="${PROJECT_VERSION}"
  VIDALIZER_BUILD_TYPE="$<CONFIG>"
)
vid_warnings(vidalizer_app)

# ---------------------------------------------------------------------------
# GUI application
# ---------------------------------------------------------------------------
add_executable(vidalizer
  src/main.cpp
  src/ui/app.cpp
  src/ui/panels.cpp
)
vid_warnings(vidalizer)
vid_static_runtime(vidalizer)
target_link_libraries(vidalizer PRIVATE vidalizer_core vidalizer_app vidalizer_video imgui)
# GUI subsystem in Release (no console window); keep the console in Debug for logs.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set_target_properties(vidalizer PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

# ---------------------------------------------------------------------------
# Command-line analyzer
# ---------------------------------------------------------------------------
add_executable(vidalizer-cli src/cli/main.cpp)
vid_warnings(vidalizer-cli)
vid_static_runtime(vidalizer-cli)
target_link_libraries(vidalizer-cli PRIVATE vidalizer_core vidalizer_app)

# ---------------------------------------------------------------------------
# Server: runs probes (one Session each) headless and serves them over HTTP and
# WebSocket for the web UI (src/server)
# ---------------------------------------------------------------------------
enable_language(C) # civetweb
# civetweb (MIT): HTTP + WebSocket server. Built here from its sources (its own
# CMake is skipped: SOURCE_SUBDIR doesn't exist), without TLS/CGI/Lua for now.
FetchContent_Declare(civetweb
  GIT_REPOSITORY https://github.com/civetweb/civetweb.git
  GIT_TAG        v1.16
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  vid-no-cmake
)
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(civetweb nlohmann_json)

add_library(vid_civetweb STATIC
  ${civetweb_SOURCE_DIR}/src/civetweb.c
  ${civetweb_SOURCE_DIR}/src/CivetServer.cpp
)
target_include_directories(vid_civetweb SYSTEM PUBLIC ${civetweb_SOURCE_DIR}/include)
target_compile_definitions(vid_civetweb PUBLIC USE_WEBSOCKET USE_IPV6 NO_SSL NO_CGI)
target_compile_options(vid_civetweb PRIVATE -w)
if(WIN32)
  target_link_libraries(vid_civetweb PUBLIC ws2_32)
endif()

add_library(vidalizer_server STATIC
  src/server/api.cpp
  src/server/json.cpp
  src/server/probes.cpp
  src/server/report.cpp
)
target_include_directories(vidalizer_server PUBLIC src)
target_link_libraries(vidalizer_server PUBLIC vidalizer_app vidalizer_core vidalizer_video nlohmann_json::nlohmann_json vid_civetweb)
vid_warnings(vidalizer_server)

add_executable(vidalizer-server src/server/main.cpp)
vid_warnings(vidalizer-server)
vid_static_runtime(vidalizer-server)
target_link_libraries(vidalizer-server PRIVATE vidalizer_server)
target_compile_definitions(vidalizer-server PRIVATE VIDALIZER_WEB_DIR="${CMAKE_SOURCE_DIR}/web")

# ---------------------------------------------------------------------------
# Unit tests
# ---------------------------------------------------------------------------
option(VIDALIZER_BUILD_TESTS "Build unit tests" ON)
if(VIDALIZER_BUILD_TESTS)
  set(DOCTEST_NO_INSTALL ON CACHE BOOL "" FORCE)
  FetchContent_Declare(doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG        v2.5.2
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(doctest)

  enable_testing()
  add_executable(vidalizer_tests
    tests/test_alarms.cpp
    tests/test_capture.cpp
    tests/test_logging.cpp
    tests/test_main.cpp
    tests/test_parsing.cpp
    tests/test_pes.cpp
    tests/test_priority2.cpp
    tests/test_priority3.cpp
    tests/test_server.cpp
    tests/test_session.cpp
    tests/test_si.cpp
    tests/test_srt.cpp
    tests/test_timebase.cpp
    tests/test_tr101290.cpp
    tests/test_udp.cpp
    tests/test_audio.cpp
    tests/test_content.cpp
    tests/test_scte35.cpp
    tests/test_video.cpp
  )
  vid_warnings(vidalizer_tests)
  # Tests use designated initializers that intentionally omit fields.
  target_compile_options(vidalizer_tests PRIVATE -Wno-missing-field-initializers)
  vid_static_runtime(vidalizer_tests)
  target_link_libraries(vidalizer_tests PRIVATE vidalizer_core vidalizer_app vidalizer_video vidalizer_server vid_srt doctest::doctest)
  target_compile_definitions(vidalizer_tests PRIVATE VIDALIZER_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data")
  add_test(NAME vidalizer_tests COMMAND vidalizer_tests)
endif()
