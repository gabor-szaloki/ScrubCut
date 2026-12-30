#pragma once

#include "util/FFmpegUtils.h"
#include <string>

class Demuxer {
public:
    Demuxer() = default;
    ~Demuxer();

    Demuxer(const Demuxer&) = delete;
    Demuxer& operator=(const Demuxer&) = delete;

    // Open `path`. `purpose` labels secondary opens of an already-open file
    // (frame cache, waveform scan, export): when set, the log is a single
    // "Opened (<purpose>)" line instead of the full stream/duration block.
    bool Open(const std::string& path, const char* purpose = nullptr);
    void Close();

    // Read the next packet. Returns 0 on success, AVERROR_EOF at end, or negative error.
    // Timestamps are on our timeline (see TimelineStart), as are Seek's.
    int ReadPacket(AVPacket* pkt);

    // Where the timeline's 0 is in the file's own timestamps, in AV_TIME_BASE
    // units. Recordings can start anywhere (hours in, for broadcasts) while
    // their duration counts from there, so the end would be out of reach.
    // 0 for formats that don't have that problem.
    static int64_t TimelineStart(const AVFormatContext* fmt);

    // Seek to the given timestamp (in seconds). Seeks to the keyframe at or before the target.
    bool Seek(double seconds);

    // Whether Seek lands a little ahead of the keyframe, so that the first packets
    // can be cut-off frames with misplaced timestamps (program streams).
    bool SeeksAheadOfKeyframe() const { return m_isProgramStream; }

    AVFormatContext* GetFormatContext() const { return m_fmtCtx; }
    int GetVideoStreamIndex() const { return m_videoStreamIdx; }
    int GetAudioStreamIndex() const { return m_audioStreamIdx; }

    // Switch which audio stream is active. The DemuxThread packet filter and
    // GetAudioCodecParams()/GetAudioTimeBase() all key off this index, so the
    // caller must park the pipeline + reopen the audio decoder around this.
    // Ignores out-of-range indices and indices that aren't audio streams.
    void SetAudioStreamIndex(int idx);

    AVCodecParameters* GetVideoCodecParams() const;
    AVCodecParameters* GetAudioCodecParams() const;

    double GetDuration() const; // in seconds
    AVRational GetVideoTimeBase() const;
    AVRational GetAudioTimeBase() const;
    double GetVideoFrameRate() const; // fps
    int64_t GetVideoBitRate() const;  // the whole file's if the stream has none, 0 = unknown

private:
    // Timestamp to seek to so that reading starts at a keyframe not shown after
    // `ts`, for formats with an index. FFmpeg searches that by dts, so just
    // before a keyframe it can pick that one, whose earlier-shown frames need the
    // previous GOP (open GOP). Near the end it can also land past the last
    // packet (FLV) or fail (HLS).
    int64_t SkipLateKeyframe(int64_t ts);

    // Timestamp to seek to so that reading starts at the last video keyframe
    // at or before `ts` (or just ahead of it), found by reading packets.
    int64_t FindKeyframeBefore(int64_t ts);

    AVFormatContext* m_fmtCtx = nullptr;
    int m_videoStreamIdx = -1;
    int m_audioStreamIdx = -1;
    int64_t m_timelineStart = 0;  // see TimelineStart
    // MPEG-TS/PS have no index: FFmpeg seeks to whatever packet is nearest, and
    // decoding would then only start at the next keyframe, past the target.
    bool m_seeksBetweenKeyframes = false;
    bool m_isProgramStream = false;
    int64_t m_noKeyframeBefore = INT64_MIN;  // known to have none up to here
};
