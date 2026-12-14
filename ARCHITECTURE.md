# React Video Loader — Developer Architecture & Build Guide

> **Version:** `v0.1.0-alpha`  
> **License:** GNU Affero General Public License v3.0 ([LICENSE](LICENSE))  
> **Internal module/source IDs:** Module `obs-ram-react`, OBS source ID `ram_react_video_source`, dock ID `obs_ram_react_dock` (preserved across display renames for backward compatibility with existing OBS scene collections and hotkeys).

This document explains how React Video Loader works internally, its threading and memory model, platform abstractions, and how to build and test it from source on Windows, macOS, and Linux.

---

## 1. High-Level Pipeline

```mermaid
flowchart LR
    URL["User URL\n(Dock or Source Properties)"] --> MGR["ReactManager\n(Qt Main Thread)"]
    MGR --> DL["RamDownloader\n(Worker Thread + yt-dlp subprocess)"]
    DL -->|"RAM mode (pipes)"| RMX["RamRemuxer\n(Custom AVIOContext MKV in RAM)"]
    DL -->|"Temp mode (disk)"| TMP["Temp File Remux\n(%TEMP%/obs-ram-react)"]
    RMX -->|"If precompute enabled\n(<= 10% System RAM cap)"| PRE["RamPrecomputer\n(HW Decode -> All-Intra/Short-GOP H.264 + 48kHz PCM)"]
    RMX -->|"Fallback / Over cap"| BUF["RamMediaBuffer\n(Compressed MKV in RAM)"]
    PRE --> BUF
    TMP --> BUF
    BUF --> PLY["RamPlayer\n(Dedicated Decode & Clock Thread)"]
    PLY -->|"obs_source_output_video2\n(unbuffered + decoupled)"| SRC["RamReactSource\n(OBS Async Video + Audio)"]
    PLY -->|"obs_source_output_audio\n(48kHz stereo float planar)"| SRC
```

---

## 2. Source Layout & Module Responsibilities

