#include "ui/VideoTexture.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <cstring>

// D3D12 needs 256-byte row pitch and 512-byte offsets; SDL copies misaligned
// uploads through a temporary buffer, so lay the staging data out that way.
// SDL's Metal backend (as of 3.4.10) ignores pixels_per_row and always reads
// tightly packed rows, so no row padding there.
#ifdef __APPLE__
static constexpr Uint32 kPitchAlign = 1;
#else
static constexpr Uint32 kPitchAlign = 256;
#endif
static constexpr Uint32 kOffsetAlign = 512;

// The 2D texture limit on D3D12 and Metal. SDL can't be asked for it, and Metal
// aborts the process rather than failing the texture creation.
static constexpr int kMaxTextureSize = 16384;

static Uint32 AlignUp(Uint32 v, Uint32 a) { return (v + a - 1) / a * a; }

bool VideoTexture::SupportsYUV(SDL_GPUDevice* device) {
    for (SDL_GPUTextureFormat f : {SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM,
                                   SDL_GPU_TEXTUREFORMAT_R16_UNORM,
                                   SDL_GPU_TEXTUREFORMAT_R16G16_UNORM}) {
        if (!SDL_GPUTextureSupportsFormat(device, f, SDL_GPU_TEXTURETYPE_2D,
                                          SDL_GPU_TEXTUREUSAGE_SAMPLER))
            return false;
    }
    return true;
}

bool VideoTexture::EnsurePlane(SDL_GPUDevice* device, Plane& plane, SDL_GPUTextureFormat format,
                               int width, int height) {
    if (plane.texture && plane.format == format && plane.width == width && plane.height == height)
        return true;
    PROFILE_SCOPE_N("VideoTexture::CreatePlane");
    if (plane.texture)
        SDL_ReleaseGPUTexture(device, plane.texture);  // deferred-safe
    plane = {};

    SDL_GPUTextureCreateInfo texInfo = {};
    texInfo.type = SDL_GPU_TEXTURETYPE_2D;
    texInfo.format = format;
    texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texInfo.width = static_cast<Uint32>(width);
    texInfo.height = static_cast<Uint32>(height);
    texInfo.layer_count_or_depth = 1;
    texInfo.num_levels = 1;
    plane.texture = SDL_CreateGPUTexture(device, &texInfo);
    if (!plane.texture) {
        LOG_ERROR("VideoTexture: %dx%d texture creation failed: %s", width, height, SDL_GetError());
        return false;
    }
    plane.format = format;
    plane.width = width;
    plane.height = height;
    return true;
}

