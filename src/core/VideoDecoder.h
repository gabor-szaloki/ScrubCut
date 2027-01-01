#pragma once

#include "util/FFmpegUtils.h"

#include <atomic>
#include <deque>
#include <functional>

// Decodes in software, or in hardware when asked to. Hardware frames stay on the
// GPU until Download(), or for good if they can be drawn from there. If hardware
// can't decode the stream, or fails later on, the decoder carries on in software
// from the same frame.
class VideoDecoder {
public:
    VideoDecoder() = default;
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // `quiet` suppresses the success log line — used by secondary decoders
    // (frame cache, export) whose codec/dimensions the main open already logged.
    // `hardware`: try hardware decoding (see HWDecode::ShouldUse).
    bool Open(const AVCodecParameters* codecParams, bool quiet = false, bool hardware = false);
    void Close();

    // Send a packet to the decoder. Pass nullptr to flush. `frameUnneeded`: only
    // decode it if other frames refer to it, and don't count on getting its frame.
    int SendPacket(AVPacket* pkt, bool frameUnneeded = false);

    // Receive a decoded frame. Returns 0 on success, AVERROR(EAGAIN) if needs more input,
    // AVERROR_EOF if flushed.
    int ReceiveFrame(AVFrame* frame);

    // Copy a hardware frame to system memory, in place. No-op for software
    // frames. The copy costs a millisecond or more, so only do it for frames
    // whose pixels are needed. May run on another thread than decoding, but only
    // one at a time. On failure the decoder switches to software and returns
    // this frame again.
    bool Download(AVFrame* frame);

    // Whether a hardware frame can be drawn from the GPU memory it's in. Then call
    // WaitDecoded instead of Download. Same rules, but the frame stays there, and may
    // be smaller than its texture: only the top left part is to be shown.
    bool CanDrawDirectly(AVFrame* frame) const;
    bool WaitDecoded(AVFrame* frame);

    // Whether one of these failed and the switch to software is still to come
    // (with the next packet, frame or flush).
    bool DownloadFailed() const { return m_downloadFailed.load(std::memory_order_acquire); }

    // Why it decodes in software although it was asked for hardware: a sentence for
    // the user, or nullptr if it doesn't. May be called from any thread.
    const char* FallbackReason() const { return m_fallbackReason.load(std::memory_order_acquire); }

    // Flush decoder state (call after seeking).
    void Flush();

    // Drain frames buffered inside the decoder pipeline at the end of a
    // stream. Send a NULL packet to signal end-of-input, then pull every
    // frame the decoder has held back, calling `onFrame(tmp)` once per
    // frame. The callback returns true to keep going, false to stop
    // early — when stopping, `tmp` retains the last frame's data so the
    // caller can take ownership (e.g. via av_frame_move_ref).
    //
    // WHY THIS EXISTS: VideoDecoder runs the codec with FF_THREAD_FRAME,
    // which decodes several frames in parallel and emits them in display
    // order. As a side effect, the last ~thread_count frames are still
    // in the threading pipeline when the demuxer reports EOF — they
    // haven't been returned by ReceiveFrame yet. A naive read loop
    // ("ReadPacket / SendPacket / drain ReceiveFrame; on EOF break")
    // therefore loses those trailing frames. They emerge only after we
    // explicitly send a NULL packet to flush the pipeline.
    //
    // Concretely, at the end of a video this manifests as: scrubbing to
    // the very end lands a frame too early, frame-stepping past the
    // last GOP can't reach the final frames, the cache is missing the
    // tail entries so backward-step jumps over them, and playback stops
    // ~thread_count frames short of the actual end. Calling DrainAtEOF
    // after any read-to-EOF loop fixes all of those at once.
    //
    // After this returns the decoder is in "drained" state; call
    // Flush() before sending more packets to it.
    void DrainAtEOF(AVFrame* tmp, const std::function<bool(AVFrame*)>& onFrame);

