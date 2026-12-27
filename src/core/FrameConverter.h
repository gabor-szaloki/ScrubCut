#pragma once

#include "core/VideoFrame.h"
#include "util/FFmpegUtils.h"
#include "util/Types.h"
#include <cstdint>

// Prepares decoded frames for display. Most YUV frames are only wrapped
// (WrapYUV) and get converted by the GPU; the swscale path (ConvertInto)
// covers the remaining formats.
class FrameConverter {
public:
    FrameConverter() = default;
    ~FrameConverter();

    FrameConverter(const FrameConverter&) = delete;
    FrameConverter& operator=(const FrameConverter&) = delete;

    // Convert an AVFrame to 4-byte-per-pixel RGB in a caller-owned VideoFrame
    // (resized, width/height filled in; pts is the caller's business).
    //
    // `stream` supplies the color tags the frame itself doesn't have; the result
    // is stored in `dst` and decides the output format.
    //
    // For SDR the output is 8-bit RGBA in sRGB, ready to display as-is.
    // For HDR (PQ/HLG transfer) the output is 10-bit-per-channel packed
    // wide-gamut R'G'B' (AV_PIX_FMT_X2BGR10LE — still 4 bytes/pixel, so the frame
    // cache and texture upload stay the same size); the transfer function and the
    // source primaries (BT.2020 or P3) are left intact for the GPU tone-mapper to
    // decode at draw time.
    bool ConvertInto(const AVFrame* frame, const VideoColorTags& stream, VideoFrame& dst);

    // Reference `frame`'s planes from `dst` without converting, and work out how
    // the GPU should convert them. Returns false (leaving `dst` alone) for
    // formats the GPU pass doesn't handle: RGB, gray, alpha, packed YUV,
    // big-endian — use ConvertInto for those.
    static bool WrapYUV(const AVFrame* frame, const VideoColorTags& stream, VideoFrame& dst);

    // Map an FFmpeg transfer characteristic to a VideoColorMode. Shared so the
    // Player can report a file's color mode before the first frame is converted.
    static VideoColorMode ColorModeForTransfer(int colorTrc);

    // Map FFmpeg color primaries to the gamut the tone-map shader converts from.
    // Unspecified/unrecognized defaults to BT.2020 (the HDR norm), so HDR files
    // that omit the tag keep working exactly as before.
    static VideoColorPrimaries PrimariesForTag(int colorPrimaries);

    // The YUV matrix to decode a stream with: its own tag, or when untagged a
    // guess — BT.2020 for HDR, else BT.709 for HD sizes and BT.601 for SD.
    static AVColorSpace ResolveColorSpace(AVColorSpace tagged, VideoColorMode mode,
                                          int width, int height);

private:
    static void SetColor(const AVFrame* frame, const VideoColorTags& stream, VideoFrame& dst);
    void EnsureContext(const AVFrame* frame, VideoColorMode mode);
    int OutputSize() const;                       // bytes for the current context
    void ScaleInto(const AVFrame* frame, uint8_t* dst); // shared sws_scale core

    SwsContext* m_swsCtx = nullptr;
    int m_width = 0;
    int m_height = 0;
    AVPixelFormat m_srcFmt = AV_PIX_FMT_NONE;
    AVPixelFormat m_dstFmt = AV_PIX_FMT_RGBA;
    // Color tags of the cached context.
    int m_srcColorSpace = -1;  // AVColorSpace
    int m_srcRange = -1;       // AVColorRange
    VideoColorMode m_colorMode = VideoColorMode::SDR;
};
