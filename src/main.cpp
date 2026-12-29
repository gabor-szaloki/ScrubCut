#include "App.h"
#include "util/CommandLine.h"
#include "util/Profiler.h"
#include "export/Exporter.h"
#include "util/FFmpegUtils.h"
#include "util/GPUDevice.h"
#include "util/Log.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <chrono>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <optional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

// GPU device for headless GIF/PNG exports, which convert video frames the same
// way the UI does. No window needed. If there's no usable GPU the export still
// runs: SDR falls back to the CPU, HDR reports an error.
struct HeadlessGPU {
    SDL_GPUDevice* device = nullptr;
    HeadlessGPU() {
        PROFILE_SCOPE_N("HeadlessGPU::Init");
        SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");  // no Dock icon or focus steal
        if (SDL_Init(SDL_INIT_VIDEO))
            device = CreateGPUDevice();
        if (!device)
            LOG_WARN("No GPU device (%s), converting video on the CPU", SDL_GetError());
    }
    ~HeadlessGPU() {
        if (device) SDL_DestroyGPUDevice(device);
        SDL_Quit();
    }
};

// Headless single-segment export:
//   ScrubCut -export-segment <startSec> <endSec> <inputPath> [outputBasePath] [-gif] [-speed <x>]
// outputBasePath works the same as the UI's "output directory + base name":
// the exporter appends the mark name and source extension. If omitted, the
// default is the input file's directory + stem, matching the UI default.
// -gif exports a GIF with default settings; -speed sets the playback speed
// (1 = source).
static int RunExportSegment(int argc, char* argv[]) {
    if (argc < 5) {
        fprintf(stderr,
            "usage: -export-segment <startSec> <endSec> <input> [outputBase] [-gif] [-speed <x>]\n");
        return 1;
    }
    std::string input = argv[4];
    std::string outputBase = (argc >= 6 && argv[5][0] != '-') ? argv[5] : "";
    if (outputBase.empty()) {
        std::filesystem::path p(input);
        outputBase = (p.parent_path() / p.stem()).string();
    }

    ExportSettings s;
    s.outputPath = outputBase;
    TimeRange r;
    r.startSec = std::stod(argv[2]);
    r.endSec   = std::stod(argv[3]);
    r.name     = "001";
    r.colorIndex = 0;
    r.mode = CommandLine::Get().HasFlag("-gif") ? ExportMode::GIF : ExportMode::SourceFormat;
    r.speed = std::stod(CommandLine::Get().GetValue("-speed", "1"));
    s.segments.push_back(r);

    // Declared before the exporter so it outlives it. Stream copy needs no GPU.
    std::optional<HeadlessGPU> gpu;
    if (r.mode == ExportMode::GIF)
        gpu.emplace();

    Exporter exp;
    if (gpu)
        exp.SetGPUDevice(gpu->device);
    exp.Start(input, s);
    while (exp.IsRunning())
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (exp.GetProgress().error) {
        fprintf(stderr, "export failed: %s\n", exp.GetProgress().GetError().c_str());
        return 1;
    }
    return 0;
}

// Headless single-frame PNG export:
//   ScrubCut -export-frame <timeSec> <inputPath> [outputBasePath]
// Same frame resolution as a frame mark exported from the UI. Output is
// <outputBase>_001.png.
static int RunExportFrame(int argc, char* argv[]) {
    if (argc < 4) {
        fprintf(stderr, "usage: -export-frame <timeSec> <input> [outputBase]\n");
        return 1;
    }
    std::string input = argv[3];
    std::string outputBase = (argc >= 5 && argv[4][0] != '-') ? argv[4] : "";
    if (outputBase.empty()) {
        std::filesystem::path p(input);
        outputBase = (p.parent_path() / p.stem()).string();
    }

    ExportSettings s;
    s.outputPath = outputBase;
    FrameMark f;
    f.timeSec = std::stod(argv[2]);
    f.name = "001";
    f.colorIndex = 0;
    s.frames.push_back(f);

    HeadlessGPU gpu;  // declared before the exporter so it outlives it
    Exporter exp;
    exp.SetGPUDevice(gpu.device);
    exp.Start(input, s);
    while (exp.IsRunning())
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (exp.GetProgress().error) {
        fprintf(stderr, "export failed: %s\n", exp.GetProgress().GetError().c_str());
        return 1;
    }
    return 0;
}

// FFmpeg's log output, minus a false alarm. Seeking in Dolby Vision HEVC (e.g.
// iPhone recordings) skips the undecodable frames after the keyframe, but the
// decoder keeps their metadata and warns about it, several times per seek.
static void FFmpegLog(void* ctx, int level, const char* fmt, va_list args) {
    if (strncmp(fmt, "Multiple Dolby Vision RPUs found in one AU", 42) == 0)
        return;
    av_log_default_callback(ctx, level, fmt, args);
}

int main(int argc, char* argv[]) {
    CommandLine::Get().Init(argc, argv);
    av_log_set_callback(FFmpegLog);

    // Arm the Tracy profiler before anything else runs so a waiting viewer
    // (tracy-profiler -a 127.0.0.1) can catch the startup flow. The on-demand
    // handshake still races the first ~100 ms; -profile-wait closes that by
    // blocking (bounded) until a viewer attaches. Also toggleable at runtime
    // via Help > Enable Tracy Instrumentation.
    const bool profileWait = CommandLine::Get().HasFlag("-profile-wait");
    if (profileWait || CommandLine::Get().HasFlag("-profile"))
        Profiler::SetEnabled(true);
    if (profileWait) {
        for (int i = 0; i < 1000 && !Profiler::IsConnected(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"ScrubCut Main");
#endif

#ifdef _WIN32
    // The executable uses the Windows subsystem (no console by default).
    // Allocate a console for stdout/stderr output when -log is passed.
    if (CommandLine::Get().HasFlag("-log")) {
        AllocConsole();
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    }
#endif

    if (CommandLine::Get().HasFlag("-export-segment")) {
        int rc = RunExportSegment(argc, argv);
        Profiler::Shutdown();
        return rc;
    }
    if (CommandLine::Get().HasFlag("-export-frame")) {
        int rc = RunExportFrame(argc, argv);
        Profiler::Shutdown();
        return rc;
    }

    App app;

    if (!app.Init())
        return 1;

    app.Run();
    app.Shutdown();
    Profiler::Shutdown();

    return 0;
}
