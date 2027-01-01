#include "core/FrameConverter.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavutil/mastering_display_metadata.h>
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

// Luma weights (Kr, Kb) of the same set, for the GPU conversion.
static void LumaWeights(AVColorSpace cs, double& kr, double& kb) {
    switch (cs) {
        case AVCOL_SPC_BT709:      kr = 0.2126; kb = 0.0722; break;
        case AVCOL_SPC_FCC:        kr = 0.30;   kb = 0.11;   break;
        case AVCOL_SPC_SMPTE240M:  kr = 0.212;  kb = 0.087;  break;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:  kr = 0.2627; kb = 0.0593; break;
        default:                   kr = 0.299;  kb = 0.114;  break;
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
}

// HLG is relative, and we decode it for its nominal 1000 nits. PQ is absolute up
// to 10000: go by the frame's metadata, 0 if it has none.
static float ContentPeakNits(const AVFrame* frame, VideoColorMode mode) {
    if (mode != VideoColorMode::HDR_PQ)
        return VideoFrame::kDefaultPeakNits;
    float peak = 0.0f;
    if (const AVFrameSideData* sd =
            av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
        const auto* md = reinterpret_cast<const AVMasteringDisplayMetadata*>(sd->data);
        if (md->has_luminance)
            peak = static_cast<float>(av_q2d(md->max_luminance));
    }
    if (const AVFrameSideData* sd =
            av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
        const auto* cll = reinterpret_cast<const AVContentLightMetadata*>(sd->data);
        if (cll->MaxCLL > 0)
            peak = (peak > 0.0f) ? std::min(peak, static_cast<float>(cll->MaxCLL))
                                 : static_cast<float>(cll->MaxCLL);
    }
    // Implausibly low values would clip ordinary highlights.
    return (peak > 0.0f) ? std::clamp(peak, 400.0f, 10000.0f) : 0.0f;
}

void FrameConverter::SetColor(const AVFrame* frame, const VideoColorTags& stream,
                              VideoFrame& dst) {
    dst.colorTags = stream;
    if (frame->color_trc != AVCOL_TRC_UNSPECIFIED && frame->color_trc != AVCOL_TRC_RESERVED0)
        dst.colorTags.transfer = frame->color_trc;
    if (frame->color_primaries != AVCOL_PRI_UNSPECIFIED &&
        frame->color_primaries != AVCOL_PRI_RESERVED0)
        dst.colorTags.primaries = frame->color_primaries;

    // FFmpeg's HEVC and H.264 decoders never drop an HLG override (alternative
    // transfer SEI) once seen, so SDR following an HLG section is still tagged
    // HLG. HLG is BT.2020 only, so other primaries give it away — unless the
    // whole stream is tagged that way. BT.2020 SDR can't be told apart.
    const int primaries = dst.colorTags.primaries;
    if (dst.colorTags.transfer == AVCOL_TRC_ARIB_STD_B67 && primaries != AVCOL_PRI_BT2020 &&
        primaries != AVCOL_PRI_UNSPECIFIED &&
        !(stream.transfer == AVCOL_TRC_ARIB_STD_B67 && stream.primaries == primaries))
        dst.colorTags.transfer = AVCOL_TRC_UNSPECIFIED;

    dst.colorMode = ColorModeForTransfer(dst.colorTags.transfer);
    dst.colorPrimaries = PrimariesForTag(dst.colorTags.primaries);
    dst.peakNits = ContentPeakNits(frame, dst.colorMode);
}

bool FrameConverter::ConvertInto(const AVFrame* frame, const VideoColorTags& stream,
                                 VideoFrame& dst) {
    PROFILE_SCOPE();
    if (!frame)
        return false;

    SetColor(frame, stream, dst);
    EnsureContext(frame, dst.colorMode);
    if (!m_swsCtx)
        return false;

    // swscale's fast x86 YUV -> RGB path skips the last columns when rows aren't
    // padded to its block size. Convert with padding, then pack the rows.
    const size_t rowBytes = static_cast<size_t>(m_width) * 4;
    const size_t stride = (rowBytes + 63) / 64 * 64;  // 16 px
    dst.Resize(stride * m_height);
    ScaleInto(frame, dst.data(), static_cast<int>(stride));
    if (stride != rowBytes) {
        for (int y = 1; y < m_height; y++)
            std::memmove(dst.data() + y * rowBytes, dst.data() + y * stride, rowBytes);
        dst.Resize(rowBytes * m_height);
    }
    dst.width = m_width;
    dst.height = m_height;
    return true;
}

bool FrameConverter::WrapYUV(const AVFrame* frame, const VideoColorTags& stream, VideoFrame& dst) {
    const AVPixelFormat fmt = frame->hw_frames_ctx
        ? reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data)->sw_format
        : static_cast<AVPixelFormat>(frame->format);
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt);
    constexpr uint64_t kUnsupported = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL |
        AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_HWACCEL |
        AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_BAYER | AV_PIX_FMT_FLAG_FLOAT;
    if (!desc || (desc->flags & kUnsupported) || desc->nb_components != 3)
        return false;

    // Accept exactly Y | U | V and Y | UV planes, 8 to 16 bits per sample, and Y210.
    const AVComponentDescriptor& y = desc->comp[0];
    const AVComponentDescriptor& u = desc->comp[1];
    const AVComponentDescriptor& v = desc->comp[2];
    const int bytes = (y.depth > 8) ? 2 : 1;
    if (y.depth < 8 || y.depth > 16 || u.depth != y.depth || v.depth != y.depth ||
        u.shift != y.shift || v.shift != y.shift)
        return false;
    const bool packed = fmt == AV_PIX_FMT_Y210;
    const bool separate = y.plane == 0 && y.step == bytes && y.offset == 0 &&
                          u.plane == 1 && u.offset == 0;
    const bool planar = separate && v.plane == 2 && v.offset == 0 && u.step == bytes &&
                        v.step == bytes;
    const bool interleaved = separate && v.plane == 1 && v.offset == bytes &&
                             u.step == 2 * bytes && v.step == 2 * bytes;
    if (!planar && !interleaved && !packed)
        return false;

    YUVLayout yuv;
    yuv.planes = planar ? 3 : interleaved ? 2 : 1;
    yuv.bytesPerSample = bytes;
    yuv.log2ChromaW = desc->log2_chroma_w;
    yuv.log2ChromaH = desc->log2_chroma_h;

    // Chroma siting. Untagged video is left-sited (the MPEG-2/H.264/HEVC
    // default); 'center' is halfway between the covered luma samples.
    const float midX = ((1 << yuv.log2ChromaW) - 1) * 0.5f;
    const float midY = ((1 << yuv.log2ChromaH) - 1) * 0.5f;
    yuv.chromaPosX = 0.0f;
    yuv.chromaPosY = midY;
    switch (frame->chroma_location) {
        case AVCHROMA_LOC_CENTER:     yuv.chromaPosX = midX; break;
        case AVCHROMA_LOC_TOPLEFT:    yuv.chromaPosY = 0.0f; break;
        case AVCHROMA_LOC_TOP:        yuv.chromaPosX = midX; yuv.chromaPosY = 0.0f; break;
        case AVCHROMA_LOC_BOTTOMLEFT: yuv.chromaPosY = 2.0f * midY; break;
        case AVCHROMA_LOC_BOTTOM:     yuv.chromaPosX = midX; yuv.chromaPosY = 2.0f * midY; break;
        default: break;
    }

    // Texture sample [0,1] -> code value -> Y' in [0,1], Cb/Cr in [-0.5,0.5].
    const bool fullRange = frame->color_range == AVCOL_RANGE_JPEG ||
        fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUVJ422P ||
        fmt == AV_PIX_FMT_YUVJ444P || fmt == AV_PIX_FMT_YUVJ440P ||
        fmt == AV_PIX_FMT_YUVJ411P;
    const double texToCode = (bytes == 2 ? 65535.0 : 255.0) / (1 << y.shift);
    const double unit = 1 << (y.depth - 8);
    const double maxCode = (1 << y.depth) - 1;
    const double yScale = texToCode / (fullRange ? maxCode : 219.0 * unit);
    const double yOffset = fullRange ? 0.0 : 16.0 / 219.0;
    const double cScale = texToCode / (fullRange ? maxCode : 224.0 * unit);
    const double cOffset = fullRange ? 128.0 * unit / maxCode : 128.0 / 224.0;

    // Only frames on the GPU still have something to crop.
    dst.width = frame->width - static_cast<int>(frame->crop_left + frame->crop_right);
    dst.height = frame->height - static_cast<int>(frame->crop_top + frame->crop_bottom);

    double kr, kb;
    SetColor(frame, stream, dst);
    LumaWeights(ResolveColorSpace(frame->colorspace, dst.colorMode,
                                  dst.width, dst.height), kr, kb);
    const double kg = 1.0 - kr - kb;
    const double cb[3] = { 0.0, -2.0 * kb * (1.0 - kb) / kg, 2.0 * (1.0 - kb) };
    const double cr[3] = { 2.0 * (1.0 - kr), -2.0 * kr * (1.0 - kr) / kg, 0.0 };
    for (int c = 0; c < 3; c++) {
        yuv.toRGB[c][0] = static_cast<float>(yScale);
        yuv.toRGB[c][1] = static_cast<float>(cb[c] * cScale);
        yuv.toRGB[c][2] = static_cast<float>(cr[c] * cScale);
        yuv.toRGB[c][3] = static_cast<float>(-yOffset - (cb[c] + cr[c]) * cOffset);
    }

    AVFrame* ref = av_frame_clone(frame);
    if (!ref)
        return false;
    av_frame_free(&dst.yuvFrame);
    dst.yuvFrame = ref;
    dst.yuv = yuv;
    return true;
}

void FrameConverter::ScaleInto(const AVFrame* frame, uint8_t* dst, int stride) {
    // sws_scale reads four plane entries from both arrays, even for packed
    // output, so they must have four elements (unused ones zeroed).
    uint8_t* dstData[4] = { dst, nullptr, nullptr, nullptr };
    int dstLinesize[4] = { stride, 0, 0, 0 };

    sws_scale(m_swsCtx,
              frame->data, frame->linesize,
              0, frame->height,
              dstData, dstLinesize);
}

void FrameConverter::EnsureContext(const AVFrame* frame, VideoColorMode mode) {
    const int width = frame->width;
    const int height = frame->height;
    const AVPixelFormat srcFmt = static_cast<AVPixelFormat>(frame->format);

    if (m_swsCtx && m_width == width && m_height == height &&
        m_srcFmt == srcFmt && m_colorMode == mode &&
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
    m_srcColorSpace = frame->colorspace;
    m_srcRange = frame->color_range;
    m_colorMode = mode;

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
