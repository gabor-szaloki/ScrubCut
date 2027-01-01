#include "core/VideoDecoder.h"
#include "core/HWDecode.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <algorithm>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/intreadwrite.h>
}

static constexpr const char* kCropReason =
    "This video is cropped in a way that hardware decoding gets wrong.";

VideoDecoder::~VideoDecoder() {
    Close();
}

bool VideoDecoder::Open(const AVCodecParameters* codecParams, bool quiet, bool hardware) {
    PROFILE_SCOPE();
    Close();
    if (!codecParams) return false;

    m_params = avcodec_parameters_alloc();
    if (!m_params || avcodec_parameters_copy(m_params, codecParams) < 0) {
        LOG_ERROR("Failed to copy the codec parameters");
        Close();
        return false;
    }

    // Container-level cropping (Matroska PixelCrop* elements — e.g. WebM VP9
    // coded 1920x1088 with 8 rows cropped off the bottom for a 1920x1080
    // display size). FFmpeg exports it as stream side data instead of
    // applying it; ApplyContainerCrop applies it to every decoded frame.
    m_cropTop = m_cropBottom = m_cropLeft = m_cropRight = 0;
    if (const AVPacketSideData* sd = av_packet_side_data_get(
            codecParams->coded_side_data, codecParams->nb_coded_side_data,
            AV_PKT_DATA_FRAME_CROPPING)) {
        if (sd->size >= 16) {
            unsigned top    = AV_RL32(sd->data + 0);
            unsigned bottom = AV_RL32(sd->data + 4);
            unsigned left   = AV_RL32(sd->data + 8);
            unsigned right  = AV_RL32(sd->data + 12);
            if (static_cast<int>(top + bottom) < codecParams->height &&
                static_cast<int>(left + right) < codecParams->width) {
                m_cropTop = top;
                m_cropBottom = bottom;
                m_cropLeft = left;
                m_cropRight = right;
            }
        }
    }

    bool opened = hardware && OpenCodec(true);
    if (!opened) {
        if (hardware) SetFallbackReason("The GPU's video decoder couldn't be opened.");
        opened = OpenCodec(false);
    }
    if (!opened) {
        Close();
        return false;
    }

    if (!quiet)
        LOG_INFO("Video decoder opened: %s (%s), %dx%d", m_codecCtx->codec->name,
                 m_hardware ? "hardware" : "software", GetWidth(), GetHeight());
    return true;
}

bool VideoDecoder::OpenCodec(bool hardware) {
    PROFILE_SCOPE();
    avcodec_free_context(&m_codecCtx);
    m_hardware = false;
    m_started = false;
    m_formatRejected = false;
    m_downloadFailed.store(false, std::memory_order_relaxed);
    m_failedPts.store(AV_NOPTS_VALUE, std::memory_order_relaxed);

    // The default AV1 decoder (dav1d) is software only.
    const AVCodec* codec = (hardware && m_params->codec_id == AV_CODEC_ID_AV1)
        ? avcodec_find_decoder_by_name("av1")
        : avcodec_find_decoder(m_params->codec_id);
    if (!codec) {
        LOG_ERROR("Unsupported video codec: %d", m_params->codec_id);
        return false;
    }

    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) {
        LOG_ERROR("avcodec_alloc_context3 failed");
        return false;
    }

    int ret = avcodec_parameters_to_context(m_codecCtx, m_params);
    if (ret < 0) {
        LOG_ERROR("avcodec_parameters_to_context failed: %s", ff::ErrorString(ret).c_str());
        return false;
    }

    m_codecCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    if (hardware) {
        m_codecCtx->hw_device_ctx = HWDecode::RefDevice();
        if (!m_codecCtx->hw_device_ctx)
            return false;
        m_codecCtx->opaque = this;
        m_codecCtx->get_format = &VideoDecoder::ChooseFormat;
        m_codecCtx->export_side_data |= AV_CODEC_EXPORT_DATA_FILM_GRAIN;  // see ReceiveFromCodec
        // The GPU does the work. More threads only add frames of delay, which
        // every seek has to decode past.
        m_codecCtx->thread_count = 1;
    } else {
        // Auto = min(cores + 1, 16). Note the 16 cap (MAX_AUTO_THREADS) bounds
        // frame-threaded throughput to 16 / per-frame-decode-latency, which is
        // what limits high-speed playback of heavy files on >16-core machines.
        m_codecCtx->thread_count = 0;
    }

    ret = avcodec_open2(m_codecCtx, codec, nullptr);
    if (ret < 0) {
        LOG_ERROR("avcodec_open2 failed: %s", ff::ErrorString(ret).c_str());
        return false;
    }
    m_hardware = hardware;
    return true;
}