bool VideoTexture::Upload(SDL_GPUDevice* device, const VideoFrame& frame) {
    PROFILE_SCOPE();
    m_source = {};
    if (frame.width <= 0 || frame.height <= 0) return false;
    if (frame.width > kMaxTextureSize || frame.height > kMaxTextureSize) {
        LOG_ERROR("VideoTexture: %dx%d frame is too large for the GPU", frame.width, frame.height);
        return false;
    }

    struct PlaneCopy {
        const uint8_t* src;
        ptrdiff_t srcPitch;
        SDL_GPUTextureFormat format;
        int width, height;
        Uint32 texelBytes;
        Uint32 pitch, offset;
    };
    PlaneCopy copies[3] = {};
    int count = 0;

    if (frame.IsYUV()) {
        const YUVLayout& yuv = frame.yuv;
        const bool wide = (yuv.bytesPerSample == 2);
        const SDL_GPUTextureFormat one = wide ? SDL_GPU_TEXTUREFORMAT_R16_UNORM
                                              : SDL_GPU_TEXTUREFORMAT_R8_UNORM;
        const SDL_GPUTextureFormat two = wide ? SDL_GPU_TEXTUREFORMAT_R16G16_UNORM
                                              : SDL_GPU_TEXTUREFORMAT_R8G8_UNORM;
        const int chromaW = AV_CEIL_RSHIFT(frame.width, yuv.log2ChromaW);
        const int chromaH = AV_CEIL_RSHIFT(frame.height, yuv.log2ChromaH);
        count = yuv.planes;
        for (int i = 0; i < count; i++) {
            PlaneCopy& c = copies[i];
            const bool interleaved = (i == 1 && yuv.planes == 2);
            c.src = frame.yuvFrame->data[i];
            c.srcPitch = frame.yuvFrame->linesize[i];
            c.format = interleaved ? two : one;
            c.width = (i == 0) ? frame.width : chromaW;
            c.height = (i == 0) ? frame.height : chromaH;
            c.texelBytes = static_cast<Uint32>(yuv.bytesPerSample * (interleaved ? 2 : 1));
        }
    } else {
        // X2BGR10LE == R10G10B10A2_UNORM, both 4 bytes/pixel.
        count = 1;
        copies[0].src = frame.data();
        copies[0].srcPitch = static_cast<ptrdiff_t>(frame.width) * 4;
        copies[0].format = (frame.colorMode != VideoColorMode::SDR)
                                ? SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM
                                : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        copies[0].width = frame.width;
        copies[0].height = frame.height;
        copies[0].texelBytes = 4;
    }

    Uint32 total = 0;
    for (int i = 0; i < count; i++) {
        PlaneCopy& c = copies[i];
        if (!c.src || !EnsurePlane(device, m_planes[i], c.format, c.width, c.height))
            return false;
        c.pitch = AlignUp(static_cast<Uint32>(c.width) * c.texelBytes, kPitchAlign);
        c.offset = AlignUp(total, kOffsetAlign);
        total = c.offset + c.pitch * static_cast<Uint32>(c.height);
    }

    if (!m_transfer || m_transferSize != total) {
        PROFILE_SCOPE_N("VideoTexture::CreateTransferBuffer");
        if (m_transfer) SDL_ReleaseGPUTransferBuffer(device, m_transfer);
        SDL_GPUTransferBufferCreateInfo tbInfo = {};
        tbInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tbInfo.size = total;
        m_transfer = SDL_CreateGPUTransferBuffer(device, &tbInfo);
        m_transferSize = m_transfer ? total : 0;
        if (!m_transfer) {
            LOG_ERROR("VideoTexture: transfer buffer creation failed: %s", SDL_GetError());
            return false;
        }
    }

    uint8_t* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, m_transfer, true));
    if (!mapped) {
        LOG_ERROR("VideoTexture: transfer buffer map failed: %s", SDL_GetError());
        return false;
    }
    {
        PROFILE_SCOPE_N("VideoTexture::CopyPlanes");
        for (int i = 0; i < count; i++) {
            const PlaneCopy& c = copies[i];
            const size_t rowBytes = static_cast<size_t>(c.width) * c.texelBytes;
            for (int y = 0; y < c.height; y++)
                std::memcpy(mapped + c.offset + static_cast<size_t>(y) * c.pitch,
                            c.src + y * c.srcPitch, rowBytes);
        }
    }
    SDL_UnmapGPUTransferBuffer(device, m_transfer);

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd) {
        LOG_ERROR("VideoTexture: command buffer acquire failed: %s", SDL_GetError());
        return false;
    }
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(cmd);
    for (int i = 0; i < count; i++) {
        const PlaneCopy& c = copies[i];
        SDL_GPUTextureTransferInfo src = {};
        src.transfer_buffer = m_transfer;
        src.offset = c.offset;
        src.pixels_per_row = c.pitch / c.texelBytes;
        src.rows_per_layer = static_cast<Uint32>(c.height);
        SDL_GPUTextureRegion dst = {};
        dst.texture = m_planes[i].texture;
        dst.w = static_cast<Uint32>(c.width);
        dst.h = static_cast<Uint32>(c.height);
        dst.d = 1;
        SDL_UploadToGPUTexture(pass, &src, &dst, true);
    }
    SDL_EndGPUCopyPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        LOG_ERROR("VideoTexture: submit failed: %s", SDL_GetError());
        return false;
    }

    for (int i = 0; i < count; i++)
        m_source.planes[i] = m_planes[i].texture;
    m_source.width = frame.width;
    m_source.height = frame.height;
    m_source.isYUV = frame.IsYUV();
    m_source.yuv = frame.yuv;
    m_source.peakNits = (frame.peakNits > 0.0f) ? frame.peakNits : VideoFrame::kDefaultPeakNits;
    return true;
}

void VideoTexture::Release(SDL_GPUDevice* device) {
    for (Plane& p : m_planes) {
        if (p.texture) SDL_ReleaseGPUTexture(device, p.texture);  // deferred-safe
        p = {};
    }
    if (m_transfer) SDL_ReleaseGPUTransferBuffer(device, m_transfer);
    m_transfer = nullptr;
    m_transferSize = 0;
    m_source = {};
}