    // Display dimensions: coded size minus any container-level cropping.
    int GetWidth() const;
    int GetHeight() const;
private:
    bool OpenCodec(bool hardware);
    static AVPixelFormat ChooseFormat(AVCodecContext* ctx, const AVPixelFormat* formats);
    // Whether FFmpeg's VideoToolbox decoder would show the picture shifted,
    // because it ignores how much is cropped off at the left and top.
    bool LosesCropOffset(const AVCodecContext* ctx);
    // Whether FFmpeg's D3D12 decoder would write outside its textures. It makes them
    // as big as the cropped picture, but the GPU decodes all of it, in 16x16 blocks.
    // NVIDIA's driver then removes the device, and with it all that the app draws.
    bool CropsTooMuch(const AVCodecContext* ctx);
    // Whether hardware would get the pictures from here on wrong. An H.264 keyframe
    // that isn't an IDR (open GOP) can follow pictures we never decoded. FFmpeg makes
    // placeholders for those, but passes them to D3D12 as the keyframe itself, which
    // then predicts from the wrong picture. VideoToolbox isn't told about them, and
    // has shown wrong pictures after seeks too (it may still have older ones).
    bool BreaksReferences(const AVPacket* firstPacket) const;
    // Whether hardware decoding failed, as opposed to the stream being damaged.
    bool IsHardwareFailure(int ret) const;
    // Whether not to use this hardware frame, as one before it failed. The decoder
    // starts over from that one, so this one comes again too.
    bool ComesAgain() const { return m_restarting.load(std::memory_order_acquire); }
    // Replace the hardware decoder with a software one in the same state.
    int FallBackToSoftware();
    // Note what's about to make it fall back. The first reason counts.
    void SetFallbackReason(const char* reason);
    void RememberPacket(const AVPacket* pkt);
    void ClearReplay();
    void ClearPending();
    // A frame couldn't be read. Has the decoder switch to software.
    void SetDownloadFailed(const AVFrame* frame, const char* error);
    int SendToCodec(const AVPacket* pkt);
    int ReceiveFromCodec(AVFrame* frame);

    // Post-process a decoded frame before handing it out.
    void FinishFrame(AVFrame* frame);
    // Apply container-level (e.g. Matroska PixelCrop*) cropping to a decoded
    // frame. Codec-level cropping is applied by libavcodec itself; container
    // cropping is exported as stream side data and is the caller's job.
    void ApplyContainerCrop(AVFrame* frame);

    AVCodecContext* m_codecCtx = nullptr;
    AVCodecParameters* m_params = nullptr;

    bool m_hardware = false;
    bool m_started = false;         // got a packet since it was opened or flushed
    bool m_formatRejected = false;  // the GPU can't decode this stream
    std::atomic<const char*> m_fallbackReason{nullptr};
    std::atomic<bool> m_downloadFailed{false};
    std::atomic<bool> m_restarting{false};  // since then, until the next flush
    std::atomic<int64_t> m_failedPts{AV_NOPTS_VALUE};  // first frame that failed to download
    AVBufferPool* m_downloadPool = nullptr;  // used by Download only
    size_t m_downloadPoolSize = 0;

    // Frames taken out of the codec that are still to be returned.
    std::deque<AVFrame*> m_pending;

    // For FallBackToSoftware: packets sent to hardware, from a keyframe on. That's the
    // last one with at least kMinReplayPackets after it, as a frame can turn out to
    // have failed when that many more were sent (being decoded, held back for
    // reordering, and in the player's queue).
    static constexpr size_t kMinReplayPackets = 32;
    static constexpr int64_t kMaxReplayBytes = 128 * 1024 * 1024;
    std::deque<AVPacket*> m_replay;
    int64_t m_replayBytes = 0;
    bool m_replayOverflow = false;  // GOP too big to keep
    bool m_draining = false;        // end of stream was signaled
    bool m_skipToKeyframe = false;  // fell back without a complete GOP
    int64_t m_resumeAfter = AV_NOPTS_VALUE;  // fell back, drop the frames up to here

    // Last frame handed out, and its distance from the one before (see FinishFrame).
    int64_t m_lastPts = AV_NOPTS_VALUE;
    int64_t m_lastStep = 0;
    unsigned m_cropTop = 0, m_cropBottom = 0, m_cropLeft = 0, m_cropRight = 0;
};