void VideoDecoder::Close() {
    m_lastPts = AV_NOPTS_VALUE;
    m_lastStep = 0;
    ClearReplay();
    ClearPending();
    avcodec_free_context(&m_codecCtx);
    avcodec_parameters_free(&m_params);
    m_hardware = false;
    m_fallbackReason.store(nullptr, std::memory_order_relaxed);
    m_downloadFailed.store(false, std::memory_order_relaxed);
    m_restarting.store(false, std::memory_order_relaxed);
    // Frames still in use keep their buffers.
    av_buffer_pool_uninit(&m_downloadPool);
    m_downloadPoolSize = 0;
}

AVPixelFormat VideoDecoder::ChooseFormat(AVCodecContext* ctx, const AVPixelFormat* formats) {
    auto* self = static_cast<VideoDecoder*>(ctx->opaque);
    for (const AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; ++f)
        if (*f == HWDecode::PixelFormat() && !self->CropsTooMuch(ctx) &&
            !self->LosesCropOffset(ctx))
            return *f;
    // Not offered, offered and failed, or known to go wrong. The codec could go
    // on in software, but single-threaded (and AV1 not at all), so stop it and
    // open a proper one.
    self->SetFallbackReason("The GPU can't decode this video's format.");
    self->m_formatRejected = true;
    return AV_PIX_FMT_NONE;
}

bool VideoDecoder::CropsTooMuch(const AVCodecContext* ctx) {
#ifdef _WIN32
    if (ctx->coded_width <= FFALIGN(ctx->width, 16) &&
        ctx->coded_height <= FFALIGN(ctx->height, 16))
        return false;
    SetFallbackReason(kCropReason);
    return true;
#else
    (void)ctx;
    return false;
#endif
}

bool VideoDecoder::LosesCropOffset(const AVCodecContext* ctx) {
#ifdef __APPLE__
    if (m_replay.empty() || (ctx->width == ctx->coded_width && ctx->height == ctx->coded_height))
        return false;
    PROFILE_SCOPE();
    // The hardware frames don't tell, so look at the picture being decoded in
    // software, minus the slow parts.
    bool offset = false;
    const AVCodec* codec = avcodec_find_decoder(m_params->codec_id);
    AVCodecContext* sw = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVFrame* frame = av_frame_alloc();
    if (sw && frame && avcodec_parameters_to_context(sw, m_params) >= 0) {
        sw->thread_count = 1;
        sw->apply_cropping = 0;
        sw->skip_loop_filter = AVDISCARD_ALL;
        sw->skip_idct = AVDISCARD_ALL;
        if (avcodec_open2(sw, codec, nullptr) >= 0 &&
            avcodec_send_packet(sw, m_replay.back()) >= 0 &&
            avcodec_send_packet(sw, nullptr) >= 0 && avcodec_receive_frame(sw, frame) >= 0)
            offset = frame->crop_left || frame->crop_top;
    }
    if (offset) SetFallbackReason(kCropReason);
    av_frame_free(&frame);
    avcodec_free_context(&sw);
    return offset;
#else
    (void)ctx;
    return false;  // D3D12 frames do tell, see ReceiveFromCodec
#endif
}

