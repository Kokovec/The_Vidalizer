# The Vidalizer

An MPEG transport stream analyzer for broadcast and streaming video. It reads a transport
stream from a file, UDP/RTP (unicast or multicast) or SRT, and continuously checks it against
**ETSI TR 101 290** (Priority 1, 2 and 3). It also decodes the pictures and sound to catch
problems the transport layer can't show: black or frozen video, silence, loudness out of
range and missing captions. It decodes **SCTE 35** ad-insertion cues, and it can record a
short TS clip around every alarm so you can study the fault later.

It can run as:

- a desktop application,
- a command-line report tool,
- a headless server that watches many streams ("probes") at once, with a web UI you open in
  any browser.

![The web UI: a three-service MPTS received over UDP, with live video, audio meters and the TR 101 290 table](docs/screenshots/overview.png)

## Features

**Inputs**
- TS files with 188- or 204-byte packets. A file can be read as fast as possible or paced in
  real time from its PCR, as if it were live.
- UDP and RTP: unicast, multicast and source-specific multicast (SSM), with a choice of
  network interface. UDP or RTP encapsulation is detected automatically, and RTP sequence
  numbers are tracked (lost, out of order, duplicate).
- SRT in caller or listener mode, with an optional passphrase (AES-128/192/256) and stream
  ID. The libsrt loss, retransmission and round-trip time statistics are shown.
- SPTS and MPTS: every program in the multiplex is analysed.

**Measurements**
- **TR 101 290 Priority 1**: sync, PAT, continuity count, PMT and PID errors.
- **TR 101 290 Priority 2**: transport errors, CRC, PCR repetition, discontinuity and
  accuracy, PTS and CAT.
- **TR 101 290 Priority 3**: DVB SI checks (NIT, SDT, EIT and TDT presence and repetition,
  unreferenced PIDs). These turn on automatically when the stream is recognised as DVB; ATSC
  and ISDB streams are recognised and left out.
- **PES checks**: PES packet length, start codes, and PTS/DTS order.
- **Content checks** (decoded): black picture, frozen picture, audio silence, loudness
  (ITU-R BS.1770 against a target, −23 LUFS by default) and CEA-608/708 caption loss. Every
  video and audio stream of every program is checked.
- **SCTE 35**: splice_insert, time_signal and segmentation descriptors, with the pre-roll
  measured against the program's PCR.
- **Stream metrics**: per-PID bitrates and averages, a bitrate history graph, PCR statistics,
  PSI/SI tables with service names (SDT), the NIT, network-delivery and IP/MAC notification
  tables.

**Alarms and evidence**
- Each fault is an *error*. Errors raise and clear *alarms* per indicator and PID; the
  history of both is kept.
- **Error capture**: a `.ts` clip from 2 s before to 2 s after each alarm. A clip starts at a
  video key frame, so its video decodes.
- A JSON-lines alarm log (CLI). From the server, plain-text reports (stream info,
  TR 101 290 results, alarms).
- Live video and audio level meters for any program. The desktop application also plays the
  sound, kept in sync with the picture.

## Screenshots

**Desktop application** (Dear ImGui), receiving the same three-service MPTS over UDP:

![The desktop application: input, overview, TR 101 290, video and bitrate panels](docs/screenshots/gui.png)

**Web UI**

| | |
|---|---|
| ![Alarms: every error grouped into runs, with the active alarm on top](docs/screenshots/alarms.png) | ![Content checks: black picture and audio silence detected on a decoded stream](docs/screenshots/content.png) |
| **Alarms.** A file with continuity and PCR faults: each run of errors with its first and last time, count and latest detail. | **Content checks.** Black picture and silence found by decoding the stream, then cleared when they ended. |
| ![PIDs table with bitrates, share and error counts](docs/screenshots/pids.png) | ![Audio level meters with loudness for every audio stream in an MPTS](docs/screenshots/audio.png) |
| **PIDs.** Every PID, what it carries, current and average bitrate, share and error counts. | **Audio.** Peak, RMS and loudness (momentary, short-term, integrated) for every audio stream. |

![Bitrate history graph](docs/screenshots/bitrate.png)

## How it works

```mermaid
flowchart LR
    subgraph Inputs
        F[TS file]
        U[UDP / RTP]
        S[SRT]
    end
    F & U & S --> FR[Framer<br/>188/204-byte sync]
    FR --> AN[Analyzer<br/>TR 101 290, PES, PSI/SI,<br/>PCR clock, SCTE 35]
    FR --> CM[Content monitor<br/>FFmpeg decoders]
    CM -- findings --> AN
    FR --> CAP[Error capture<br/>ring buffer → .ts clips]
    AN -- errors / alarms --> SES[Session<br/>worker thread]
    SES --> GUI[Desktop app<br/>ImGui]
    SES --> CLI[CLI report]
    SES --> SRV[vidalizer-server<br/>REST + WebSocket] --> WEB[Web UI<br/>Svelte]
```

1. **Input.** A file, socket or SRT connection delivers bytes. The framer finds the packet
   size, locks onto the sync bytes and hands out 188-byte packets.
2. **Analysis.** The analyzer parses each packet: header, adaptation field, PCR, and PSI
   sections such as the PAT, PMTs and SI tables. It keeps per-PID counters and runs the
   TR 101 290 and PES checks. Time comes from the PCR for files (from the TDT/TOT, or a given
   bitrate, when a file has no PCR) and from arrival time for network inputs. Each fault is
   reported as an `ErrorEvent`, and the analyzer raises and clears alarms per indicator and
   PID.
