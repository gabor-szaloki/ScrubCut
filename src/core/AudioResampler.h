#pragma once

#include "util/FFmpegUtils.h"

// Converts decoded audio frames to one fixed output format.
//
// The input side follows each frame rather than the container's codec
// parameters: a stream can change channel layout, sample format or rate
// midway (AC-3 broadcasts switch between 5.1 and stereo), and swr_convert
// reads one plane pointer per *configured* channel without checking the frame,
// so a stale configuration dereferences null planes.
class AudioResampler {
public:
    AudioResampler() = default;
    ~AudioResampler();

    AudioResampler(const AudioResampler&) = delete;
    AudioResampler& operator=(const AudioResampler&) = delete;

    // Set the output format. The input is configured by the first Prepare().
    bool Open(const AVChannelLayout& outLayout, AVSampleFormat outFormat, int outRate);
    void Close();
    bool IsOpen() const { return m_outRate > 0; }

    // Match the input configuration to the frame. Must succeed before
    // GetOutSamples / Convert are called for that frame.
    bool Prepare(const AVFrame* frame);

    // Upper bound on the samples per channel Convert() can produce.
    int GetOutSamples(const AVFrame* frame) const;

    // Returns samples per channel written, or a negative error code.
    int Convert(uint8_t** out, int outCapacity, const AVFrame* frame);

private:
    SwrContext* m_swr = nullptr; // null if the current input is unsupported

    AVChannelLayout m_outLayout = {};
    AVSampleFormat m_outFormat = AV_SAMPLE_FMT_NONE;
    int m_outRate = 0;

    AVChannelLayout m_inLayout = {};
    int m_inFormat = AV_SAMPLE_FMT_NONE;
    int m_inRate = 0;
};