bool VideoDecoder::BreaksReferences(const AVPacket* pkt) const {
#ifdef _WIN32
    if (m_params->codec_id != AV_CODEC_ID_H264) return false;
    // Look for an IDR slice. NAL units follow either their length (MP4, MKV) or a
    // start code (TS), as the extradata tells.
    constexpr int kNalIDR = 5;
    const uint8_t* p = pkt->data;
    const uint8_t* end = p + pkt->size;
    if (m_params->extradata_size > 4 && m_params->extradata[0] == 1) {
        const int lengthSize = (m_params->extradata[4] & 3) + 1;
        while (end - p > lengthSize) {
            size_t length = 0;
            for (int i = 0; i < lengthSize; i++) length = length << 8 | *p++;
            if ((*p & 0x1f) == kNalIDR) return false;
            if (length >= static_cast<size_t>(end - p)) break;
            p += length;
        }
    } else {
        for (; end - p > 3; p++)
            if (p[0] == 0 && p[1] == 0 && p[2] == 1 && (p[3] & 0x1f) == kNalIDR) return false;
    }
    return true;
#else
    (void)pkt;
    return false;
#endif
}

bool VideoDecoder::IsHardwareFailure(int ret) const {
    return m_formatRejected || DownloadFailed() ||
           (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF && ret != AVERROR_INVALIDDATA);
}

void VideoDecoder::RememberPacket(const AVPacket* pkt) {
    const bool key = pkt->flags & AV_PKT_FLAG_KEY;
    if (key && m_replayOverflow)
        ClearReplay();
    if (m_replayOverflow) return;

    // Where the second GOP starts, or the end if there's only one.
    auto secondGop = [&] {
        size_t i = 1;
        while (i < m_replay.size() && !(m_replay[i]->flags & AV_PKT_FLAG_KEY)) i++;
        return std::min(i, m_replay.size());
    };
    auto dropFirst = [&](size_t count) {
        for (; count > 0; count--) {
            m_replayBytes -= m_replay.front()->size;
            av_packet_free(&m_replay.front());
            m_replay.pop_front();
        }
    };
    // Drop GOPs that are far enough back, and earlier if they take up too much.
    while (!m_replay.empty()) {
        const size_t next = secondGop();
        const bool last = next == m_replay.size();
        const bool tooBig = m_replayBytes + pkt->size > kMaxReplayBytes;
        if (last ? !(key && tooBig) : !tooBig && m_replay.size() - next < kMinReplayPackets)
            break;
        dropFirst(next);
    }
    AVPacket* ref = (m_replayBytes + pkt->size <= kMaxReplayBytes) ? av_packet_clone(pkt) : nullptr;
    if (!ref) {
        ClearReplay();
        m_replayOverflow = true;
        return;
    }
    m_replay.push_back(ref);
    m_replayBytes += pkt->size;
}

void VideoDecoder::ClearReplay() {
    for (AVPacket* p : m_replay) av_packet_free(&p);
    m_replay.clear();
    m_replayBytes = 0;
    m_replayOverflow = false;
    m_draining = false;
    m_skipToKeyframe = false;
    m_resumeAfter = AV_NOPTS_VALUE;
}

void VideoDecoder::ClearPending() {
    for (AVFrame* f : m_pending) av_frame_free(&f);
    m_pending.clear();
}

void VideoDecoder::SetFallbackReason(const char* reason) {
    const char* none = nullptr;
    m_fallbackReason.compare_exchange_strong(none, reason, std::memory_order_acq_rel);
}