3. **Content.** For live and real-time inputs, the content monitor decodes every video and
   audio stream with FFmpeg on its own threads. It judges black, frozen, silence, loudness and
   captions from the decoded output, and feeds its findings back to the analyzer as alarms.
4. **Session.** The session runs input and analysis on a worker thread. Front ends take
   snapshots of the state and drain the queued errors, alarms, bitrate samples, capture clips
   and cues. They never touch the analyzer directly.
5. **Front ends.** The front ends draw the same data in different ways: a desktop window, a
   printed report, or JSON over HTTP and WebSocket for the web UI.

The analysis engine has no UI code, so all front ends share one implementation of every check.

## Components

| Directory | Library / program | What it is |
|---|---|---|
| [src/core/](src/core/) | `vidalizer_core` | The engine: packet framing, TS/PSI/SI parsing, the analyzer (TR 101 290, PES checks, alarms), PCR clock, file/UDP/RTP/SRT inputs, error capture, SCTE 35, alarm log. No UI, no FFmpeg. |
| [src/video/](src/video/) | `vidalizer_video` | FFmpeg-based decoding: video (MPEG-2, H.264, HEVC) and audio (MPEG audio, AAC, AC-3, E-AC-3) decoders, BS.1770 audio meter, content checks, JPEG encoder for the web view. |
| [src/app/](src/app/) | `vidalizer_app` | `Session` (runs an input and the analyzer on a worker thread, hands snapshots to a UI) and shared logging. |
| [src/ui/](src/ui/) | `vidalizer.exe` | The desktop application: Dear ImGui (docking) + SDL3 + ImPlot. Panels for input, overview, TR 101 290, PIDs, alarms, bitrate, video with audio playback, captures and log. |
| [src/cli/](src/cli/) | `vidalizer-cli.exe` | Headless analysis with a text report, live alarm lines, JSON-lines alarm log and capture. |
| [src/server/](src/server/) | `vidalizer-server.exe` | Runs many probes at once and serves them over a REST + WebSocket API (civetweb): snapshots, buffered events, MJPEG video, audio levels, text reports. |
| [web/](web/) | web UI | Svelte 5 + TypeScript + Vite. Probe list with add/start/stop, overview, TR 101 290, alarms, PIDs, bitrate graph (uPlot), video, audio meters, captures, SCTE 35. |
| [tests/](tests/) | `vidalizer_tests.exe` | doctest unit tests, mostly on synthetic streams with injected faults, plus short real clips for the decoders. |

## Building

Windows, with [MSYS2](https://www.msys2.org/) MinGW-w64 (g++ 14) and CMake. In MSYS2, install
`make`, `nasm` (`mingw-w64-x86_64-nasm`) and `diffutils`; they're needed to build FFmpeg.
The other dependencies are fetched and built by CMake: SDL3, Dear ImGui, ImPlot, spdlog,
libsrt (with MSYS2's OpenSSL), civetweb, nlohmann/json and FFmpeg 7.1.

```sh
cmake --preset mingw-release
cmake --build --preset mingw-release      # the first build also builds FFmpeg (a few minutes)
ctest --preset mingw-release              # unit tests
```

Binaries go to `build/release` (`mingw-debug` builds to `build/debug`).

The web UI needs Node.js only to build it:

```sh
cd web
npm install
npm run build        # -> web/dist, served by vidalizer-server
npm run dev          # development: Vite on :5173 with live reload, proxying the API to the server
```

## Usage

**Desktop application**

```sh
vidalizer.exe                               # then File → Open, drag a file in, or use the Input panel
vidalizer.exe capture.ts                    # analyse a file as fast as it reads
vidalizer.exe --realtime capture.ts         # pace it by its PCR and play its sound
vidalizer.exe udp://@239.1.1.1:5000         # receive multicast
```

**Command line**

```sh
vidalizer-cli capture.ts
vidalizer-cli --log alarms.jsonl --capture clips udp://239.1.1.1:5000?iface=192.168.1.10
vidalizer-cli --content --duration 60 "srt://encoder.local:9000?passphrase=..."
vidalizer-cli --interfaces                  # list the network interfaces
```

Run `vidalizer-cli --help` for every option.

**Server and web UI**

```sh
vidalizer-server --probe "Headend=udp://239.1.1.1:5000" --probe "Backup=srt://:9000"
# open http://127.0.0.1:8080/
```

You can also add probes from the web page, as a file on the server, a UDP/RTP address or an
SRT caller/listener. The server listens on 127.0.0.1 by default and has no authentication
yet, so don't expose it to an untrusted network.

## Status

Working:
- TR 101 290 Priority 1 and 2.
- Priority 3, except 3.3, 3.9 and 3.10 (the T-STD buffer model).
- PES and content checks, SCTE 35 and error capture.
- File, UDP/RTP and SRT inputs.
- The desktop application, the CLI, the server and the web UI.

Planned:
- HTTP and HLS input.
- IPv6.
- Editing a probe's settings and saving probe setups on the server.
- Authentication for the server.
- More alarm outputs: history database, Prometheus, syslog/SNMP.

## License

The Vidalizer is licensed under the [Apache License 2.0](LICENSE). See [NOTICE](NOTICE).

Third-party libraries keep their own licences. FFmpeg is linked statically and built under the
LGPL (no GPL components). Anyone distributing the binaries must meet the LGPL, including letting
users relink against another FFmpeg. The other dependencies use permissive licences:

- zlib: SDL3.
- MIT: Dear ImGui, ImPlot, spdlog, civetweb, nlohmann/json.
- Apache-2.0: OpenSSL 3.
- MPL-2.0: libsrt.
