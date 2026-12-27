#include "core/FrameConverter.h"
#include "util/Log.h"
#include "util/Profiler.h"

extern "C" {
#include <libavutil/pixdesc.h>
}

// SWS_CS_* coefficient set for a (resolved) stream matrix.
static int SwsColorSpace(AVColorSpace cs) {
    switch (cs) {
        case AVCOL_SPC_BT709:      return SWS_CS_ITU709;
        case AVCOL_SPC_FCC:        return SWS_CS_FCC;
        case AVCOL_SPC_SMPTE240M:  return SWS_CS_SMPTE240M;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:  return SWS_CS_BT2020;
        default:                   return SWS_CS_ITU601;
    }
}

VideoColorMode FrameConverter::ColorModeForTransfer(int colorTrc) {
    switch (colorTrc) {
        case AVCOL_TRC_SMPTE2084:    return VideoColorMode::HDR_PQ;   // HDR10 / PQ
        case AVCOL_TRC_ARIB_STD_B67: return VideoColorMode::HDR_HLG;  // HLG
        default:                     return VideoColorMode::SDR;
    }
}

VideoColorPrimaries FrameConverter::PrimariesForTag(int colorPrimaries) {
    switch (colorPrimaries) {
        case AVCOL_PRI_BT709:    return VideoColorPrimaries::BT709;
        case AVCOL_PRI_SMPTE431: // DCI-P3 (approximated as P3-D65 below)
        case AVCOL_PRI_SMPTE432: return VideoColorPrimaries::DisplayP3; // P3-D65
        case AVCOL_PRI_BT2020:
        default:                 return VideoColorPrimaries::BT2020;
    }
}

AVColorSpace FrameConverter::ResolveColorSpace(AVColorSpace tagged, VideoColorMode mode,
                                               int width, int height) {
    if (tagged != AVCOL_SPC_UNSPECIFIED && tagged != AVCOL_SPC_RESERVED)
        return tagged;
    if (mode != VideoColorMode::SDR)
        return AVCOL_SPC_BT2020_NCL;
    // SD tops out at 720x576 (PAL); anything larger is HD-era BT.709.
    return (width >= 1280 || height > 576) ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
}

FrameConverter::~FrameConverter() {
    if (m_swsCtx)
        sws_freeContext(m_swsCtx);
    FreeBuffer();
}

const uint8_t* FrameConverter::Convert(AVFrame* frame) {
    PROFILE_SCOPE();
    if (!frame)
        return nullptr;

    EnsureContext(frame);
    if (!m_swsCtx)
        return nullptr;

    int needed = OutputSize();
    if (needed > m_bufferSize) {
        FreeBuffer();
        m_bufferSize = needed;
        m_buffer = static_cast<uint8_t*>(av_malloc(m_bufferSize + ConvertedFrame::kSwsPadding));
        if (!m_buffer) {
            LOG_ERROR("FrameConverter: failed to allocate %d-byte output buffer", needed);
            m_bufferSize = 0;
            return nullptr;
        }
    }

    ScaleInto(frame, m_buffer);
    return m_buffer;
}

bool FrameConverter::ConvertInto(AVFrame* frame, ConvertedFrame& dst) {
    PROFILE_SCOPE();
    if (!frame)
        return false;

    EnsureContext(frame);
    if (!m_swsCtx)
        return false;

    dst.Resize(static_cast<size_t>(OutputSize()));
    ScaleInto(frame, dst.data());
    dst.width = m_width;
    dst.height = m_height;
    return true;
}

int FrameConverter::OutputSize() const {
    return av_image_get_buffer_size(m_dstFmt, m_width, m_height, 1);
}

void FrameConverter::ScaleInto(AVFrame* frame, uint8_t* dst) {
    // sws_scale reads four plane entries from both arrays, even for packed
    // output, so they must have four elements (unused ones zeroed).
    uint8_t* dstData[4] = { dst, nullptr, nullptr, nullptr };
    int dstLinesize[4] = { m_width * 4, 0, 0, 0 };

    sws_scale(m_swsCtx,
              frame->data, frame->linesize,
              0, frame->height,
              dstData, dstLinesize);
}

void FrameConverter::EnsureContext(AVFrame* frame) {
    const int width = frame->width;
    const int height = frame->height;
    const AVPixelFormat srcFmt = static_cast<AVPixelFormat>(frame->format);
    const int trc = frame->color_trc;

    if (m_swsCtx && m_width == width && m_height == height &&
        m_srcFmt == srcFmt && m_srcTrc == trc &&
        m_srcColorSpace == frame->colorspace && m_srcRange == frame->color_range)
        return;

    PROFILE_SCOPE_N("FrameConverter::RebuildContext");

    if (m_swsCtx) {
        sws_freeContext(m_swsCtx);
        m_swsCtx = nullptr;
    }

    m_width = width;
    m_height = height;
    m_srcFmt = srcFmt;
    m_srcTrc = trc;
    m_srcColorSpace = frame->colorspace;
    m_srcRange = frame->color_range;
    m_colorMode = ColorModeForTransfer(trc);

    // Normalize deprecated JPEG-range formats to their standard equivalents.
    // The actual range is communicated via sws_setColorspaceDetails below.
    bool fullRange = (frame->color_range == AVCOL_RANGE_JPEG);
    AVPixelFormat normalizedFmt = srcFmt;
    switch (srcFmt) {
        case AV_PIX_FMT_YUVJ420P: normalizedFmt = AV_PIX_FMT_YUV420P; fullRange = true; break;
        case AV_PIX_FMT_YUVJ422P: normalizedFmt = AV_PIX_FMT_YUV422P; fullRange = true; break;
        case AV_PIX_FMT_YUVJ444P: normalizedFmt = AV_PIX_FMT_YUV444P; fullRange = true; break;
        default: break;
    }

    // HDR (PQ/HLG) is kept in 10-bit BT.2020 and tone-mapped on the GPU. SDR
    // collapses straight to 8-bit sRGB as before. X2BGR10LE packs as
    // (msb)2X 10B 10G 10R(lsb), which matches SDL_GPU_TEXTUREFORMAT_
    // R10G10B10A2_UNORM (R in the low 10 bits) on little-endian.
    const bool hdr = (m_colorMode != VideoColorMode::SDR);
    m_dstFmt = hdr ? AV_PIX_FMT_X2BGR10LE : AV_PIX_FMT_RGBA;

    m_swsCtx = sws_getContext(
        width, height, normalizedFmt,
        width, height, m_dstFmt,
        SWS_BILINEAR, nullptr, nullptr, nullptr
    );

    if (!m_swsCtx) {
        LOG_ERROR("sws_getContext failed");
        return;
    }

    // Decode with the stream's own YUV matrix and range; swscale otherwise
    // assumes limited-range BT.601. For HDR the transfer function (PQ/HLG) and
    // source primaries are deliberately left alone — the GPU tone-mapper
    // decodes them. RGB and palette sources have no matrix to undo.
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(normalizedFmt);
    if (desc && !(desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL))) {
        const AVColorSpace cs = ResolveColorSpace(frame->colorspace, m_colorMode, width, height);
        const int* table = sws_getCoefficients(SwsColorSpace(cs));
        sws_setColorspaceDetails(m_swsCtx, table, fullRange ? 1 : 0, table, 1,
                                 0, 1 << 16, 1 << 16);
    }
}

void FrameConverter::FreeBuffer() {
    if (m_buffer) {
        av_free(m_buffer);
        m_buffer = nullptr;
        m_bufferSize = 0;
    }
}
