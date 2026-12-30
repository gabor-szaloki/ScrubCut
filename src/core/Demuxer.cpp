#include "core/Demuxer.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <algorithm>

Demuxer::~Demuxer() {
    Close();
}

bool Demuxer::Open(const std::string& path, const char* purpose) {
    PROFILE_SCOPE();
    Close();

    int ret = avformat_open_input(&m_fmtCtx, path.c_str(), nullptr, nullptr);
    if (ret < 0) {
        LOG_ERROR("avformat_open_input failed: %s", ff::ErrorString(ret).c_str());
        return false;
    }

    ret = avformat_find_stream_info(m_fmtCtx, nullptr);
    if (ret < 0) {
        LOG_ERROR("avformat_find_stream_info failed: %s", ff::ErrorString(ret).c_str());
        Close();
        return false;
    }

    // Find best video and audio streams
    m_videoStreamIdx = av_find_best_stream(m_fmtCtx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    m_audioStreamIdx = av_find_best_stream(m_fmtCtx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);

    if (m_videoStreamIdx < 0) {
        LOG_ERROR("No video stream found in %s", path.c_str());
        Close();
        return false;
    }

    const std::string format = m_fmtCtx->iformat->name;
    m_isProgramStream = (format == "mpeg");
    m_seeksBetweenKeyframes = (format == "mpegts" || m_isProgramStream);
    m_noKeyframeBefore = INT64_MIN;
    m_timelineStart = TimelineStart(m_fmtCtx);

    if (purpose) {
        // Secondary open of a file whose details the main open already logged.
        LOG_INFO("Opened (%s): %s", purpose, path.c_str());
    } else {
        LOG_INFO("Opened: %s", path.c_str());
        LOG_INFO("  Video stream: %d, Audio stream: %d", m_videoStreamIdx, m_audioStreamIdx);
        LOG_INFO("  Duration: %.2f seconds", GetDuration());
        LOG_INFO("  Frame rate: %.2f fps", GetVideoFrameRate());
    }

    return true;
}

void Demuxer::Close() {
    if (m_fmtCtx) {
        avformat_close_input(&m_fmtCtx);
        m_fmtCtx = nullptr;
    }
    m_videoStreamIdx = -1;
    m_audioStreamIdx = -1;
    m_timelineStart = 0;
}

int Demuxer::ReadPacket(AVPacket* pkt) {
    PROFILE_SCOPE();
    int ret = av_read_frame(m_fmtCtx, pkt);
    if (ret >= 0 && m_timelineStart != 0) {
        const int64_t start = av_rescale_q(m_timelineStart, AV_TIME_BASE_Q,
                                           m_fmtCtx->streams[pkt->stream_index]->time_base);
        if (pkt->pts != AV_NOPTS_VALUE) pkt->pts -= start;
        if (pkt->dts != AV_NOPTS_VALUE) pkt->dts -= start;
    }
    return ret;
}

int64_t Demuxer::TimelineStart(const AVFormatContext* fmt) {
    // Only where FFmpeg is known to count the duration from the first timestamp.
    // Others vary, even per file (MKV, fragmented MP4 and live FLV count from 0).
    const std::string format = fmt->iformat->name;
    const bool relative = (format == "mpegts" || format == "mpeg" || format == "hls");
    return (relative && fmt->start_time != AV_NOPTS_VALUE) ? fmt->start_time : 0;
}

bool Demuxer::Seek(double seconds) {
    PROFILE_SCOPE();
    if (!m_fmtCtx || m_videoStreamIdx < 0)
        return false;

    AVRational tb = GetVideoTimeBase();
    int64_t ts = static_cast<int64_t>(seconds / av_q2d(tb)) +
                 av_rescale_q(m_timelineStart, AV_TIME_BASE_Q, tb);

    ts = m_seeksBetweenKeyframes ? FindKeyframeBefore(ts) : SkipLateKeyframe(ts);

    int ret = av_seek_frame(m_fmtCtx, m_videoStreamIdx, ts, AVSEEK_FLAG_BACKWARD);
    if (ret < 0) {
        LOG_WARN("Seek failed: %s", ff::ErrorString(ret).c_str());
        return false;
    }
    return true;
}

int64_t Demuxer::SkipLateKeyframe(int64_t ts) {
    PROFILE_SCOPE();
    const AVStream* stream = m_fmtCtx->streams[m_videoStreamIdx];
    AVPacket* pkt = av_packet_alloc();
    int64_t from = ts;
    int64_t result = ts;
    for (double back = 0.05; back < 60.0; back *= 2.0) {
        bool found = false;
        if (av_seek_frame(m_fmtCtx, m_videoStreamIdx, from, AVSEEK_FLAG_BACKWARD) >= 0) {
            while (!found && av_read_frame(m_fmtCtx, pkt) >= 0) {
                found = (pkt->stream_index == m_videoStreamIdx);
                if (!found) av_packet_unref(pkt);
            }
        }
        const int64_t pts = pkt->pts;
        const int64_t dts = pkt->dts;
        av_packet_unref(pkt);
        if (found && (pts == AV_NOPTS_VALUE || pts <= ts)) {
            result = from;
            break;
        }
        if (stream->start_time != AV_NOPTS_VALUE && from < stream->start_time)
            break;  // nothing earlier
        if (found && dts != AV_NOPTS_VALUE)
            from = std::min(from, dts);
        from -= ff::SecondsToPts(back, stream->time_base);
    }
    av_packet_free(&pkt);
    return result;
}

int64_t Demuxer::FindKeyframeBefore(int64_t ts) {
    PROFILE_SCOPE();
    const AVStream* stream = m_fmtCtx->streams[m_videoStreamIdx];
    const int64_t second = ff::SecondsToPts(1.0, stream->time_base);
    // Where to stop: at the first packet, or where an earlier search came up
    // empty. A second lower, as a keyframe's dts can be under its pts.
    int64_t floor = m_noKeyframeBefore;
    if (stream->start_time != AV_NOPTS_VALUE)
        floor = std::max(floor, stream->start_time);
    if (floor != INT64_MIN)
        floor -= second;

    // Read up to the target from ever further back until a keyframe turns up,
    // each time only up to where the previous pass started.
    AVPacket* pkt = av_packet_alloc();
    int64_t keyframe = AV_NOPTS_VALUE;
    int64_t until = ts;
    for (int64_t back = second / 2; back < 86400 * second; back *= 2) {
        const int64_t from = ts - back;
        if (av_seek_frame(m_fmtCtx, m_videoStreamIdx, from, AVSEEK_FLAG_BACKWARD) < 0)
            break;
        int ret;
        int videoPackets = 0;
        while ((ret = av_read_frame(m_fmtCtx, pkt)) >= 0) {
            const bool video = (pkt->stream_index == m_videoStreamIdx);
            const int64_t pts = pkt->pts;
            const int64_t dts = (pkt->dts != AV_NOPTS_VALUE) ? pkt->dts : pts;
            const bool isKey = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            av_packet_unref(pkt);
            if (!video || dts == AV_NOPTS_VALUE) continue;
            if (dts > until) break;
            videoPackets++;
            // Return a dts, as that's what these demuxers search by. In PS a
            // frame can start inside the previous frame's pack; reading from
            // there gives it no pts and a wrong dts. So skip those (an earlier
            // pass start gets them right), and land a little early. The dts of
            // the packets before it can't be used: they aren't always lower.
            // Further in, a missing pts just means the file has none there. The
            // dts is right then, and the pts at most a few frames later.
            const bool shownByTs = (pts != AV_NOPTS_VALUE)
                ? pts <= ts : videoPackets > 2 && dts + second / 4 <= ts;
            if (isKey && shownByTs)
                keyframe = m_isProgramStream ? dts - second / 4 : dts;
        }
        if (keyframe != AV_NOPTS_VALUE) break;
        if (from <= floor) {
            if (ret >= 0 || ret == AVERROR_EOF)  // not cut short by a read error
                m_noKeyframeBefore = std::max(m_noKeyframeBefore, ts);
            break;
        }
        until = from + second;  // overlap, for keyframes skipped at the pass start
    }
    av_packet_free(&pkt);
    // None: start a little early, so a first keyframe just after `ts` whose dts
    // is before it isn't missed.
    return (keyframe != AV_NOPTS_VALUE) ? keyframe : ts - second;
}

void Demuxer::SetAudioStreamIndex(int idx) {
    if (!m_fmtCtx) return;
    if (idx < 0 || idx >= static_cast<int>(m_fmtCtx->nb_streams)) return;
    if (m_fmtCtx->streams[idx]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) return;
    m_audioStreamIdx = idx;
}

AVCodecParameters* Demuxer::GetVideoCodecParams() const {
    if (m_fmtCtx && m_videoStreamIdx >= 0)
        return m_fmtCtx->streams[m_videoStreamIdx]->codecpar;
    return nullptr;
}

AVCodecParameters* Demuxer::GetAudioCodecParams() const {
    if (m_fmtCtx && m_audioStreamIdx >= 0)
        return m_fmtCtx->streams[m_audioStreamIdx]->codecpar;
    return nullptr;
}

double Demuxer::GetDuration() const {
    if (!m_fmtCtx)
        return 0.0;
    if (m_fmtCtx->duration != AV_NOPTS_VALUE)
        return static_cast<double>(m_fmtCtx->duration) / AV_TIME_BASE;
    return 0.0;
}

AVRational Demuxer::GetVideoTimeBase() const {
    if (m_fmtCtx && m_videoStreamIdx >= 0)
        return m_fmtCtx->streams[m_videoStreamIdx]->time_base;
    return {1, 1};
}

AVRational Demuxer::GetAudioTimeBase() const {
    if (m_fmtCtx && m_audioStreamIdx >= 0)
        return m_fmtCtx->streams[m_audioStreamIdx]->time_base;
    return {1, 1};
}

double Demuxer::GetVideoFrameRate() const {
    if (!m_fmtCtx || m_videoStreamIdx < 0)
        return 0.0;
    AVRational fr = av_guess_frame_rate(m_fmtCtx, m_fmtCtx->streams[m_videoStreamIdx], nullptr);
    if (fr.num == 0)
        return 0.0;
    return av_q2d(fr);
}

int64_t Demuxer::GetVideoBitRate() const {
    const AVCodecParameters* par = GetVideoCodecParams();
    if (!par) return 0;
    return par->bit_rate > 0 ? par->bit_rate : m_fmtCtx->bit_rate;
}
