# The_Vidalizer

C++20 project, built with CMake + MSYS2 MinGW-w64 (g++ 14.2, `C:\msys64\mingw64\bin`).

## Build
```
cmake --preset mingw-debug
cmake --build --preset mingw-debug
ctest --preset mingw-debug                      # unit tests
build\debug\vidalizer.exe [--realtime] [file.ts | udp://... | srt://...]  # GUI (--realtime: pace a file, play its audio)
build\debug\vidalizer-cli.exe [options] file.ts | udp://[src@]addr:port[?iface=IP&encap=auto|udp|rtp] | rtp://... | srt://...
#   srt://host:port (caller) | srt://[bind_ip]:port (listener)
#     [?mode=caller|listener&streamid=&passphrase=&pbkeylen=16|24|32&latency=MS&adapter=IP&timeout=MS]
#   options: --realtime --bitrate BPS --duration S --log alarms.jsonl --capture DIR --p3 auto|on|off (--no-p3 = off) --quiet --events N --interfaces -v|-vv --diag-log FILE
build\debug\vidalizer-server.exe [--listen 127.0.0.1:8080] [--web DIR] [--probe NAME=SOURCE]... [--realtime] [--capture] [-vv]
#   headless probes + HTTP/WebSocket API for the web UI; open http://127.0.0.1:8080/
cd web; npm install; npm run build   # web UI -> web/dist, which the server serves
npm run dev     # Vite on :5173 with live reload, forwarding /api and /ws to the server (VIDALIZER_SERVER, default 127.0.0.1:8080)
npm test        # logic tests (node --test, plain TS); npm run check: svelte-check
```
Release: use the `mingw-release` preset (output in `build\release`).
The first build of each preset also builds FFmpeg (a few minutes); it needs MSYS2's `make`, `nasm` (`mingw-w64-x86_64-nasm`) and `diffutils`.

