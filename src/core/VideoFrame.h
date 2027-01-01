#pragma once

#include "util/FFmpegUtils.h"
#include "util/Types.h"

#include <cstdint>
#include <memory>

// How to turn a decoded YUV frame's planes into R'G'B' on the GPU. Filled in by
// FrameConverter::WrapYUV, consumed by VideoTexture (plane formats) and the
// tone-map shader (everything else).
struct YUVLayout {
    int planes = 0;          // 3 = planar Y/U/V, 2 = Y + interleaved UV (NV12, P010),
                             // 1 = packed Y U Y V (Y210): two pixels per texel
    int bytesPerSample = 1;  // 1 = 8-bit textures, 2 = 16-bit textures
    int log2ChromaW = 0;     // chroma subsampling
    int log2ChromaH = 0;
    // Position of the first chroma sample, in luma pixels from the first luma
    // sample: 0 = co-sited, 0.5 = halfway to the next (2x subsampling).
    float chromaPosX = 0.0f;
    float chromaPosY = 0.0f;
    // R'G'B' = m * (Y, U, V, 1) on raw texture samples: matrix, range, and bit
    // depth in one step.
    float toRGB[3][4] = {};
};

// FFmpeg color tags (AVColorTransferCharacteristic / AVColorPrimaries).
struct VideoColorTags {
    int transfer = AVCOL_TRC_UNSPECIFIED;
    int primaries = AVCOL_PRI_UNSPECIFIED;
};

// A decoded video frame, ready to upload. Holds either
//  - a reference to the decoder's own YUV frame, converted to RGB on the GPU
//    (nearly all video). Its planes are in system memory, or still in the GPU
//    texture they were decoded to (yuvFrame->hw_frames_ctx is set), or
//  - 4-byte-per-pixel RGB converted on the CPU (RGBA for SDR, packed 10-bit for
//    HDR — see FrameConverter), for formats the GPU pass doesn't handle.
// Ref-counted and shared between the frame queue, the frame cache, and the
// currently displayed frame, so handing a frame around never copies pixels.
struct VideoFrame {
    VideoFrame() = default;
    ~VideoFrame() { av_frame_free(&yuvFrame); }
    VideoFrame(const VideoFrame&) = delete;
    VideoFrame& operator=(const VideoFrame&) = delete;

    int64_t pts = 0;
    int width = 0;
    int height = 0;

    // The frame's own color, or the stream's where the frame has no tag. They
    // can differ: HLG broadcasts label the stream as SDR for old TVs and each
    // frame as HLG, and recordings can switch between SDR and HDR.
    VideoColorTags colorTags;
    VideoColorMode colorMode = VideoColorMode::SDR;
    VideoColorPrimaries colorPrimaries = VideoColorPrimaries::BT2020;
    // HDR: brightest level the content is graded for, 0 if the frame doesn't say.
    // Displays that can't reach it compress highlights to fit.
    static constexpr float kDefaultPeakNits = 1000.0f;
    float peakNits = 0.0f;

    bool hardware = false;  // decoded by the GPU
    const char* fallbackReason = nullptr;  // see VideoDecoder::FallbackReason

    // YUV frames: owned reference to the decoded planes. The decoder may still
    // be reading them as a reference picture, so never write to them.
    AVFrame* yuvFrame = nullptr;
    YUVLayout yuv;
    bool IsYUV() const { return yuvFrame != nullptr; }

    // swscale's SIMD output stores whole vectors, rounding the row width up to
    // the vector width, so it can write past the end of the last row when the
    // width isn't a multiple of it. Keep slack after the pixels so that can't
    // hit the next heap chunk. 64 px covers AVX-512 with 4x unrolling; at
    // 4 bytes per pixel (RGBA / X2BGR10LE) that's 256 bytes.
    static constexpr size_t kSwsMaxOverrunPixels = 64;
    static constexpr size_t kSwsPadding = kSwsMaxOverrunPixels * 4;

    // RGB frames: grow the pixel storage without initializing it — sws_scale
    // overwrites every byte, and value-initializing tens of MB per frame is
    // measurable on the scrub path.
    void Resize(size_t bytes) {
        if (bytes > m_capacity) {
            m_pixels.reset(new uint8_t[bytes + kSwsPadding]);
            m_capacity = bytes;
        }
        m_size = bytes;
    }

    uint8_t* data() { return m_pixels.get(); }
    const uint8_t* data() const { return m_pixels.get(); }
    size_t size() const { return m_size; }

private:
    std::unique_ptr<uint8_t[]> m_pixels;
    size_t m_capacity = 0;
    size_t m_size = 0;
};
using VideoFramePtr = std::shared_ptr<VideoFrame>;
