# ScrubCut

Cross-platform desktop video player for fast frame-accurate scrubbing, trimming, and frame export. C++17 / CMake / SDL3 / Dear ImGui (docking) / FFmpeg / SDL_GPU (D3D12/Metal/Vulkan), deps via vcpkg (submodule + overlay ports in `vcpkg-overlays/`). Windows is the primary target; macOS supported. No Linux build.

## Build, install, package

Same four commands on both platforms, run from the repo root:

```
cmake --preset release
cmake --build --preset release
cmake --install build/release          # Windows needs admin
cpack --config build/release/CPackConfig.cmake
```

Swap `release` → `debug` for a debug build. Windows packaging needs [NSIS](https://nsis.sourceforge.io/). Binaries land in `build/release/bin/`.

`scrubcut_version.h` is regenerated each build (`cmake/GenerateVersion.cmake`) with the CMake project version, git short hash, and dirty flag — only rewritten when content would change, so it doesn't force re-links.

## Layout

```
src/App.{h,cpp}     # main app — menus, viewport rendering, timeline, event loop
src/core/           # playback pipeline (Player, Demuxer, decoders, queues, clock, …)
src/ui/UIManager    # ImGui + SDL3 + SDLGPU3 backends, fonts, DPI, dockspace
src/ui/shaders/     # HLSL, compiled at build time (shadercross; glslang+spirv-cross on macOS) and embedded per-platform
src/export/         # background segment/frame export
src/util/           # AppPaths, Settings (INI), RecentFiles, Log, Profiler (Tracy wrappers), Types (shared structs), FFmpegUtils, GPUDevice (SDL_GPU device creation), HttpClient (WinHTTP / NSURLSession GET), UpdateChecker (GitHub release check), MacReveal + MacFullscreen + MacMediaKeys (.mm: Finder reveal, Cocoa borderless fullscreen, media keys via Now Playing)
platform/{windows,macos}/  # icons, manifest, plist template, NSIS bits
cmake/              # GenerateVersion.cmake, EmbedShaders.cmake (shader blob embedding)
third_party/stb/    # vendored stb_image_write
vcpkg-overlays/     # tracy client port, pinned newer than the vcpkg submodule ships; ffmpeg with two patches for macOS and three for Windows, and sdl3 with one each for D3D12 and Metal (see their README.md, also for how to upgrade them)

```

## Architectural patterns worth knowing up front

These are invariants that grep won't tell you in five minutes:

- **`Player` owns the entire timing-sensitive world**: two `Demuxer` instances (main + one for the step cache, so filling that never disturbs main playback state), the decoders, the audio output, the clock, the packet/frame queues, and four worker threads (demux, video decode, convert, audio decode). Video pixels flow decode → convert → main thread as ref-counted `VideoFrame`s; the main thread only picks the due frame and uploads. "Convert" normally just references the decoder's YUV planes; see YUV → RGB below.
- **Frame stepping only reads from the `FrameCache`**: one run of consecutive frames around the playhead, 60 behind and 30 ahead (fewer if that takes over 1 GB), whatever the keyframe spacing. The seek thread moves it along in chunks (`Player::MaintainCache`), only at rest (pause / post-seek / stepping), never during playback. A step whose frame isn't there yet waits for it without blocking the main thread. Holding a step key stays smooth as long as decoding a chunk, which has to start at a keyframe, is faster than stepping through it. When changing this, check that the seek thread goes idle after every rest point, also for tiny, cut and damaged files: it's easy to make it refill forever.
- **Pipeline park/unpark** (`Player::ParkPipeline` / `UnparkPipeline`): workers halt at top-of-loop gates while queues get interrupted, so seek / flush / decoder-swap can mutate state without races. This is the safe sync point for any mid-playback reconfiguration.
- **Seeks decode from the keyframe up to the target**, except for frames before it that no other frame refers to (`frameUnneeded` of `VideoDecoder::SendPacket`; H.264 and HEVC). `Player::SyncSeekAndDecode` starts over without skipping when a video packet has no pts, as those are guessed from the frames before, or when the target is past a skipped last frame.
- **Background extractor pattern**: long-running file scans (e.g. `WaveformExtractor`) run on their own thread with their own `Demuxer`, write results monotonically into a buffer, and expose progress as an atomic counter. Destructor and next `Start()` both `Stop()` cleanly. Reuse this shape for any new "scan the whole file once" feature.
- **File-derived read-only metadata** (chapters today, audio/subtitle stream lists in the future): populated in `Player::Open` from `AVFormatContext`, cleared in `Close`. The `Chapter` struct in `util/Types.h` is the model.
- **Settings files** in `GetAppDataDir()` (see `util/AppPaths.h`): `layout.ini` for window/panel geometry, `preferences.ini` for user prefs (`util/Settings.h`, a tiny `key=value` reader/writer), and `recents.ini` for recent files with their saved marks and playhead (`util/RecentFiles`).
- **Timeline overlays** in `App::Render` all share one mapping: `x = barPos.x + (timeSec / duration) * barWidth`. Pick the right draw order between background → waveform → segments → frame marks → playhead so user marks stay on top.
- **A/V sync**: the wall `Clock` (video) is the master — `Player::SyncAudioToClock` steers the audio device rate each frame so the pts-anchored audio position follows it. Pause/resume keeps the audio stream's buffered content; never flush the audio output on a transport path without re-anchoring it to real packet ptss.
- **Cross-platform shortcuts**: the `kKeys` struct in `App.cpp` exposes platform-aware modifiers (`cmdMod`, `winMod`, etc.) and display names (`cmdName`, `altKeyName`). Use these instead of hard-coding Cmd vs Ctrl.
- **Profiling**: Tracy instrumentation is compiled into all builds but inert until armed (`-profile` / `-profile-wait` / Help menu). Always use the `PROFILE_*` macros and helpers in `util/Profiler.h` — raw Tracy calls crash before `StartupProfiler` runs (manual lifetime). Instrumented threads must be joined before `Profiler::Shutdown()`, or handed off with `Profiler::AbandonInstrumentedThread()` so the runtime is left to the OS. Wait-dominated scopes use gray `PROFILE_WAIT_SCOPE`; program phases (open file, transport, jobs) are Tracy sections; `LOG_*` lines mirror into the trace.
- **Hardware decoding** (`core/HWDecode`, D3D12VA on Windows, VideoToolbox on macOS) is for `Player` only, exports decode in software. `HWDecode::ShouldUse` picks per file: H.264, HEVC, VP9 and AV1 in 4:2:0 always go to hardware on Windows, as scrubbing was faster there at every size and bitrate measured. So does HEVC in 4:2:2 10-bit on both platforms, on GPUs that can decode it. On Windows that takes our FFmpeg patch (`vcpkg-overlays/ffmpeg`), and its frames are packed (Y210) rather than in planes. On macOS so do H.264 and HEVC in 4:2:2 and 4:4:4 up to 10 bits, and ProRes without alpha, as they were faster or equal to seek and took about a tenth of the CPU time. Only 8-bit VP9 stays in software there: Apple's decoder takes up to three times as long as software to seek at low bitrates, though it's faster at high ones without tiles. That relies on the overlay port in `vcpkg-overlays/ffmpeg`: stock FFmpeg decodes one frame at a time, and makes it convert every 8-bit picture (it asks for OpenGL-compatible surfaces). Each takes about twice as long, and H.264 would be faster in software again. Benchmark both bit depths, and VP9 with and without tiles / frame-parallel mode, before changing a rule. Decoded frames stay on the GPU, see the next point. Where they can't, `Player::PrepareFrame` has `VideoDecoder::Download` copy them, which on Windows costs about as much as decoding, so never do it for frames that are only decoded past. (macOS maps the surface instead; those count towards the system's memory, not the app's.) The D3D12 textures have the coded size, through our FFmpeg patch, so they can be larger than the picture: take their size from the texture, and the picture's from the `AVFrame` minus its crop. With smaller ones, NVIDIA's driver removes the device, which SDL draws with too. If hardware fails at any point, `VideoDecoder` replays the current GOP in software and continues with the next frame, so callers don't notice. It also does that when H.264 decoding has to start at a keyframe that isn't an IDR (open GOP), which both platforms get wrong. The user chooses Off / On / Auto (the rule above) in the Media menu; changing it goes through `Player::UpdateHardwareDecoding`, which has the seek thread reopen both decoders. `-hwdecode` / `-swdecode` override it. The on / off next to it comes from the displayed `VideoFrame`, so it stays true after a fallback; its tooltip says why (`HWDecode::WhyNot`, `VideoDecoder::FallbackReason`). Give every new reason not to use hardware such a sentence.
- **Hardware frames are returned before they're decoded**, on both platforms, and `HWDecode::WaitDecoded` tells whether one worked. On macOS that comes from our FFmpeg patch (`vcpkg-overlays/ffmpeg`), which has VideoToolbox decode up to four frames at once; before the wait `data[3]` is NULL, so nothing may look at a frame's surface. Only wait for frames that are needed, not for those decoded past. A failure then shows up several frames late, after the decoder went on: `VideoDecoder` keeps enough packets (`kMinReplayPackets`) to start over from the failed frame, and rejects hardware frames that were still queued (`FrameFailed`). One frame at a time was slow because most of the time went to per-frame CPU work around the decoder. macOS ran that on efficiency cores (measured), presumably because the threads were mostly waiting (assumption); copying the frames, or a busy thread, moved it to performance cores.
- **Hardware frames are drawn without copying them**: `VideoTexture::Import` makes SDL textures that refer to the decoder's (a D3D12 texture on the device FFmpeg and SDL share, or an IOSurface on macOS), with our SDL patches (`vcpkg-overlays/sdl3`). Nothing synchronizes the decoder and the drawing for us: `HWDecode::WaitDecoded` waits for the decoder before a frame is handed on, and `VideoTexture` keeps the `AVFrame` until a fence shows the GPU is done drawing, as the decoder reuses the texture once it's freed. `HWDecode::CanDrawDirectly` decides per frame, and everything else (two GPUs, Vulkan, `-cpuconvert`) is copied; `-copyframes` forces that. The cached frames are then in video memory. When changing this, compare both routes, and run with `-gpudebug`.
- **YUV → RGB** is one GPU path shared by the viewport and GIF/PNG exports (UI and headless): `FrameConverter::WrapYUV` → `ui/VideoTexture` → `ui/VideoTonemap`. swscale (`FrameConverter::ConvertInto`) is only the fallback, for formats that path can't take or no usable GPU; test it with `-cpuconvert`. Color changes must go into both. SDR/HDR and primaries are per frame (`VideoFrame`), not per file: they can differ from the stream's tags and change mid-playback.
- **Rendering & HDR**: everything draws into an FP16 offscreen scene target (extended-sRGB encoded, 1.0 = SDR white); a plain blit (SDR) or a composite pass (HDR) presents it to the swapchain. HDR output is content-gated in `App::UpdateHDROutput` — it engages only while an HDR video is open on an HDR-mode display (scRGB preferred, HDR10 PQ fallback). `ui/VideoTonemap` maps HDR frames for display and export: tone-mapping for SDR output, passthrough for HDR — absolute nits on Windows, but relative to SDR white on macOS (203-nit reference white = 1.0, like QuickTime), since EDR has no absolute scale.

## Profiling workflow

Tools (`tracy-capture`, `tracy-csvexport`, `tracy-profiler`) come prebuilt from the
[Tracy release](https://github.com/wolfpld/tracy/releases) matching the client version
pinned in `vcpkg-overlays/tracy/vcpkg.json` — mismatched versions refuse to connect.

```
tracy-capture -o out.tracy -a 127.0.0.1 -s 10 -f    # start first — it waits for the client
ScrubCut -profile-wait                              # -profile-wait = full startup in the trace
tracy-csvexport out.tracy                           # per-zone stats CSV
tracy-csvexport -u out.tracy                        # every zone instance (thread, start, duration)
tracy-csvexport -m out.tracy                        # messages (mirrored LOG_* lines + PROFILE_MARKs)
```

Interactive: `tracy-profiler -a 127.0.0.1` (auto-connects, GUI). Sections (Media/Transport/Jobs
bars) are visible only in the GUI — csvexport doesn't export them. Recording only happens while
a viewer/capture is connected, so trigger the interesting action during the capture window.

## Conventions

- Windows is primary — list Windows first in if/elseif branches, README tables, etc.
- macOS-native code goes in `.mm` files under `src/`, next to the `.cpp` with the Windows path; they're globbed like `.cpp` and built with ARC on Apple only. Frameworks go in the `APPLE` block of `CMakeLists.txt`.
- macOS `.app` is **ad-hoc codesigned, not notarized** — Gatekeeper warning on first launch is expected and documented in README.
- Bump version by editing `project(ScrubCut VERSION X.Y.Z)` in `CMakeLists.txt`. The generated version header and macOS Info.plist both pull from this.
- No automated tests. Smoke-test manually via the app.

## When working in this repo

- Start with `README.md` for the user-facing pitch.
- For most features the relevant code is in `src/App.cpp` plus the relevant `src/core/*` file.
- Patterns in this codebase are consistent — when adding a new feature, find the closest existing analog (chapters for read-only file metadata, `WaveformExtractor` for background scans, etc.) and copy its shape rather than inventing a new one.
