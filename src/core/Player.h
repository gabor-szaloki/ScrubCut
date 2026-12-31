#pragma once

#include "core/Demuxer.h"
#include "core/VideoDecoder.h"
#include "core/AudioDecoder.h"
#include "core/AudioResampler.h"
#include "core/AudioOutput.h"
#include "core/FrameConverter.h"
#include "core/Clock.h"
#include "core/PacketQueue.h"
#include "core/DecodedFrameQueue.h"
#include "core/FrameQueue.h"
#include "core/FrameCache.h"
#include "util/Types.h"

#include <thread>
#include <atomic>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <string>

class Player {
public:
    Player();
    ~Player();

    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    bool Open(const std::string& path);
    void Close();

    void Play();
    // Pause playback. By default also kicks off an async fill of the
    // step-back frame cache around the pause point (on the seek thread, same
    // as after a seek). Internal callers that immediately seek or manage the
    // cache themselves pass populateCache = false.
    void Pause(bool populateCache = true);
    void TogglePlayPause();

    void SeekTo(double seconds, bool resumeAfter = false);
    void SeekRelative(double deltaSec);
    // Show the next (+1) or previous (-1) frame, or as soon as it's decoded if it
    // isn't yet. Only pauses while playing.
    void StepFrame(int direction);

    // Called from the main thread each render frame. Returns the newly due
    // frame, or nullptr if the displayed one stays. Valid until the next call
    // that returns a frame, or Close().
    const VideoFrame* TryGetVideoFrame();

    // Whether frames may be handed out as YUV for the renderer to convert
    // (default), or always as RGB converted on the CPU. Call before Open().
    void SetYUVOutput(bool enabled) { m_yuvOutput = enabled; }

    // Apply a changed HWDecode mode to the open file. The seek thread reopens the
    // decoders and returns to the current position.
    void UpdateHardwareDecoding();

    // Called from the main thread each frame. Handles post-seek resume.
    void PollSeekComplete();

    // Per-frame queue-depth plots for the profiler (no-op unless enabled).
    void EmitProfilerPlots();

    bool IsPlaying() const { return m_playing.load(std::memory_order_relaxed); }
    // True while a seek is in flight that will resume playback when it lands.
    bool WillResumeAfterSeek() const { return m_wantsToPlay.load(std::memory_order_relaxed); }
    bool IsSeekBusy() const { return m_seekBusy.load(std::memory_order_relaxed); }
    bool HasMedia() const { return m_hasMedia; }
    bool HasAudio() const { return m_hasAudio; }
    bool IsEOF() const { return m_eof.load(std::memory_order_relaxed); }
    double GetPlaybackTime() const { return m_clock.GetTime(); }
    double GetSeekTargetTime() const {
        double t = m_pendingSeekTarget.load(std::memory_order_relaxed);
        return t >= 0.0 ? t : m_clock.GetTime();
    }
    double GetDuration() const { return m_demuxer.GetDuration(); }
    double GetFrameRate() const { return m_demuxer.GetVideoFrameRate(); }
    double GetFrameDuration() const;
    double GetVideoTimeBaseSec() const { return av_q2d(m_demuxer.GetVideoTimeBase()); }
    int GetVideoWidth() const { return m_videoDecoder.GetWidth(); }
    int GetVideoHeight() const { return m_videoDecoder.GetHeight(); }
    // Color mode of the displayed frame (SDR / HDR PQ / HDR HLG), or the
    // stream's until the first one. Can change during playback. Drives GPU
    // tone-mapping and HDR output in App.
    VideoColorMode GetVideoColorMode() const { return m_videoColorMode; }
    // Source gamut, for the tone-map shader's gamut->BT.709 conversion.
    VideoColorPrimaries GetVideoColorPrimaries() const { return m_videoColorPrimaries; }
    // Short human-readable colorspace label for the timeline, e.g.
    // "BT.2020 PQ (HDR)" or "BT.709 (SDR)". Empty when no media is open.
    const std::string& GetColorSpaceLabel() const { return m_videoColorSpaceLabel; }
    const char* GetVideoCodecName() const;
    // Whether the displayed frame was decoded in hardware, and a sentence for the
    // user on why (not). False and nullptr before the first frame.
    bool IsHardwareDecoded() const;
    const char* GetDecodeReason() const;
    int64_t GetBitRate() const;
    int64_t GetFileSize() const;

    const std::vector<Chapter>& GetChapters() const { return m_chapters; }

    // Read-only track lists extracted from the source file at Open().
    const std::vector<AudioTrackInfo>& GetAudioTracks() const { return m_audioTracks; }
    const std::vector<SubtitleTrackInfo>& GetSubtitleTracks() const { return m_subtitleTracks; }
    int GetActiveAudioStreamIndex() const { return m_demuxer.GetAudioStreamIndex(); }

