#include "core/AudioResampler.h"
#include "util/Log.h"

AudioResampler::~AudioResampler() {
    Close();
}

bool AudioResampler::Open(const AVChannelLayout& outLayout, AVSampleFormat outFormat,
                          int outRate) {
    Close();
    if (outRate <= 0 || av_channel_layout_copy(&m_outLayout, &outLayout) < 0) {
        LOG_ERROR("Audio resampler: invalid output format");
        return false;
    }
    m_outFormat = outFormat;
    m_outRate = outRate;
    return true;
}

void AudioResampler::Close() {
    swr_free(&m_swr);
    av_channel_layout_uninit(&m_outLayout);
    av_channel_layout_uninit(&m_inLayout);
    m_outFormat = AV_SAMPLE_FMT_NONE;
    m_outRate = 0;
    m_inFormat = AV_SAMPLE_FMT_NONE;
    m_inRate = 0;
}

bool AudioResampler::Prepare(const AVFrame* frame) {
    if (!IsOpen()) return false;

    // Unchanged input. m_swr is null here if this format already failed, so a
    // bad stretch is reported once rather than per frame.
    if (frame->format == m_inFormat && frame->sample_rate == m_inRate &&
        av_channel_layout_compare(&frame->ch_layout, &m_inLayout) == 0)
        return m_swr != nullptr;

    bool isChange = m_inRate > 0;
    swr_free(&m_swr);
    m_inFormat = frame->format;
    m_inRate = frame->sample_rate;
    int ret = av_channel_layout_copy(&m_inLayout, &frame->ch_layout);
    if (ret >= 0)
        ret = swr_alloc_set_opts2(&m_swr,
            &m_outLayout, m_outFormat, m_outRate,
            &m_inLayout, static_cast<AVSampleFormat>(m_inFormat), m_inRate,
            0, nullptr);
    if (ret >= 0)
        ret = swr_init(m_swr);
    if (ret < 0) {
        LOG_ERROR("Audio resampler: setup failed: %s", ff::ErrorString(ret).c_str());
        swr_free(&m_swr);
        return false;
    }

    if (isChange)
        LOG_INFO("Audio format changed mid-stream: %d Hz, %d ch",
                 m_inRate, m_inLayout.nb_channels);
    return true;
}

int AudioResampler::GetOutSamples(const AVFrame* frame) const {
    return m_swr ? swr_get_out_samples(m_swr, frame->nb_samples) : 0;
}

int AudioResampler::Convert(uint8_t** out, int outCapacity, const AVFrame* frame) {
    if (!m_swr) return AVERROR(EINVAL);
    // extended_data, not data: planar audio beyond 8 channels only lives there.
    return swr_convert(m_swr, out, outCapacity,
                       const_cast<const uint8_t**>(frame->extended_data),
                       frame->nb_samples);
}
