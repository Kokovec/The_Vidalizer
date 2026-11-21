# The_Vidalizer

C++20 project, built with CMake + MSYS2 MinGW-w64 (g++ 14.2, `C:\msys64\mingw64\bin`).

## Build
```
cmake --preset mingw-debug
cmake --build --preset mingw-debug
ctest --preset mingw-debug                      # unit tests
build\debug\vidalizer.exe                       # GUI
build\debug\vidalizer-cli.exe [--realtime] [--log alarms.jsonl] [--quiet] [--events N] [-v|-vv] [--diag-log FILE] file.ts
```
Release: use the `mingw-release` preset (output in `build\release`).

## Layout
- `src/core/`: the analysis engine (`vidalizer_core` static lib). It must not depend on UI code.
  - `ts_framer`: byte stream → packets. Detects 188/204-byte packets; sync lock after 5 good sync bytes, sync loss after 2 bad.
  - `ts_packet`: header and adaptation field parsing, including PCR.
  - `section`: PSI section reassembly. `psi`: PAT/PMT parsing and CRC checks.
  - `pcr_clock`: stream time from the first PCR PID, extrapolated between PCRs. Used to time files read faster than real time.
  - `analyzer`: per-PID counters, bitrates, PSI state, TR 101 290 Priority 1 checks (1.1–1.6) and an event log. Single-threaded.
  - `file_input`: file reading, with optional pacing at the PCR rate.
  - `alarm_log`: writes alarm transitions to a JSON-lines file, one object per line, flushed after each line.
  - `log.h`: `coreLog()` returns the spdlog "core" logger. Log notable events only, never per packet.
- `src/app/logging.*` (`vidalizer_logging` lib): spdlog setup shared by the GUI and the CLI. It creates the `app` (default), `ui` and `core` loggers sharing these sinks: colored stderr, a rotating file (5 MB × 3) and an in-memory ring buffer for the GUI Log panel.
- `src/ui/`: ImGui app. Not yet connected to the core.
- `src/cli/`: `vidalizer-cli`, a headless report tool.
- `tests/`: doctest unit tests. `ts_builder.h` builds synthetic streams (PAT, PMT, PCR, nulls) to inject faults into.
- `src/main.cpp`: GUI entry point.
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

- TR 101 290 interpretation:
  - CC: one duplicate packet is allowed; packets without payload, PID 0x1FFF, and packets with the discontinuity_indicator set are exempt. CC state resets after a sync loss.
  - 1.3 and 1.5 use the PAT_error_2 and PMT_error_2 rules: a 0.5 s limit, wrong table_id on PID 0, and scrambling.
  - 1.6 watches the elementary-stream and PCR PIDs listed in the PMTs, with a 5 s timeout by default.
  - A timeout error repeats once per interval while the condition lasts. Sections with a bad CRC don't count as received; they're counted per PID for 2.2 later.
- Alarms: each error is an `ErrorEvent`. Alarms are tracked per indicator and PID, and their raise/clear changes are `AlarmEvent`s. Both are delivered through callbacks called synchronously inside `feed()`.
  - Condition alarms clear when the condition ends: sync regained, PAT or PMT received, or a packet seen on the missing PID.
  - One-off alarms (CC, sync byte, wrong table_id, scrambled PSI) clear after `alarmClearDelay` (default 1 s) with no repeat.
  - Plan: measurement outputs are layered on these callbacks: the JSON-lines log now, then SQLite history, a Prometheus endpoint, and syslog/SNMP.
- Diagnostic logging (spdlog v1.15.3, built with `SPDLOG_USE_STD_FORMAT`, so format strings are `std::format`):
  - It's separate from the TR 101 290 alarm log.
  - GUI: logs to `%LOCALAPPDATA%\The_Vidalizer\logs\vidalizer.log` at debug level. In Debug builds it also logs to the console. Shown in the Log panel.
  - CLI: logs to stderr at warn level by default (`-v` info, `-vv` debug, `--diag-log FILE`). The report goes to stdout.
  - Tests turn logging off in `tests/test_main.cpp`.
- Tests: synthetic streams for unit tests. For checks on real captures, generate files with ffmpeg (`C:\ffmpeg\bin`), using `-f mpegts -muxrate`, with `-program` for MPTS.

## Status
2026-11-20: The core engine, file input, CLI and unit tests are done. Priority 1 checks pass on ffmpeg-made SPTS and MPTS files, and a damaged file gets the right errors. Next: connect the core to the GUI (analysis on a worker thread, results shown in the panels), then the network inputs and the Priority 2 and 3 checks.