    // Switch the active audio stream mid-playback. Parks the pipeline, reopens
    // the audio decoder/output/resampler for the new stream, then re-seeks to
    // the current position to refill. No-op if streamIndex is already active or
    // isn't a valid audio stream. Safe to call from the main thread.
    void SetAudioTrack(int streamIndex);

    void SetSpeed(double speed);
    double GetSpeed() const { return m_clock.GetSpeed(); }

    void SetScrubbing(bool scrubbing) {
        m_scrubbing.store(scrubbing, std::memory_order_relaxed);
    }

    void SetVolume(float volume);
    float GetVolume() const { return m_volume; }
    void SetMuted(bool muted);
    bool IsMuted() const { return m_muted; }

private:
    void DemuxThread();
    void VideoDecodeThread();
    void ConvertThread();
    void AudioDecodeThread();

    // Spawn worker threads (parked). Called from Open.
    void SpawnPipelineThreads();

    // Signal exit + join all worker threads. Called from Close.
    void StopPipelineThreads();

    // Park: signal threads to wait at top-of-loop, wake any blocked queue ops,
    // and wait for the parked count to match the thread count. After this
    // returns, queues + decoder may be safely flushed/reseeked.
    void ParkPipeline();

    // Unpark: clear queue interrupts, set pipeline active, notify_all.
    void UnparkPipeline();

    // True between Park() and Unpark(). Threads use this at the top of their
    // loop to decide whether to do work or park.
    bool IsPipelineActiveLocked() const { return m_pipelineActive; }

    // Top-of-loop park gate, called by each worker thread. Returns false if
    // the pipeline is exiting (thread should return).
    bool WorkerParkOrExit();

    // Wait for any pending async seek to complete.
    void WaitForSeek();

    // Per-frame A/V sync auto-correction (called from PollSeekComplete).
    // Video (the wall clock) is the master: measure how far the audio
    // device's actual playout position is from the clock and steer audio to
    // follow — a fraction-of-a-percent device-rate servo for small errors
    // (inaudible), DiscardUntil for large audio-behind jumps, and a hold
    // brake (device paused until the clock catches up) for large audio-ahead
    // drift when video delivery can't sustain the requested speed. Skipped
    // while the stream is dry (audio starved or ended past the audio track).
    void SyncAudioToClock();
    bool m_audioHold = false;  // runaway brake: device paused until the clock catches up

    // Drop queued audio packets whose content ends before cutoffSec (with
    // the same 25ms straddle margin used when capturing them). Pipeline must
    // be parked and the audio queue's interrupt cleared — the pop/re-push
    // cycle assumes no concurrent consumer.
    void FilterAudioQueueBefore(double cutoffSec);

    // Make `frame` the displayed one and take over its color.
    const VideoFrame* DisplayFrame(VideoFramePtr frame);
    void SetVideoColor(const VideoColorTags& tags);

    // Wrap a decoded frame for display: a reference to its YUV planes when the
    // GPU can convert them, else CPU-converted RGB in a pooled buffer. Copies
    // hardware frames to system memory first, replacing `frame`.
    VideoFramePtr PrepareFrame(VideoDecoder& decoder, FrameConverter& conv, AVFrame* frame);
    bool m_yuvOutput = true;  // set only while no file is open

    // Recycling pool for CPU-converted frame buffers (full-res 4 B/px, so worth
    // reusing). A frame is free for reuse when the pool holds the only
    // reference. Shared between ConvertThread (playing), the seek thread's
    // cache maintenance, and the sync decode paths (parked), hence the mutex.
    VideoFramePtr AcquirePooledFrame();
    std::vector<VideoFramePtr> m_framePool;
    std::mutex m_framePoolMutex;

    // Staged-frame handoff: the sync decode/step paths (main or seek thread)
    // stage one frame; TryGetVideoFrame (main thread) consumes it. The mutex
    // makes the shared_ptr handoff safe across those threads.
    void StageFrame(VideoFramePtr frame);
    VideoFramePtr TakeStagedFrame();
    void ClearStagedFrame();
    VideoFramePtr m_stagedFrame;
    std::mutex m_stagedFrameMutex;

    // Seek to targetSec, then synchronously decode forward to the target frame.
    // Flushes decoder. Pipeline must be parked. clearCache=false keeps the
    // step cache — for the resync paths, which re-seek to the frame already
    // displayed (inside the window), not to a new position.
    // `skipUnneeded`: don't decode frames before the target that no other refers to.
    bool SyncSeekAndDecode(double targetSec, bool clearCache = true, bool skipUnneeded = true);