| File | Responsibility |
| --- | --- |
| [`src/plugin-main.cpp`](src/plugin-main.cpp) | OBS module entrypoint (`obs_module_load` / `obs_module_unload`), registers `RamReactSource`, constructs `ReactManager`, mounts `ReactDock`, and attaches `ContextBarPatcher`. |
| [`src/plugin-support.h`](src/plugin-support.h) | Compile-time name/version constants (`PLUGIN_NAME`, `PLUGIN_DISPLAY_NAME`, `PLUGIN_VERSION`) and unified `ram_log()` macro (forwards to `blog()` inside OBS and `stderr` in standalone `test-pipeline`). |
| [`src/ram-media-buffer.hpp`](src/ram-media-buffer.hpp) | Core data structures: `RamMediaBuffer` (compressed RAM blob, temp file path, or `PrecomputedMedia`), `PrecomputedMedia` (indexed H.264 NAL blob + frame table + interleaved 48kHz stereo `int16_t` PCM), `VideoMetadata`, `RamVideoItem`, and formatting utilities. |
| [`src/ram-downloader.hpp`](src/ram-downloader.hpp), [`src/ram-downloader.cpp`](src/ram-downloader.cpp) | Cross-platform subprocess runner (`CreateProcessW` + Job Object on Windows; `pipe`/`fork`/`setpgid`/`execve` + process-group `SIGKILL` on macOS/Linux). Extracts metadata JSON, runs parallel video + audio `yt-dlp` downloads piped directly to RAM (or temp disk), isolates per-process cookie copies, cleans up dead-PID temp files, and implements the built-in `yt-dlp` self-updater. |
| [`src/ram-remuxer.hpp`](src/ram-remuxer.hpp), [`src/ram-remuxer.cpp`](src/ram-remuxer.cpp) | Remuxes split DASH/HLS video + audio streams into a seekable Matroska (`matroska`) container using custom FFmpeg `AVIOContext` memory read/write callbacks (zero temp files in RAM mode) or file-to-file remux in Temp Storage mode. Handles missing/inverted PTS/DTS and FFmpeg 6/7/8 `AVIOContext` write callback ABI differences. |
| [`src/ram-precomputer.hpp`](src/ram-precomputer.hpp), [`src/ram-precomputer.cpp`](src/ram-precomputer.cpp) | Optional load-time pre-calculation engine strictly capped at **10% of total physical RAM** (while full downloads remain governed separately by `max_ram_mb`). Hardware-decodes (`*_cuvid` → `d3d11va` on Windows / `videotoolbox` on macOS → multi-threaded CPU) and re-encodes to All-Intra (`GOP=1`) or ultra-short-GOP H.264 (`h264_nvenc` → `h264_amf` / `h264_videotoolbox` → `libx264` ultrafast) with rotation baked in, plus fully pre-decoded 48kHz stereo `int16_t` PCM. On RAM-cap hit, cancellation, or duration overflow, falls back cleanly without breaking playback. |
| [`src/ram-player.hpp`](src/ram-player.hpp), [`src/ram-player.cpp`](src/ram-player.cpp) | Dedicated playback thread with two fast paths: (1) **Precomputed random-access player** (O(log N) binary-searched frame decode using slice-threaded H.264 + O(1) PCM slicing, enabling 60–200+ FPS scrubbing) and (2) **Standard demux/decode player** for temp files or non-precomputed buffers. Uses an audio-ahead presentation clock (`kAudioPrefeedNs = 35ms`, `kAudioLeadNs = 45ms`), `libavfilter` `atempo` chain for pitch-preserving `0.5x–2.0x` playback, and live frame previews while paused/scrubbing. |
| [`src/ram-source.hpp`](src/ram-source.hpp), [`src/ram-source.cpp`](src/ram-source.cpp) | OBS `OBS_SOURCE_TYPE_INPUT` (`OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA`). Enables `obs_source_set_async_unbuffered(true)` and `obs_source_set_async_decoupled(true)` for sub-frame (<16ms) Play/Pause and scrubbing responsiveness. Hosts the private Source Properties UI (progress/error text is never rendered on the stream canvas) and defers modal dialogs out of `WidgetInfo::ButtonClicked` via `QTimer::singleShot(0, ...)` to prevent OBS `obs_properties_t` use-after-free. |
| [`src/react-manager.hpp`](src/react-manager.hpp), [`src/react-manager.cpp`](src/react-manager.cpp) | Central controller living on the Qt UI thread. Manages settings persistence (`config.json`), download worker threads, pre-calculation RAM budget tracking across loaded items, OBS frontend hotkeys, scene auto-creation, and the modal Auto Setup YouTube Cookies workflow. |
| [`src/react-dock.hpp`](src/react-dock.hpp), [`src/react-dock.cpp`](src/react-dock.cpp) | Qt6 OBS Dock widget (`ClickableSlider` for smooth click-and-drag scrubbing, transport bar, in-place non-flickering library `QListWidget`, contextual cookie-error fix button, and Settings dialog). |
| [`src/context-bar-patcher.hpp`](src/context-bar-patcher.hpp), [`src/context-bar-patcher.cpp`](src/context-bar-patcher.cpp) | Non-intrusive Qt event-filter patcher for OBS's built-in Media Context Bar when a React Video Loader source is selected: replaces the stop square with a unified Play/Pause toggle and adds a confirmation-guarded Trash Bin button. |
| [`src/ram-cookie-helper.hpp`](src/ram-cookie-helper.hpp), [`src/ram-cookie-helper.cpp`](src/ram-cookie-helper.cpp) | 3-stage cross-platform YouTube cookie helper: (1) detects user default browser and silently probes Firefox via `yt-dlp --cookies-from-browser firefox`, (2) scans Downloads for recent valid Netscape `*cookie*.txt` files (including `#HttpOnly_`), and (3) falls back to launching a normal full-sized window of the user's detected Chromium browser with an isolated plugin-owned `--user-data-dir` and official loopback Chrome DevTools Protocol (`Storage.getCookies` + `Browser.close`) over WinHTTP WebSocket (Windows) or a minimal RFC 6455 loopback WebSocket client (macOS/Linux). |
| [`tests/test-pipeline.cpp`](tests/test-pipeline.cpp) | Standalone C++ integration & unit test binary (`--check-cookie-helper`, `--url <url> <tools_dir> --play`, and full download/temp/cancellation/DLL-export suite). |

---

## 3. Key Architectural Decisions

### Instant Play/Pause & Scrubbing
- By default, OBS buffers multiple async video frames in `obs_source_output_video2()`, causing ~0.5–1s delay between audio pause and video freeze. `RamReactSource` sets both `obs_source_set_async_unbuffered(source_, true)` and `obs_source_set_async_decoupled(source_, true)` at creation time so OBS displays every pushed frame on the next render tick (<16ms).
- `RamPlayer` feeds audio slightly ahead of wall time (`35–45ms`) while pacing video directly to wall time, avoiding audio-underrun clock drift loops while keeping A/V tightly locked.
- During load into RAM, `RamPrecomputer` transcodes long-GOP VP9/AV1 streams into All-Intra (`GOP=1`) or ultra-short-GOP H.264 with 48kHz PCM in memory, capped strictly at **10% of total physical RAM** across all active precomputed buffers.

### Threading & OBS Lifecycle Safety
- **Qt Main Thread**: Owns `ReactManager`, `ReactDock`, `ContextBarPatcher`, and all `obs_frontend_*` / Qt widget calls.
- **Download Workers**: One `std::thread` per active download job, each running `yt-dlp` subprocess(es) inside an isolated `%TEMP%/obs-ram-react/work_p<pid>_<seq>/` directory. All state updates marshal back to the UI thread via `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`.
- **Decode Thread**: One dedicated thread per `RamReactSource`'s `RamPlayer`, controlled via lock-free atomics + condition variable commands.
- **Deferred Modal Dialogs in Properties Callbacks**: OBS's `WidgetInfo::ButtonClicked` passes a raw `obs_properties_t *` whose lifetime ends immediately if `obs_source_update_properties()` reloads the dialog during a nested modal `.exec()` loop. Therefore, any Properties button that opens a modal dialog (`on_delete_button_clicked`, `on_auto_cookies_button_clicked`) returns `false` immediately and defers work to `QTimer::singleShot(0, ...)` using `RamReactSource::with_source_by_name()` with an `obs_source_get_ref()` guard.

