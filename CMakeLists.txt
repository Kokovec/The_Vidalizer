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
FetchContent_MakeAvailable(SDL3 imgui implot)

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

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
add_executable(vidalizer
  src/main.cpp
  src/ui/app.cpp
)
target_include_directories(vidalizer PRIVATE src)
target_compile_options(vidalizer PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(vidalizer PRIVATE imgui)
# Static-link the MinGW runtime so the exe runs without MSYS2 on PATH.
target_link_options(vidalizer PRIVATE -static-libgcc -static-libstdc++ -static)
# GUI subsystem in Release (no console window); keep the console in Debug for logs.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set_target_properties(vidalizer PROPERTIES WIN32_EXECUTABLE TRUE)
endif()