    // The step cache: kCacheChunksBehind chunks of frames before the resting
    // playhead and one after it, regardless of keyframes. Every rest point (pause,
    // seek landing, step) posts a request, and the seek thread then moves the window
    // along, one chunk per decode pass. Going back, a pass has to start at a
    // keyframe, so it can take as long as a seek. The key repeats up to about 30
    // times a second, so with chunks of 30 frames, holding it is smooth as long as
    // a pass takes less than a second.
    static constexpr int kCacheChunkFrames = 30;
    static constexpr int kCacheChunksBehind = 2;
    static constexpr int64_t kMaxCacheBytes = 1024ll * 1024 * 1024;  // smaller chunks above that
    int CacheChunkFrames() const;
    // How far apart two timestamps can be and still mean the same frame.
    int64_t CachePtsTolerance() const;
    void PostCacheRequest(int64_t centerPts);
    // Do the most urgent pass. Returns whether there may be more to do.
    bool MaintainCache(int64_t centerPts, const std::function<bool()>& shouldAbort);
    // Decode from the keyframe at or before `seekPts`, and pass on every frame from
    // `keepFromPts` on until `onFrame` returns false. Seek thread only.
    enum class CachePass { Done, FileEnd, Aborted };
    CachePass DecodeForCache(int64_t seekPts, int64_t keepFromPts,
                             const std::function<bool()>& shouldAbort,
                             const std::function<bool(VideoFramePtr)>& onFrame);
    // Same, but go on from where the last pass stopped.
    CachePass ContinueForCache(int64_t keepFromPts, const std::function<bool()>& shouldAbort,
                               const std::function<bool(VideoFramePtr)>& onFrame);
    std::atomic<int64_t> m_cacheCenter{AV_NOPTS_VALUE};
    // Last frame out of the cache decoder, if it can go on from there, and whether
    // every frame has to be decoded (see SyncSeekAndDecode). Seek thread only.
    int64_t m_cacheDecoderPts = AV_NOPTS_VALUE;
    bool m_cacheNeedsAll = false;

    // Show the frame next to the displayed one if it's cached. Returns false if it
    // isn't, but should be soon.
    bool StepFromCache(int direction);
    int m_pendingStep = 0;  // step that waits for its frame (main thread only)
    // Displayed frame the main decoder was last lined up with. Play() can go on
    // from there, or seek if stepping went too far.
    int64_t m_decoderSyncPts = AV_NOPTS_VALUE;

    // Flush queues + decoder; bumps m_pipelineFlushGen so DemuxThread's
    // held packet (if any) is discarded as stale. Pipeline must be parked.
    void FlushPipelineState();


    // Background seek thread
    void SeekThread();
    std::thread m_seekThread;
    std::mutex m_seekMutex;
    std::condition_variable m_seekCv;
    double m_seekRequest = -1.0;          // pending seek target, -1 = none
    bool m_cacheRequest = false;          // step cache maintenance pending
    std::atomic<bool> m_seekBusy{false};   // seek thread is working
    std::atomic<double> m_pendingSeekTarget{-1.0}; // for UI: immediate seek target display
    std::atomic<bool> m_seekDone{false};   // seek completed, main thread should check
    std::atomic<bool> m_seekShouldResume{false}; // main thread should call Play()
    std::atomic<bool> m_stopSeekThread{false};
    bool m_useHardware = false;            // what the decoders were asked for (main thread only)
    std::atomic<bool> m_reopenHardware{false};  // same, for ReopenVideoDecoders
    std::atomic<bool> m_reopenDecoders{false};  // the next seek reopens them first
    void ReopenVideoDecoders();            // seek thread, pipeline parked
    std::atomic<bool> m_scrubbing{false};    // true during timeline drag (keyframe-only mode)
    bool m_seekThreadRunning = false;

    // Profiler program-phase sections: the open video (Open/Close) and the
    // transport state (Playing/Paused). Main thread only.
    void SetTransportSection(const char* label);  // nullptr = leave only
    uint32_t m_profMediaSectionId = 0;
    uint32_t m_profTransportSectionId = 0;
    const char* m_profTransportLabel = nullptr;
    double m_profTransportSpeed = 0.0;  // speed baked into the current Playing label

    // When set (!= kNoAudioSkip), AudioDecodeThread discards/trims decoded
    // samples up to this media time before writing to the output — used when
    // Play() has to rebuild the audio stream at a resume point that packet
    // granularity alone can't hit exactly.
    static constexpr double kNoAudioSkip = -1.0e18;
    std::atomic<double> m_audioSkipUntil{kNoAudioSkip};

    // Sticky flag: true when the user intends playback to continue after seeking.
    // Set by SeekTo when playback was active, cleared only when Play() is called.
    std::atomic<bool> m_wantsToPlay{false};