### Cross-Platform Abstraction
- **Process Management**: Windows uses `CreateProcessW` + `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` so cancelling a download or closing OBS terminates child process trees immediately. macOS/Linux use `fork()` + `setpgid(0, 0)` + `execve()` and `kill(-pid, SIGKILL)`.
- **Temporary File Hygiene**: Temporary files embed the owning OBS PID (`vid_p<pid>_...`, `work_p<pid>_...`). On startup/shutdown, `cleanup_temp_storage()` only removes artifacts belonging to the current process or dead PIDs so multiple concurrent OBS instances never delete each other's active files.
- **Cookie Security Boundaries**: On Windows 11, modern Chromium browsers (Brave, Chrome 127+, Edge) enforce App-Bound Encryption (`v20`) and block DevTools on the default user profile. `AutoCookieHelper` never attempts to read or decrypt Chromium's encrypted cookie databases; it uses only sanctioned paths (Firefox via `yt-dlp --cookies-from-browser firefox`, explicit Downloads exports, or a visible user sign-in inside an isolated plugin profile).

---

## 4. Building from Source

### Windows (x64, OBS Studio 33+)
Prerequisites: Visual Studio 2022 (Desktop development with C++), CMake 3.24+, Git, and OBS Studio 33 installed (or extracted).

```powershell
# 1. Download OBS 33 headers, prebuilt obs-deps/Qt6, yt-dlp.exe, deno.exe, and generate import libs
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\setup-deps.ps1

# 2. Configure & build Release
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel

# 3. Install into C:\ProgramData\obs-studio\plugins\obs-ram-react\
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\install.ps1
```

### macOS (Universal `arm64` + `x86_64`)
Prerequisites: Xcode Command Line Tools, CMake 3.24+, Ninja (`brew install ninja`).

```bash
# Fetch OBS 33 headers + universal obs-deps/Qt6 (same steps as .github/workflows/build-and-release.yml)
cmake -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET="13.0" \
  -DBUILD_PIPELINE_TESTS=OFF
cmake --build build --parallel
```
Produces `build/obs-ram-react.plugin`. Copy to `/Library/Application Support/obs-studio/plugins/` (or package with `pkgbuild`).

### Linux (Ubuntu 24.04 / Debian / Arch / Fedora)
Prerequisites: GCC/Clang (C++17), CMake 3.24+, Ninja, `pkg-config`, `libobs-dev`, `qt6-base-dev`, FFmpeg dev libraries (`libavformat-dev`, `libavcodec-dev`, `libavutil-dev`, `libavfilter-dev`, `libswscale-dev`, `libswresample-dev`), and `libjansson-dev`.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```
Produces `build/obs-ram-react.so`. Install to `~/.config/obs-studio/plugins/obs-ram-react/bin/64bit/` (alongside `data/locale/en-US.ini` and `data/tools/{yt-dlp,deno}`).

---

## 5. Running Tests

```powershell
# Cookie validator + browser detection + headless CDP loopback self-test
.\build\Release\test-pipeline.exe --check-cookie-helper

# End-to-end download -> RAM pre-calculation -> playback pacing + 30-step scrub benchmark
$env:PATH = "C:\Program Files\obs-studio\bin\64bit;$env:PATH"
.\build\Release\test-pipeline.exe --url "https://interactive-examples.mdn.mozilla.net/media/cc0-videos/flower.mp4" ".deps/tools" --play
```

---

## 6. CI & Release Packaging

[`.github/workflows/build-and-release.yml`](.github/workflows/build-and-release.yml) builds all three platforms on every push/PR and publishes pre-release installer assets automatically on `v*` tags:

- **Windows**: `ReactVideoLoader-<ver>-Windows-Installer.exe` (Inno Setup [`installer/windows/react-video-loader.iss`](installer/windows/react-video-loader.iss)) + `ReactVideoLoader-<ver>-Windows-Portable.zip` ([`installer/windows/Install-Windows.bat`](installer/windows/Install-Windows.bat)).
- **macOS**: `ReactVideoLoader-<ver>-macOS-Universal-Installer.pkg` (`pkgbuild` universal `arm64` + `x86_64` bundle with ad-hoc signature and bundled universal `yt-dlp` + `deno`).
- **Linux**: `ReactVideoLoader-<ver>-Linux-x86_64.deb` (`dpkg-deb`) + `ReactVideoLoader-<ver>-Linux-x86_64.tar.gz` ([`installer/linux/install.sh`](installer/linux/install.sh) supporting native & Flatpak OBS).
