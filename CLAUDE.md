# The_Vidalizer

C++20 project, built with CMake + MSYS2 MinGW-w64 (g++ 14.2, `C:\msys64\mingw64\bin`).

## Build
```
cmake --preset mingw-debug
cmake --build --preset mingw-debug
build\debug\vidalizer.exe
```
Release: use the `mingw-release` preset (output in `build\release`).

## Layout
- `src/` — sources (entry point `src/main.cpp`)
- `CMakePresets.json` — configure/build presets (used by the VS Code CMake Tools extension)
- `.vscode/launch.json` — gdb debug config

## Purpose
Streaming video analyzer with a GUI:
- Reads MPEG-TS, both SPTS and MPTS.
- Shows ETSI TR 101 290 measurements (Priority 1, 2 and 3 checks).
- Shows stream metrics and analytics (bitrates, PIDs, PSI/SI tables, PCR, and so on).
- Inputs (all required):
  - TS file: 188- or 204-byte packets, with optional real-time pacing.
  - UDP and RTP: unicast and multicast, IGMP join, choice of network interface.
  - SRT via libsrt: caller and listener modes.
  - HTTP: TS pulled over HTTP, and HLS segments.

## Decisions
- UI: Dear ImGui (docking branch) + SDL3, using the SDL_Renderer backend, with ImPlot for graphs. These were chosen over a web UI for density and live-update speed. Keep the analysis engine free of UI code so a web or remote front end can be added later.
- Dependencies: SDL3, ImGui and ImPlot are fetched with CMake FetchContent and pinned in `CMakeLists.txt`. SDL3 is built static from source, because the SDL3 in this machine's MSYS2 is a broken, unowned leftover. Don't use `find_package(SDL3)`.
- The exe statically links the MinGW runtime. Release builds use the Windows GUI subsystem (no console window).
- The UI shell is in `src/ui/app.{h,cpp}`, with placeholder dock panels: Input, Overview, TR 101 290, PIDs, Bitrate. The docking layout is saved to `vidalizer_layout.ini` in the working directory.

## Status
2026-11-20: The GUI shell builds and runs. No TS parsing or input code exists yet.