int VideoDecoder::FallBackToSoftware() {
    PROFILE_SCOPE();
    SetFallbackReason(DownloadFailed() ? "Getting a frame from the GPU failed."
                                       : "The GPU failed to decode this video.");
    LOG_WARN("Switching to software decoding: %s", FallbackReason());

    // Resume after the last frame handed out, or at the first one that couldn't
    // be downloaded.
    int64_t resumeAfter = m_lastPts;
    const int64_t failedPts = m_failedPts.load(std::memory_order_relaxed);
    if (failedPts != AV_NOPTS_VALUE) {
        resumeAfter = std::min(resumeAfter, failedPts - 1);
        ClearPending();  // later than that, so they get decoded again
    }

    std::deque<AVPacket*> packets;
    packets.swap(m_replay);
    const bool incomplete = m_replayOverflow;
    const bool draining = m_draining;
    ClearReplay();
    m_skipToKeyframe = incomplete;
    m_lastPts = AV_NOPTS_VALUE;
    m_lastStep = 0;

    m_resumeAfter = resumeAfter;

    const bool opened = OpenCodec(false);
    auto receiveAll = [&] {
        while (AVFrame* f = av_frame_alloc()) {
            if (ReceiveFromCodec(f) < 0) {
                av_frame_free(&f);
                break;
            }
            m_pending.push_back(f);
        }
    };
    for (AVPacket* p : packets) {
        if (opened) {
            avcodec_send_packet(m_codecCtx, p);
            receiveAll();
        }
        av_packet_free(&p);
    }
    if (!opened) {
        avcodec_free_context(&m_codecCtx);
        return AVERROR(EINVAL);
    }
    LOG_INFO("Video decoder reopened: %s (software)", m_codecCtx->codec->name);
    if (draining) {
        avcodec_send_packet(m_codecCtx, nullptr);
        receiveAll();
    }
    return 0;
}

int VideoDecoder::SendToCodec(const AVPacket* pkt) {
    int ret = avcodec_send_packet(m_codecCtx, pkt);
    if (ret != AVERROR(EAGAIN)) return ret;
    // The codec still holds frames, because the caller stopped at the one it was
    // after, and won't take the packet until they are out.
    while (AVFrame* f = av_frame_alloc()) {
        ret = ReceiveFromCodec(f);
        if (ret < 0) {
            av_frame_free(&f);
            break;
        }
        m_pending.push_back(f);
    }
    if (m_hardware && IsHardwareFailure(ret)) return ret;
    return avcodec_send_packet(m_codecCtx, pkt);
}

int VideoDecoder::ReceiveFromCodec(AVFrame* frame) {
    int ret = avcodec_receive_frame(m_codecCtx, frame);
    if (ret < 0) return ret;
    if (m_resumeAfter != AV_NOPTS_VALUE) {
        // Replayed after a fallback. The caller already has the frames up to here.
        // (Some only come out with later packets, as the decoder uses threads.)
        FinishFrame(frame);
        while (frame->pts != AV_NOPTS_VALUE && frame->pts <= m_resumeAfter) {
            ret = avcodec_receive_frame(m_codecCtx, frame);
            if (ret < 0) return ret;
            FinishFrame(frame);
        }
        m_resumeAfter = AV_NOPTS_VALUE;
        return 0;
    }
#ifdef _WIN32
    // Things FFmpeg's D3D12 decoder gets wrong: it ignores film grain, and makes
    // surfaces too small for pictures that are cropped at the left or top.
    const bool cropped = frame->crop_left || frame->crop_top;
    if (m_hardware && (cropped || av_frame_get_side_data(frame, AV_FRAME_DATA_FILM_GRAIN_PARAMS))) {
        SetFallbackReason(cropped ? kCropReason
                                  : "This video has film grain, which hardware decoding leaves out.");
        av_frame_unref(frame);
        return AVERROR_PATCHWELCOME;
    }
#endif
    FinishFrame(frame);
    return 0;
}

int VideoDecoder::SendPacket(AVPacket* pkt, bool frameUnneeded) {
    PROFILE_SCOPE();
    if (!m_codecCtx) return AVERROR(EINVAL);
    m_codecCtx->skip_frame = frameUnneeded ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    if (m_hardware) {
        if (pkt) RememberPacket(pkt);
        else     m_draining = true;
        if (pkt && !m_started) {
            m_started = true;
            if (BreaksReferences(pkt)) {
                SetFallbackReason("This video has open GOPs, which hardware decoding gets wrong.");
                return FallBackToSoftware();
            }
        }
        int ret = DownloadFailed() ? 0 : SendToCodec(pkt);
        return IsHardwareFailure(ret) ? FallBackToSoftware() : ret;
    }
    if (m_skipToKeyframe && pkt) {
        if (!(pkt->flags & AV_PKT_FLAG_KEY)) return 0;
        m_skipToKeyframe = false;
    }
    return SendToCodec(pkt);
}