## Layout
- `src/core/`: the analysis engine (`vidalizer_core` static lib). It must not depend on UI code.
  - `ts_framer`: byte stream → packets. Detects 188/204-byte packets; sync lock after 5 good sync bytes, sync loss after 2 bad. A packet with a single bad sync byte while locked is still delivered (only its first byte is damaged), so it doesn't also cause a CC error.
  - `ts_packet`: header and adaptation field parsing, including PCR.
  - `section`: PSI section reassembly. `psi`: PAT/PMT/SDT parsing and CRC checks; `audioCoding()` (from the stream_type, or for PES private data 0x06 from its descriptors: AC-3 0x6A, E-AC-3 0x7A, DTS 0x7B, AAC 0x7C, AC-4, or a registration); `dvbTextToUtf8` (EN 300 468 Annex A: default table as Latin-1, ISO 8859 selectors with 8859-5 Cyrillic mapped, UTF-8, UCS-2; control codes dropped); `serviceTypeName`.
  - `pcr_clock`: stream time from the first PCR PID, extrapolated between PCRs from the last interval's packet rate. Used to time files read faster than real time. The extrapolation stops where the next PCR is due (one interval on), because in VBR streams (ffmpeg's default) the rate swings 50x between intervals and once ran the clock ahead into false PAT/PMT errors. If the PCR is over 1 s overdue (`kLatePcr`) the clock runs on, so a stopped PCR still lets timeouts fire. A discontinuity_indicator rebases the clock; a flagged forward step under 1 s (lost or spliced data: the ATSC capture 479.ts flags hundreds) is time that passed, but jumping the clock would fake PAT/PMT gaps (the packets before it were held near the last PCR), so only `elapsed()` (`Analyzer::elapsed()`, `Snapshot::elapsed`: the duration and average bitrates) follows the PCR there.
  - `analyzer`: per-PID counters, bitrates, PSI state, TR 101 290 Priority 1 (1.1–1.6), 2 (2.1–2.6) and 3 (3.1, 3.2, 3.4a, 3.5–3.8) checks, PES checks (not TR 101 290; "priority" `kPesChecks` = 4) and an event log. Single-threaded. `PidStats` also holds PCR stats (max interval, accuracy, constant-rate flag). `services()`: names/providers/types from the SDT actual (PID 0x0011, table 0x42), whether or not Priority 3 is on.
  - `file_input`: file reading, with optional pacing at the PCR rate.
  - `file_probe`: scans the start of a file (up to 64 MB) before analysis: PCR present? TDT/TOT UTC times. `chooseFileTimeBase()` picks the clock: a given bitrate, else PCR, else `ClockSource::PacketRate` at the packet rate between the first and last TDT/TOT (>= 5 s apart; 1 s resolution), else none (stream time stays 0, reported as "none"). Data-only streams (MPE, carousels) often have no PCR.
  - `udp_input`: UDP/RTP input (IPv4) using Winsock, with POSIX branches kept. It provides:
    - URL parsing
    - unicast, multicast and SSM (IP_ADD_SOURCE_MEMBERSHIP) joins on a chosen interface
    - auto-detection of UDP versus RTP
    - RTP header parsing and sequence tracking (lost, out of order, duplicates, restarts)
    - `UdpStats` (sender, datagrams, gaps between datagrams)
    - `listIpv4Interfaces()`
    - `run()` calls back per datagram, and on idle every 100 ms.
  - `srt_input`: SRT input (libsrt, live mode, IPv4). It provides:
    - URL parsing (`parseSrtUrl`, `toUrl` masks the passphrase unless asked)
    - caller mode, which reconnects every 1 s after a failure or disconnect
    - listener mode, one caller at a time; others are rejected with `SRT_REJX_OVERLOAD`
    - passphrase (AES-128/192/256) and stream ID
    - `SrtStats` (state, peer, connections, last error, key state, libsrt loss/retransmit/drop counters summed over connections, RTT, latency, buffer)
    - `run()`: non-blocking sockets with `srt_epoll_uwait`, 100 ms idle callbacks while connected or not.
    - libsrt is started once per process (`srt_cleanup` doesn't nest reliably). Its log goes to the core logger at debug level.
  - `capture`: `ErrorCapture` keeps a ring of recent packets and, on each alarm raised, writes a .ts clip from 2 s before to 2 s after (`CaptureOptions`). Alarms raised during a clip join it. The clip starts at the last video key frame (random_access_indicator on a video PID, via `setVideoPidFilter`) up to 8 s before the pre-roll, so its video decodes. `advance()` ends a clip when a live input stalls; `finish()` writes a partial clip at end of input. At most 100 clips per session. The same alarm (indicator + PID) isn't captured again within `sameAlarmHoldOff` (60 s of stream time; joining a clip counts as captured), so a recurring fault (e.g. PAT every 0.6 s) doesn't use up the clips; skipped raises are counted (`heldOff()`), logged once per alarm.
  - `si`: NIT parsing (network name; delivery system descriptors summarised: terrestrial 0x5A, satellite 0x43, cable 0x44) and INT parsing (EN 301 192 IP/MAC Notification Table: platform name/provider, target IPv4/IPv6/MAC descriptors, IP/MAC_stream_location, time_slice_fec_identifier). The analyzer keeps `network()` from the NIT actual and `ipMacTables()` from PIDs the PMTs mark with data_broadcast_id 0x000B (a bad CRC there is counted per PID but isn't 2.2). Shown in the Overview (Network/Delivery rows, IP line per program, INT table) and the CLI report.
  - `alarm_log`: writes alarm transitions to a JSON-lines file, one object per line, flushed after each line.
  - `log.h`: `coreLog()` returns the spdlog "core" logger. Log notable events only, never per packet.
  - `describe`: `describePid()`, a short label for a PID ("PMT 1", "H.264/AVC (prog 1)"); data streams are named from the PMT's data_broadcast_id_descriptor ("MPE (User private 0x90)", `describeStream`), private streams from their descriptors (AIT, teletext, DVB subtitles, AC-3/E-AC-3/DTS/AAC/AC-4, SCTE-35 cue, registrations such as KLVA); reserved DVB PIDs 0x0002-0x001F and unreferenced ISDB ones (BIT 0x0024, L-EIT 0x0027, IIP 0x1FF0, ...) by name; with the services map, program references carry the service name (`programLabel`: prog 1 "News").
- `src/video/` (`vidalizer_video` lib, FFmpeg, no UI code):
  - `video_decoder`: `VideoDecoder` decodes one PID (MPEG-1/2, H.264, HEVC) on its own thread: PES reassembly, `av_parser`, frame-threaded decoding, conversion to 8-bit 4:2:0 when needed. `pushPacket()` is cheap (queue, 32 MB; on overflow it drops the backlog and resyncs). Decoded pictures wait in a queue (90 pictures / 256 MB, oldest dropped): `takePicture()` gives the newest, or with a clock (the PTS being heard) the latest whose PTS is reached (no PTS, or > 5 s from the clock: at once), skipping earlier ones (`skipped`). Pictures without a PTS get the previous one's plus a frame. `endOfStream()` drains the last pictures (frame threading holds several); it drops the last, unterminated PES, which may be cut mid-frame (capture clips are), rather than show a half picture as damaged. FFmpeg's log goes to the core logger at debug, at most 10 lines/s (`ffmpeg_common`).
  - `audio_decoder`: `AudioDecoder` decodes one audio PID (MPEG-1/2 audio, AAC ADTS and LATM, AC-3, E-AC-3; not DTS/AC-4) on its own thread into interleaved float `AudioChunk`s with their PTS (frames after the first in a PES: extrapolated). PES with a length are decoded as soon as complete. Chunks nobody takes are dropped beyond 2 s.
- `src/app/` (`vidalizer_app` lib, no UI code):
  - `logging`: spdlog setup shared by the GUI and the CLI. It creates the `app` (default), `ui` and `core` loggers sharing these sinks: colored stderr, a rotating file (5 MB × 3) and an in-memory ring buffer for the GUI Log panel.
  - `session`: runs the input (`startFile`, `startUdp`, `startSrt`) and analyzer on a worker thread. `Snapshot::network` holds the `UdpStats` for UDP/RTP inputs, `Snapshot::srt` the `SrtStats`. A mutex guards the analyzer: the worker holds it per chunk; the UI takes a `Snapshot` copy (including `services`) and drains the queued alarm events, every `ErrorEvent` (`drainErrors`, capped at 100k pending), per-second `BitrateSample`s and `CaptureClip`s. `setCapture()` applies to the next start. `setPacketTap()` gets every packet with its PMT stream_type (a PID table rebuilt when `Analyzer::psiVersion()` changes); the GUI feeds the video decoder from it.
- `src/ui/` (GUI):
  - `app.cpp`: window, main loop, default dock layout (DockBuilder), menus, file dialog and drag-and-drop.
  - `panels.cpp`: the Input, Overview, TR 101 290, PIDs, Alarms, Bitrate, Log, Video and Captures panels. Alarms has tabs: "All errors" (every occurrence, as runs: one row per indicator + PID with first/last time, count and latest detail until that alarm clears, red while active; at most 50k rows, filter by indicator; errors are drained before alarms, then applied merged by time) and "Alarm history" (raise/clear). Overview shows service names/providers/types; per-stream rates are the last second while running and the whole-analysis average afterwards (bursty PIDs, e.g. DVB-H time slicing, are often silent in any one second); PIDs has Bitrate (last second) and Average columns. The CLI PID table shows averages.
  - `ui_util.h`: formatting helpers and UTF-8 path conversion.
  - Panels redraw from a snapshot refreshed at 10 Hz and never touch the analyzer directly.
- `src/cli/`: `vidalizer-cli`, a headless report tool.
- `web/`: the web UI (Svelte 5 runes + TypeScript + Vite; no UI framework kit, own CSS with dark/light tokens in `app.css`). Node is only a build tool; `web/dist` and `node_modules` aren't committed.
  - `lib/types.ts` mirrors the server's JSON; `lib/state.svelte.ts` is the client state (`store`): WebSocket with reconnect, probe list, selected probe (in the URL: `#probe=ID` or `?probe=ID`). Selecting subscribes and loads the buffered history over REST; live events wait until it's in, then join, deduplicated by seq; a new `run` reloads the view.
  - `lib/runs.ts` (`ErrorRuns`, plain TS so `node --test` runs it): the GUI's error runs. Errors and alarms are applied merged by time (`addEvents`; an error before an alarm at the same time): applying a whole history as errors-then-alarms put every later error into the first run.
  - `lib/bitrates.ts` (`BitrateHistory`, plain TS): the 1 s samples as aligned columns for uPlot (times, total, per PID with nulls), last hour, `topPids()`. The store mutates it and bumps `bitrateVersion`.
  - Components: `ProbeList` (status dot, start/stop/restart/remove, add form), `Overview`, `Tr101290` (same colours and n/a rules as the GUI), and a tabbed bottom panel (tab remembered in localStorage, or `?tab=alarms|pids|bitrate|captures`): `Alarms` (active, all errors as runs, alarm history; newest first), `Pids` (sortable: bitrate, average, share, packets, CC/TEI/scrambled/CRC), `Bitrate` (uPlot, updated with `setData` outside Svelte's rendering; total or the 8 busiest PIDs; drag to zoom), `Captures` (the probe's clips, alarms summarised as "2.1 ×23"; files stay on the server, "copy path").
  - `VirtualTable` (generic, snippets for head and rows): draws only the rows in view, with spacer rows (fixed row height, striping by index, a `td.fill` column takes the rest and ellipsizes). Used for every long list instead of a library.
  - Check it headless without screenshots: `msedge --headless --dump-dom --virtual-time-budget=6000 "http://127.0.0.1:8080/?probe=1"` (the dump drops `#` fragments; use a fresh `--user-data-dir`).
- `src/server/` (`vidalizer_server` lib + `vidalizer-server`): runs many probes headless and serves them to the web UI.
  - `probes`: `ProbeManager`, one `app::Session` per probe (`ProbeConfig`: name, source = file path or udp/rtp/srt URL, realtime, priority3, capture/dir, autostart). Ids are decimal strings. A pump thread (10 Hz) drains each session (errors before alarms) into per-probe buffers with sequence numbers (alarms 2k, errors 20k, bitrates 1 h, clips 200), under the probe's lock; a (re)start is a new `run`: buffers cleared, seq keeps counting. Start failures stay on the probe (`startError`, state Failed).
  - `json`: JSON views (times in seconds, PIDs as numbers, indicators by id "1.1"); the snapshot's `indicators` array follows `indicatorTable()` order.
  - `api`: civetweb HTTP + WebSocket (routes listed in `api.h`): REST under `/api` (CORS open for the Vite dev server), `/ws` pushes the probe list at 1 Hz, and to subscribers a probe's snapshot at 5 Hz and its events as pumped. Serves `--web` (default `web/dist` in the source tree, else `web` next to the exe) as static files with `static_file_max_age` 0 (civetweb's default hour kept an old `index.html` pointing at an old build), or a built-in status page at `/` (list + add probe) when it's missing. Listens on 127.0.0.1 by default (no auth yet). Stop the pump before the API (it writes to WebSocket clients). A slow WebSocket client can stall the pump (writes block): to fix with per-client queues.
- `tests/`: doctest unit tests. `ts_builder.h` builds synthetic streams (PAT, PMT, PCR, nulls) to inject faults into.
- `src/main.cpp`: GUI entry point.
- `CMakePresets.json` — configure/build presets (used by the VS Code CMake Tools extension)
- `.vscode/launch.json` — gdb debug config

## Purpose
Streaming video analyzer with a GUI:
- Reads MPEG-TS, both SPTS and MPTS.
- Shows ETSI TR 101 290 measurements (Priority 1, 2 and 3 checks; all done except 3.3, 3.9, 3.10).
- Shows stream metrics and analytics (bitrates, PIDs, PSI/SI tables, PCR, and so on).
- Inputs (all required):
  - TS file: 188- or 204-byte packets, with optional real-time pacing.
  - UDP and RTP: unicast and multicast, IGMP join, choice of network interface.
  - SRT via libsrt: caller and listener modes.
  - HTTP: TS pulled over HTTP, and HLS segments.

## Decisions
- UI: Dear ImGui (docking branch) + SDL3, using the SDL_Renderer backend, with ImPlot for graphs. These were chosen over a web UI for density and live-update speed. Keep the analysis engine free of UI code so a web or remote front end can be added later.
- Web UI (decided 2026-11-23): Svelte 5 + TypeScript + Vite, served by `vidalizer-server`, so many probes can be watched from any browser (browsers can't receive raw UDP/SRT, so the engine is a server). The ImGui GUI stays until the web UI covers it.
- Dependencies: SDL3, ImGui, ImPlot, spdlog, libsrt, civetweb (v1.16, MIT; built from its sources as `vid_civetweb` with websockets, without TLS/CGI; Mongoose was rejected for its GPL) and nlohmann/json (v3.11.3) are fetched with CMake FetchContent and pinned in `CMakeLists.txt`. SDL3 is built static from source, because the SDL3 in this machine's MSYS2 is a broken, unowned leftover. Don't use `find_package(SDL3)`.
  - libsrt is built with `ENABLE_STDCXX_SYNC=OFF` (POSIX sync layer on winpthreads): the C++11 layer's `thread_local` error object, with MinGW's emulated TLS, was destroyed after its storage was freed when a thread that called libsrt exited (heap corruption).
  - libsrt v1.5.4 is built static (`srt_static`, wrapped by the `vid_srt` interface target, which adds its include dirs and the Windows libraries OpenSSL needs). Encryption uses MSYS2's OpenSSL 3, linked statically (`OPENSSL_ROOT_DIR` is derived from the compiler path). `CMAKE_POLICY_VERSION_MINIMUM 3.5` is needed for srt with CMake 4.
  - FFmpeg n7.1.1 is built with ExternalProject running `cmake/build_ffmpeg.sh` in MSYS2 bash (`VID_MSYS_BASH`): static, LGPL (no `--enable-gpl`), only avcodec (h264, hevc, mpeg1/2video, mp1/2/3float, aac, aac_latm, ac3, eac3 decoders and their parsers), swscale and avutil, always optimised. Installed to `build/<preset>/ffmpeg`, used through the `vid_ffmpeg` interface target. The script reconfigures when its option list changes, and the build step reruns when the script changes. `.gitattributes` keeps `*.sh` LF. Linking FFmpeg statically means LGPL obligations if the app is distributed (allow relinking).
- Debug builds define `_GLIBCXX_ASSERTIONS` for our targets (`vid_warnings`): bounds-checked span/vector/deque indexing.
- The exe statically links the MinGW runtime. Release builds use the Windows GUI subsystem (no console window).
- GUI:
  - The docking layout is saved to `vidalizer_layout.ini` in the working directory. If none is saved, or on View → Reset layout, the default layout is built.
    - The ini has a `[Vidalizer][Layout] Version=N` section. When the default layout changes (panels added or moved), bump `App::kLayoutVersion` so older saved layouts are rebuilt once.
    - A panel with no saved place docks beside a related one (`dockNewWindows()`, list `kPlaces`) instead of floating; add new panels there.
  - A file can be opened by passing it as a command-line argument (`vidalizer.exe file.ts`), dropping it on the window, using File → Open (Ctrl+O), or typing its path in the Input panel.
  - The initial window size is limited to 90% of the usable display area.
  - Run again: each successful start is remembered (`LastRun`: source, settings, whether capture was on). F5, File → Run again / Restart analysis, and the Input panel's Restart button (while running) start it over with fresh counters, even if the fields were edited since. The main button reads "Analyze again"/"Receive again" when the fields match the last run.
  - Video window: the packet tap starts the decoder on the analysis thread (so a file read in milliseconds still shows video): in Auto on the first video PID to appear, else on the chosen PID. The panel can pick another PID; a re-run of the same source (a file: same path, whatever the pacing) keeps the choice. The UI thread stops a chosen PID only once all PMTs are known (its snapshot lags the input; stopping earlier fought the tap). Pictures go to an `SDL_PIXELFORMAT_IYUV` texture with a BT.601/709 limited/full colourspace, so the GPU converts. Without audio it shows the newest decoded picture.
  - Audio (Video window: PID combo Auto/Off/PID, Mute, volume): plays only for real-time inputs (a paced file, `--realtime`, or a network input; `audioAllowed_`, fixed at the start). Auto: the first decodable audio stream of the video's program. Decoded chunks go to an SDL3 audio stream (F32 at the stream's rate and channels; SDL converts to the device), opened lazily (`SDL_InitSubSystem(AUDIO)`; a failure is shown, not fatal). It starts after 0.2 s is queued and pauses to rebuffer when it runs dry. The audio clock is the PTS after the last sample queued minus what's still queued; pictures are shown by it (A/V sync). The input's clock and the sound card's differ (ffmpeg `-re` ran ~4% fast), so the playback rate is nudged (`SDL_SetAudioStreamFrequencyRatio`, ±5%) to keep ~0.3 s queued; over 1.5 s queued is dropped. Mute is gain 0, so the clock keeps running. A re-run of the same source keeps the audio choice. A red border marks a picture the decoder concealed errors in. Files read at full speed show only some pictures; real-time pacing plays them.
  - Captures panel: on/off (applies to the next analysis), folder (default `%LOCALAPPDATA%\The_Vidalizer\captures`), list of clips with Play (analyzes the clip in real time, with capture off for that run). Clips whose files are deleted or moved outside the app drop off the list (checked once a second). A file inside the captures folder is never captured from, however it's opened (`isInCaptureDir`). Analyzing the same file again (same path, with or without real-time pacing) when its clips already went to the current captures folder doesn't capture again (`LastRun::capturedInto`); a live input is captured again (new content). The panel says why a run isn't capturing and how many repeats were skipped. Session polling continues while the window is minimized.
  - Paths from SDL and ImGui are UTF-8, so convert them with `pathFromUtf8`; never pass them to `std::filesystem::path(std::string)`.

- Time base: files use PCR; without PCR, the TDT/TOT-derived packet rate (`file_probe`), or `--bitrate`. Network inputs use arrival time. The Session snapshot and CLI report say which (`Snapshot::timeBase`); the GUI shows it in Overview (amber when there is none).

- Network inputs:
  - They use `ClockSource::Arrival`, measured from when receiving started. On idle, `Analyzer::advance()` keeps the timeouts and bitrates running, so a stream that stops raises PAT/PMT/PID alarms.
  - A `udp://` URL auto-detects the encapsulation; `rtp://` forces RTP. A leading `@` with no source (VLC style) is accepted.
  - On Windows, a multicast socket binds to the interface address (or any), then joins; it can't bind to the group address. Multicast sockets use SO_REUSEADDR so other receivers can share the group. The receive buffer is 8 MB.
  - Only IPv4 for now.
  - Windows Firewall will prompt the first time the app receives on a real (non-loopback) interface.
  - Test without a network: send to 127.0.0.1, or to a multicast group with `localaddr=127.0.0.1` (ffmpeg) and receive with `?iface=127.0.0.1`. ffmpeg: `-re -i f.ts -c copy -f mpegts "udp://...?pkt_size=1316"` or `-f rtp_mpegts "rtp://..."`.
  - SRT: a URL with no host and no `mode=` is a listener (srt-live-transmit convention). `latency` is in ms (ffmpeg's srt:// `latency` is in microseconds). Rendezvous mode isn't supported. The passphrase never appears in logs, the session source or the GUI URL preview. Test with ffmpeg (built with libsrt): `-f mpegts "srt://127.0.0.1:9000?mode=caller&pkt_size=1316"`, or `mode=listener` to test our caller.
- TR 101 290 interpretation:
  - CC: one duplicate packet is allowed; packets without payload, PID 0x1FFF, and packets with the discontinuity_indicator set are exempt. CC state resets after a sync loss.
  - 1.3 and 1.5 use the PAT_error_2 and PMT_error_2 rules: a 0.5 s limit, wrong table_id on PID 0, and scrambling.
  - 1.6 watches the elementary-stream and PCR PIDs listed in the PMTs, with a 5 s timeout by default.
  - A timeout error repeats once per interval while the condition lasts. Sections with a bad CRC don't count as received.
  - 2.1: every packet with transport_error_indicator set. Its header is untrusted: it counts for 2.1, the TS bitrate and the capture tap only, never towards a PID (no PCR for the clock, CC, PID stats, scrambling, 3.4a). The alarm names the PID only if good packets were seen on it, else the stream. (A damaged DVB-S capture had 2,814 such packets on ~2,300 junk PIDs; one fake PCR took the stream clock.)
  - 2.2: sections are reassembled on PAT, CAT, PMT PIDs, NIT (0x0010 or the PAT's network PID), SDT/BAT (0x0011), EIT (0x0012) and TOT (0x0014); long-form sections and the TOT (0x73) carry a CRC; the stuffing table (0x72) never does, even long-form.
  - 2.3a/2.3b and 2.4 are measured on the PCR PIDs named in the PMTs, by PCR value (not arrival time). 2.3a: > 40 ms between PCRs. 2.3b: > 100 ms forward or any backwards step without the discontinuity_indicator (the flag allows any jump; both restart the accuracy fit). A forward step that matches the time that passed (within max(100 ms, 10%); on the clock's own PID: packets since its last PCR at the clock's previous rate, else the stream clock) is a late PCR, so 2.3a only: ISDB-T 1-seg services send a PCR every ~200 ms.
  - 2.4: least-squares fit of PCR against packet position over the last 1 s (>= 10 PCRs); the newest PCR's distance from the line is its error (limit 500 ns). Only judged when every interval's rate is within 2% of the fit and a null packet fell in the window (constant bitrate needs stuffing; VLC's VBR UDP output, with no nulls, stayed within 2% by chance, and at 70 ms intervals 2% is 1.4 ms); VBR streams are "not measured", shown grey "n/a (VBR)" in the GUI.
  - 2.5: video/audio PIDs from the PMTs (`isVideoStreamType`, `isAudioStream`: audio stream_types, and PES private data whose descriptors say AC-3/E-AC-3/DTS/AAC/AC-4). Timed from the PID's first PES start; raised only while the PID is flowing (seen in the last 350 ms), so a stopped PID is left to 1.6. Scrambled PES starts reset the timer (the PTS can't be read).
  - 2.6: scrambled packets while no CAT has been seen (raised at most once a second, a condition cleared by a CAT), or a table_id other than 0x01 on PID 0x0001.
  - Priority 3 (DVB SI): `AnalyzerOptions::priority3` is Auto (default), On or Off (GUI combo in the TR 101 290 panel, CLI `--p3`). Not implemented: 3.3, 3.9, 3.10 (T-STD buffer model).
    - SI standard (`Analyzer::siStandard()`, shown in Overview and the CLI report), from positive evidence only: ATSC (PSIP table 0xC7-0xCD on PID 0x1FFB, or a "GA94" registration descriptor in a PMT) wins, then ISDB (BIT 0xC4 on PID 0x0024, or ISDB descriptors 0xFA/0xFB/0xFE/0xCD in the NIT not under a private_data_specifier), then DVB (an RST at once; NIT, EIT or TDT/TOT, which ISDB shares, only after `isdbGrace` (1.5 s) with no ISDB sign, then latched; an SDT alone doesn't count: ffmpeg writes one). P3 raises/clears while DVB is tentative are held (`held_`) and replayed at their own times once it is DVB, or dropped (ISDB's EIT came 0.6 s before its BIT and raised a 3.4a). With none of them it is Unknown until 10 s of stream time (`standardDecideAfter`) or the end of a file (`endOfInput()`, called by Session and the CLI when a file was read to its end), then None.
    - Auto: the P3 bookkeeping (table arrivals, deadlines) always runs, but `raise()` drops P3 errors while the stream isn't DVB. So tables seen before DVB is confirmed aren't later reported missing, and a table still missing then is reported at its next timeout (they repeat once per interval). PSIP and BIT sections are read only for detection: no 2.2 for them.
    - EIT p/f actual (3.6a absence) is only required when the SDT actual announces it (EIT_present_following_flag) for some service; DVB-H data multiplexes and ffmpeg output set it to 0. Without an SDT, 3.5a reports the gap instead.
    - Presence: NIT_actual (0x40) 10 s, SDT_actual (0x42) 2 s, EIT p/f actual (0x4E) 2 s, TDT (0x70) 30 s, timed from the start (condition alarms on the NIT PID / 0x11 / 0x12 / 0x14). NIT/SDT/EIT "other" (0x41/0x46/0x4F) are timed only once seen.
    - Wrong table_id on an SI PID goes to that PID's indicator (NIT: 0x40/0x41; 0x11: 0x42/0x46/0x4A; 0x12: 0x4E–0x6F; 0x13: 0x71; 0x14: 0x70/0x73; 0x72 stuffing allowed everywhere).
    - The same section (table_id, extension, section_number) again within 25 ms goes to the table's indicator; longer than its maximum (TS 101 211: NIT/BAT 10 s, SDT/EIT p/f actual 2 s, other 10 s, EIT schedule/TDT/TOT 30 s) is 3.2, unless the table's presence alarm is already active (no double report).
    - 3.4a: PIDs >= 0x20 (not null, not 0x1FFB) not referenced by the PAT, PMTs (streams, PCR, CA_descriptor ECMs) or CAT (EMMs), judged once the PAT and all PMTs are known; raised once per appearance after 0.5 s, cleared when referenced or gone 5 s.
    - 3.6c: EIT p/f actual needs sections 0 and 1 per service (raised when one is missing for more than 2 s, or last_section_number is 0).
    - SI intervals use the stream clock: a file blasted over UDP faster than real time looks like SI repeated too fast (tests wait for the specific alarm).
    - Capture clips are only made for Priority 1 and 2 alarms (`CaptureOptions::maxPriority`).
    - The test builder emits DVB SI (NIT, SDT, EIT p/f sections 0 and 1 every second, TDT every 5 s; `StreamSpec::dvbSi`).
  - PES checks (not TR 101 290; their own group in the GUI and CLI; not captured as clips) on PIDs the PMTs say carry PES (video, audio, 0x06, 0x15): PES.1 PES_packet_length (when not 0) doesn't match the bytes before the next PES start; PES.2 payload_unit_start without 00 00 01; PES.3 PTS_DTS_flags '01', a DTS after its PTS, or (video/audio) the decode time (DTS, else PTS) going backwards, 33-bit wrap aware. A PES with a CC error isn't judged on length; sync loss, scrambling and the discontinuity_indicator reset the state.
  - Test files for real-world faults live outside the repo (`C:\Download\MPEGTS_Tests\testfiles`): mpegts-* exercise P1/P2 and the PES checks (pes-length: PES.1 x4; pts-dts-monotonicity: PES.3 x1, its second backward PTS has the discontinuity_indicator), klv-* are KLV payload faults (not TS-level).
- Alarms: each error is an `ErrorEvent`. Alarms are tracked per indicator and PID, and their raise/clear changes are `AlarmEvent`s. Both are delivered through callbacks called synchronously inside `feed()`.
  - Condition alarms clear when the condition ends: sync regained, PAT or PMT received, or a packet seen on the missing PID.
  - One-off alarms (CC, sync byte, wrong table_id, scrambled PSI) clear after `alarmClearDelay` (default 1 s) with no repeat.
  - Plan: measurement outputs are layered on these callbacks: the JSON-lines log now, then SQLite history, a Prometheus endpoint, and syslog/SNMP.
- Diagnostic logging (spdlog v1.15.3, built with `SPDLOG_USE_STD_FORMAT`, so format strings are `std::format`):
  - It's separate from the TR 101 290 alarm log.
  - GUI: logs to `%LOCALAPPDATA%\The_Vidalizer\logs\vidalizer.log` at debug level. In Debug builds it also logs to the console. Shown in the Log panel.
  - CLI: logs to stderr at warn level by default (`-v` info, `-vv` debug, `--diag-log FILE`). The report goes to stdout.
  - Tests turn logging off in `tests/test_main.cpp`.
- Tests: synthetic streams for unit tests. `tests/data/` holds 1 s H.264, MPEG-2 and 10-bit HEVC clips and sine-tone audio clips (MP2, AAC, AC-3/E-AC-3 as DVB 0x06, AAC LATM) for the decoder tests (commands in its README; `VIDALIZER_TEST_DATA`). For checks on real captures, generate files with ffmpeg (`C:\ffmpeg\bin`), using `-f mpegts -muxrate`, with `-program` for MPTS.

## Status
2026-11-23: `vidalizer-server` (probes, REST, WebSocket, status page) and the web UI (probe list, Overview, TR 101 290, and tabs for Alarms, PIDs, Bitrate, Captures, with virtual lists) done. Next in the web UI: editing a probe's settings (needs a config API), video thumbnails and audio meters; server: per-probe log tagging, per-client WebSocket queues, auth, saved probe setups.

2026-11-22:
- Done: the core engine, file input, CLI, raise/clear alarms, spdlog diagnostics, the GUI connected to the engine through `Session` with live panels, UDP/RTP input (unicast, multicast, SSM), SRT input (caller and listener, encryption) in the core, CLI and GUI, a video window (FFmpeg decoding) with audio and A/V sync, PES checks, and error capture (TS clips around alarms) in the core, CLI and GUI.
- Priority 2 (2.1–2.6) and Priority 3 (3.1, 3.2, 3.4a, 3.5–3.8) are done in the core, CLI and GUI.
- Next: HTTP/HLS, and an alarm JSON log option in the GUI.