    Demuxer m_demuxer;
    VideoDecoder m_videoDecoder;
    AudioDecoder m_audioDecoder;
    AudioOutput m_audioOutput;
    // Owned by ConvertThread while playing (frames convert off the main
    // thread); the parked sync paths reuse it — same exclusivity rule as the
    // decoder, guaranteed by ParkPipeline.
    FrameConverter m_frameConverter;
    Clock m_clock;

    // The step cache uses its own demuxer + decoder, so filling it doesn't
    // disturb the main ones: they stay warm at the seeked position, and Play()
    // can resume instantly instead of decoding from a keyframe again.
    Demuxer m_cacheDemuxer;
    VideoDecoder m_cacheDecoder;
    FrameConverter m_cacheConverter;

    // Read-only metadata extracted from the source file at Open().
    std::vector<Chapter> m_chapters;
    std::vector<AudioTrackInfo> m_audioTracks;
    std::vector<SubtitleTrackInfo> m_subtitleTracks;

    PacketQueue m_videoPacketQueue{64};
    PacketQueue m_audioPacketQueue{64};
    DecodedFrameQueue m_decodedFrameQueue{4};
    FrameQueue m_videoFrameQueue{4};

    std::thread m_demuxThread;
    std::thread m_videoDecodeThread;
    std::thread m_convertThread;
    std::thread m_audioDecodeThread;

    std::atomic<bool> m_playing{false};
    std::atomic<bool> m_eof{false};
    bool m_hasMedia = false;
    bool m_hasAudio = false;
    VideoColorTags m_streamColor;  // fixed while open; read by the workers
    std::atomic<float> m_contentPeakNits{0.0f};  // last PQ peak seen, 0 = none
    // Color of the displayed frame (main thread only).
    VideoColorTags m_videoColorTags;
    VideoColorMode m_videoColorMode = VideoColorMode::SDR;
    VideoColorPrimaries m_videoColorPrimaries = VideoColorPrimaries::BT2020;
    std::string m_videoColorSpaceLabel;

    int64_t m_lastDisplayedPts = AV_NOPTS_VALUE;

    // Pipeline park state. The DemuxThread/VideoDecodeThread/AudioDecodeThread
    // workers run continuously between Open() and Close(); pause is
    // implemented by parking them at the top of their loop instead of
    // tearing down + respawning. Eliminates entire bug classes around
    // mid-abort lost packets and stale state. See ParkPipeline()/Unpark().
    mutable std::mutex m_pipelineMutex;
    std::condition_variable m_pipelineCv;        // wakes parked threads
    std::condition_variable m_pipelineParkedCv;  // wakes the parker
    bool m_pipelineActive = false;
    int  m_pipelineParkedCount = 0;
    int  m_pipelineThreadCount = 0;
    bool m_pipelineExit = false;

    // Generation counter bumped on every flush of the demuxer/decoder/queues.
    // DemuxThread captures this when it stashes a packet that couldn't be
    // pushed (queue full + park interrupted); on resume, if the gen has
    // changed, the held packet is stale (demuxer was repositioned) and
    // gets discarded. Without this, Pause would leak the packet across a
    // subsequent Seek.
    std::atomic<uint64_t> m_pipelineFlushGen{0};
    // Flush generation whose decoder was drained at EOF: no more frames will come.
    std::atomic<uint64_t> m_drainedGen{UINT64_MAX};

    // True when stepping moved the displayed frame to where the main decoder
    // can't go on from. Play() then re-seeks it first.
    bool m_needsResync = false;

    // Currently displayed frame — keeps the buffer TryGetVideoFrame handed to
    // the renderer alive until the next frame replaces it. Main thread only.
    VideoFramePtr m_displayedFrame;

    // ConvertThread skips frames whose content time is before this (they'd
    // be dropped by TryGetVideoFrame's catch-up anyway). Updated
    // by the main thread; kNeverDrop while paused/stepping so every frame
    // converts.
    static constexpr double kNeverDrop = -1.0e300;
    std::atomic<double> m_dropFramesBeforeSec{kNeverDrop};

    FrameCache m_frameCache;

    // When true, the clock is held paused until the first frame from decode
    // threads arrives at or after m_resumeTime. Prevents fast-forward on Play.
    bool m_waitingForResumeFrame = false;
    double m_resumeTime = 0.0;
    void StartClockAt(double sec);  // the end of that wait
    int64_t m_resumePts = AV_NOPTS_VALUE;  // displayed frame: don't go back before it

    // Volume
    float m_volume = 1.0f;
    bool m_muted = false;

    // Resampler for audio
    AudioResampler m_audioResampler;
    void SetupResampler();
};