void VideoDecoder::FinishFrame(AVFrame* frame) {
    // Program streams leave some frames without a pts, more so right after a
    // seek. The player can't place those (and would wait for them forever).
    if (frame->pts == AV_NOPTS_VALUE)
        frame->pts = frame->best_effort_timestamp;
    // The very last one can lack even that: assume it follows on evenly.
    if (frame->pts == AV_NOPTS_VALUE && m_lastPts != AV_NOPTS_VALUE && m_lastStep > 0)
        frame->pts = m_lastPts + m_lastStep;
    if (frame->pts != AV_NOPTS_VALUE) {
        if (m_lastPts != AV_NOPTS_VALUE) m_lastStep = frame->pts - m_lastPts;
        m_lastPts = frame->pts;
    }
    // Hardware frames can only be cropped once they are downloaded.
    if (!frame->hw_frames_ctx)
        ApplyContainerCrop(frame);
}

int VideoDecoder::ReceiveFrame(AVFrame* frame) {
    PROFILE_SCOPE();
    if (!m_codecCtx) return AVERROR(EINVAL);
    if (m_hardware && (m_pending.empty() || DownloadFailed())) {
        int ret = DownloadFailed() ? 0 : ReceiveFromCodec(frame);
        if (!IsHardwareFailure(ret)) return ret;
        ret = FallBackToSoftware();
        if (ret < 0) return ret;
    }
    if (m_pending.empty())
        return ReceiveFromCodec(frame);
    av_frame_unref(frame);
    av_frame_move_ref(frame, m_pending.front());
    av_frame_free(&m_pending.front());
    m_pending.pop_front();
    return 0;
}

bool VideoDecoder::Download(AVFrame* frame) {
    if (!frame->hw_frames_ctx) return true;
    PROFILE_SCOPE();
    if (ComesAgain()) return false;

    const auto* hw = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    AVFrame* sw = av_frame_alloc();
    int ret = AVERROR(ENOMEM);
#ifdef __APPLE__
    if (!HWDecode::WaitDecoded(frame)) {
        av_frame_free(&sw);
        SetFallbackReason("The GPU failed to decode this video.");
        SetDownloadFailed(frame, "decoding it failed");
        return false;
    }
    // The CPU can read the decoder's surfaces directly, and VideoToolbox makes
    // more of them as needed, so just hold on to this one. (They count towards
    // the system's memory use, not the app's.)
    if (sw) {
        sw->format = hw->sw_format;
        ret = av_hwframe_map(sw, frame, AV_HWFRAME_MAP_READ);
        if (ret >= 0)
            ret = av_frame_copy_props(sw, frame);
    }
#else
    // Copy into pooled buffers: fresh ones cost as much again in page faults.
    if (sw) {
        constexpr int kAlign = 64;
        sw->format = hw->sw_format;
        sw->width = hw->width;
        sw->height = hw->height;
        ptrdiff_t strides[4] = {};
        size_t sizes[4] = {};
        ret = av_image_fill_linesizes(sw->linesize, hw->sw_format, FFALIGN(hw->width, kAlign));
        for (int i = 0; i < 4; i++)
            strides[i] = sw->linesize[i] = FFALIGN(sw->linesize[i], kAlign);
        if (ret >= 0)
            ret = av_image_fill_plane_sizes(sizes, hw->sw_format, hw->height, strides);
        if (ret >= 0) {
            const size_t total = sizes[0] + sizes[1] + sizes[2] + sizes[3] + 2 * kAlign;
            if (total != m_downloadPoolSize) {
                av_buffer_pool_uninit(&m_downloadPool);
                m_downloadPool = av_buffer_pool_init(total, nullptr);
                m_downloadPoolSize = total;
            }
            sw->buf[0] = m_downloadPool ? av_buffer_pool_get(m_downloadPool) : nullptr;
            ret = sw->buf[0] ? 0 : AVERROR(ENOMEM);
        }
        if (ret >= 0) {
            uint8_t* base = reinterpret_cast<uint8_t*>(
                FFALIGN(reinterpret_cast<uintptr_t>(sw->buf[0]->data), kAlign));
            av_image_fill_pointers(sw->data, hw->sw_format, hw->height, base, sw->linesize);
            ret = av_hwframe_transfer_data(sw, frame, 0);
        }
        if (ret >= 0)
            ret = av_frame_copy_props(sw, frame);
    }
#endif
    if (ret < 0) {
        av_frame_free(&sw);
        SetDownloadFailed(frame, ff::ErrorString(ret).c_str());
        return false;
    }

    sw->width = frame->width;
    sw->height = frame->height;
    ApplyContainerCrop(sw);
    av_frame_unref(frame);
    av_frame_move_ref(frame, sw);
    av_frame_free(&sw);
    return true;
}

