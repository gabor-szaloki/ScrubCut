#pragma once

#include "util/Types.h"
#include "util/FFmpegUtils.h"
#include "ui/VideoTonemap.h"

#include <SDL3/SDL_gpu.h>

#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>

class FrameConverter;

class Exporter {
public:
    struct Progress {
        std::atomic<float> fraction{0.0f};
        std::atomic<int> currentItem{0};
        std::atomic<int> totalItems{0};
        std::atomic<bool> running{false};
        std::atomic<bool> finished{false};
        std::atomic<bool> error{false};

        std::mutex messageMutex;
        std::string errorMessage;

        void SetError(const std::string& msg) {
            {
                std::lock_guard<std::mutex> lock(messageMutex);
                errorMessage = msg;
            }
            error = true;
        }

        std::string GetError() const {
            std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(messageMutex));
            return errorMessage;
        }

        void Reset() {
            fraction = 0.0f;
            currentItem = 0;
            totalItems = 0;
            running = false;
            finished = false;
            error = false;
            std::lock_guard<std::mutex> lock(messageMutex);
            errorMessage.clear();
        }
    };

    Exporter() = default;
    ~Exporter();

    Exporter(const Exporter&) = delete;
    Exporter& operator=(const Exporter&) = delete;

    void Start(const std::string& inputPath, const ExportSettings& settings);
    void Cancel();

    // Provide the GPU device that converts video frames for GIF/PNG exports (on
    // the export thread's own command buffers). Must outlive the exporter's
    // last export. Without one, SDR converts on the CPU and HDR exports fail
    // with an error rather than producing wrong output.
    void SetGPUDevice(SDL_GPUDevice* device) { m_gpuDevice = device; }
    void ResetProgress() { if (!m_progress.running) m_progress.Reset(); }
    const Progress& GetProgress() const { return m_progress; }
    bool IsRunning() const { return m_progress.running; }

    // Full paths written so far by the current/last export, in export order —
    // includes fallback naming (unnamed marks, MP4-remux retry) the UI can't
    // predict. Returns a guarded copy, safe to call while exporting.
    std::vector<std::string> GetOutputPaths() const {
        std::lock_guard<std::mutex> lock(m_outputPathsMutex);
        return m_outputPaths;
    }

    // True if the two UTF-8 paths name the same existing file (case, ./..,
    // links all resolved by the OS). Used to refuse exports that would write
    // over the source video while it's being read.
    static bool IsSameFile(const std::string& a, const std::string& b);

private:
    void ExportThread();

    // Lazily set up the GPU video pass. Returns true if it's ready to use.
    bool EnsureVideoPass();

    // Convert a decoded frame to display-ready 8-bit RGBA, the way the viewport
    // shows it. Formats the GPU pass can't read go through `fallback` first.
    // `stream` supplies color tags the frame lacks. Resized to dstW x dstH
    // if the frame isn't that size. Sets the progress error on failure.
    // With `readback`, the GPU may still be working on return: it's then set to
    // the id to pass to VideoTonemap::FinishRender, else to -1 (`dst` is ready).
    bool ConvertToRGBA(const AVFrame* frame, const VideoColorTags& stream,
                       FrameConverter& fallback, int dstW, int dstH, uint8_t* dst,
                       size_t dstPitch, int* readback = nullptr);

    bool ExportSegmentStreamCopy(const std::string& inputPath,
                                  const TimeRange& range,
                                  const std::string& outputPath);

    bool ExportSegmentGIF(const std::string& inputPath,
                          const TimeRange& range,
                          const std::string& outputPath,
                          int gifWidth, double gifFps);

    bool ExportFramePNG(const std::string& inputPath,
                        const FrameMark& frame,
                        const std::string& outputPath);

    std::string BuildOutputPath(const std::string& basePath, const std::string& markName,
                                int fallbackIndex, const std::string& extension) const;

    std::thread m_thread;
    Progress m_progress;
    std::string m_inputPath;
    ExportSettings m_settings;
    std::atomic<bool> m_cancel{false};

    mutable std::mutex m_outputPathsMutex;
    std::vector<std::string> m_outputPaths;

    // GPU device for the video pass on the export thread (not owned).
    SDL_GPUDevice* m_gpuDevice = nullptr;
    VideoTonemap m_tonemap;
};