void VideoDecoder::SetDownloadFailed(const AVFrame* frame, const char* error) {
    if (DownloadFailed()) return;
    LOG_WARN("Getting a frame from the GPU failed: %s", error);
    m_failedPts.store(frame->pts, std::memory_order_relaxed);
    m_restarting.store(true, std::memory_order_release);
    m_downloadFailed.store(true, std::memory_order_release);
}

bool VideoDecoder::CanDrawDirectly(AVFrame* frame) const {
    return !ComesAgain() && !(m_cropTop | m_cropLeft) && HWDecode::CanDrawDirectly(frame);
}

bool VideoDecoder::WaitDecoded(AVFrame* frame) {
    if (ComesAgain()) return false;
    if (!HWDecode::WaitDecoded(frame)) {
        SetDownloadFailed(frame, "the GPU was reset or removed");
        return false;
    }
    frame->width -= static_cast<int>(m_cropRight);
    frame->height -= static_cast<int>(m_cropBottom);
    return true;
}

void VideoDecoder::ApplyContainerCrop(AVFrame* frame) {
    if (!(m_cropTop | m_cropBottom | m_cropLeft | m_cropRight)) return;
    frame->crop_top    += m_cropTop;
    frame->crop_bottom += m_cropBottom;
    frame->crop_left   += m_cropLeft;
    frame->crop_right  += m_cropRight;
    av_frame_apply_cropping(frame, 0);
}

void VideoDecoder::Flush() {
    m_lastPts = AV_NOPTS_VALUE;
    m_lastStep = 0;
    m_started = false;
    ClearReplay();
    ClearPending();
    if (m_hardware && DownloadFailed())
        FallBackToSoftware();
    else if (m_codecCtx) {
        avcodec_flush_buffers(m_codecCtx);
        // FFmpeg's HEVC decoder keeps the frames it had ready for output, and
        // a seek backwards would take one of those for its target.
        if (m_hardware) {
            if (AVFrame* stale = av_frame_alloc()) {
                while (avcodec_receive_frame(m_codecCtx, stale) >= 0) av_frame_unref(stale);
                av_frame_free(&stale);
            }
        }
    }
    // Leftover hardware frames can still have failed after a fallback.
    m_downloadFailed.store(false, std::memory_order_relaxed);
    m_restarting.store(false, std::memory_order_relaxed);
}

void VideoDecoder::DrainAtEOF(AVFrame* tmp, const std::function<bool(AVFrame*)>& onFrame) {
    PROFILE_SCOPE();
    if (!m_codecCtx) return;
    SendPacket(nullptr);
    // ReceiveFrame unrefs `tmp` before refilling, so the helper doesn't need to.
    // If onFrame returns false, the caller may want to take ownership of `tmp` —
    // leave it intact.
    while (ReceiveFrame(tmp) == 0) {
        if (!onFrame(tmp)) break;
    }
}

int VideoDecoder::GetWidth() const {
    return m_codecCtx ? m_codecCtx->width - static_cast<int>(m_cropLeft + m_cropRight) : 0;
}

int VideoDecoder::GetHeight() const {
    return m_codecCtx ? m_codecCtx->height - static_cast<int>(m_cropTop + m_cropBottom) : 0;
}
