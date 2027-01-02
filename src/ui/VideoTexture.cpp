#include "ui/VideoTexture.h"
#include "core/HWDecode.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <SDL3/SDL_properties.h>

#include <cstring>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
extern "C" {
#include <libavutil/hwcontext_d3d12va.h>
}
#endif
#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#endif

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
                                   SDL_GPU_TEXTUREFORMAT_R16G16_UNORM,
                                   SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UNORM}) {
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

bool VideoTexture::Import(SDL_GPUDevice* device, const VideoFrame& frame) {
#if defined(_WIN32) || defined(__APPLE__)
    PROFILE_SCOPE();
    // The property names come from our SDL patches, see vcpkg-overlays/sdl3.
#ifdef _WIN32
    constexpr const char* kTextureProperty = "SDL.gpu.texture.create.d3d12.texture";
    constexpr const char* kPlaneProperty = "SDL.gpu.texture.create.d3d12.plane";
    ID3D12Resource* native = reinterpret_cast<AVD3D12VAFrame*>(frame.yuvFrame->data[0])->texture;
#else
    constexpr const char* kTextureProperty = "SDL.gpu.texture.create.metal.iosurface";
    constexpr const char* kPlaneProperty = "SDL.gpu.texture.create.metal.plane";
    IOSurfaceRef native =
        CVPixelBufferGetIOSurface(reinterpret_cast<CVPixelBufferRef>(frame.yuvFrame->data[3]));
#endif
#ifdef _WIN32
    const D3D12_RESOURCE_DESC desc = native->GetDesc();  // can be larger than the picture
    const int texW = static_cast<int>(desc.Width);
    const int texH = static_cast<int>(desc.Height);
#else
    const int texW = frame.yuvFrame->width;
    const int texH = frame.yuvFrame->height;
#endif
    const bool wide = (frame.yuv.bytesPerSample == 2);
    const int count = frame.yuv.planes;  // 2, or 1 for packed
    SDL_GPUTexture* textures[2] = {};
    for (int i = 0; i < count; i++) {
        SDL_GPUTextureCreateInfo texInfo = {};
        texInfo.type = SDL_GPU_TEXTURETYPE_2D;
        texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        texInfo.layer_count_or_depth = 1;
        texInfo.num_levels = 1;
        if (count == 1) {
            texInfo.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UNORM;
            texInfo.width = static_cast<Uint32>(AV_CEIL_RSHIFT(texW, 1));
            texInfo.height = static_cast<Uint32>(texH);
        } else if (i == 0) {
            texInfo.format = wide ? SDL_GPU_TEXTUREFORMAT_R16_UNORM : SDL_GPU_TEXTUREFORMAT_R8_UNORM;
            texInfo.width = static_cast<Uint32>(texW);
            texInfo.height = static_cast<Uint32>(texH);
        } else {
            texInfo.format = wide ? SDL_GPU_TEXTUREFORMAT_R16G16_UNORM
                                  : SDL_GPU_TEXTUREFORMAT_R8G8_UNORM;
            texInfo.width = static_cast<Uint32>(AV_CEIL_RSHIFT(texW, frame.yuv.log2ChromaW));
            texInfo.height = static_cast<Uint32>(AV_CEIL_RSHIFT(texH, frame.yuv.log2ChromaH));
        }
        texInfo.props = SDL_CreateProperties();
        SDL_SetPointerProperty(texInfo.props, kTextureProperty, native);
        SDL_SetNumberProperty(texInfo.props, kPlaneProperty, i);
        textures[i] = SDL_CreateGPUTexture(device, &texInfo);
        SDL_DestroyProperties(texInfo.props);
    }
    AVFrame* ref = (textures[0] && (textures[1] || count == 1)) ? av_frame_clone(frame.yuvFrame) : nullptr;
    if (!ref) {
        LOG_WARN("VideoTexture: can't use the decoder's texture: %s", SDL_GetError());
        for (SDL_GPUTexture* t : textures)
            if (t) SDL_ReleaseGPUTexture(device, t);
        return false;
    }
    for (Plane& p : m_planes) {
        if (p.texture) SDL_ReleaseGPUTexture(device, p.texture);
        p = {};
    }
    // No format or size, so EnsurePlane never takes these for its own.
    m_planes[0].texture = textures[0];
    m_planes[1].texture = textures[1];
    m_imported = ref;
    SetSource(frame, count);
    m_source.textureWidth = texW;
    m_source.textureHeight = texH;
    m_source.left = static_cast<int>(frame.yuvFrame->crop_left);
    m_source.top = static_cast<int>(frame.yuvFrame->crop_top);
    return true;
#else
    (void)device;
    (void)frame;
    return false;
#endif
}

void VideoTexture::RetireImported(SDL_GPUDevice* device, bool wait) {
    if (m_imported) {
        // Command buffers run in order, so the fence of an empty one follows
        // everything that samples the frame.
        SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
        SDL_GPUFence* fence = cmd ? SDL_SubmitGPUCommandBufferAndAcquireFence(cmd) : nullptr;
        if (!fence) SDL_WaitForGPUIdle(device);
        m_retired.push_back({m_imported, fence});
        m_imported = nullptr;
        for (Plane& p : m_planes) {
            if (p.texture) SDL_ReleaseGPUTexture(device, p.texture);  // deferred-safe
            p = {};
        }
    }
    size_t kept = 0;
    for (Retired& r : m_retired) {
        if (r.fence && wait) SDL_WaitForGPUFences(device, true, &r.fence, 1);
        if (r.fence && !wait && !SDL_QueryGPUFence(device, r.fence)) {
            m_retired[kept++] = r;
            continue;
        }
        if (r.fence) SDL_ReleaseGPUFence(device, r.fence);
        av_frame_free(&r.frame);
    }
    m_retired.resize(kept);
}

void VideoTexture::SetSource(const VideoFrame& frame, int planes) {
    for (int i = 0; i < planes; i++)
        m_source.planes[i] = m_planes[i].texture;
    m_source.width = m_source.textureWidth = frame.width;
    m_source.height = m_source.textureHeight = frame.height;
    m_source.isYUV = frame.IsYUV();
    m_source.yuv = frame.yuv;
    m_source.peakNits = (frame.peakNits > 0.0f) ? frame.peakNits : VideoFrame::kDefaultPeakNits;
}

bool VideoTexture::Upload(SDL_GPUDevice* device, const VideoFrame& frame) {
    PROFILE_SCOPE();
    m_source = {};
    RetireImported(device);
    if (frame.width <= 0 || frame.height <= 0) return false;
    if (frame.width > kMaxTextureSize || frame.height > kMaxTextureSize) {
        LOG_ERROR("VideoTexture: %dx%d frame is too large for the GPU", frame.width, frame.height);
        return false;
    }

    const AVFrame* planes = frame.yuvFrame;
    AVFrame* downloaded = nullptr;
    if (planes && planes->hw_frames_ctx) {
        if (Import(device, frame))
            return true;
        // Shouldn't happen. Copy this one here, and have the player copy the next.
        HWDecode::SetRenderDevice(nullptr);
        downloaded = av_frame_alloc();
        if (!downloaded || av_hwframe_transfer_data(downloaded, planes, 0) < 0) {
            av_frame_free(&downloaded);
            return false;
        }
        downloaded->crop_left = planes->crop_left;
        downloaded->crop_top = planes->crop_top;
        av_frame_apply_cropping(downloaded, AV_FRAME_CROP_UNALIGNED);
        planes = downloaded;
    }
    struct FreeOnReturn {
        AVFrame*& frame;
        ~FreeOnReturn() { av_frame_free(&frame); }
    } freeOnReturn{downloaded};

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
            c.src = planes->data[i];
            c.srcPitch = planes->linesize[i];
            c.format = interleaved ? two : one;
            c.width = (i == 0) ? frame.width : chromaW;
            c.height = (i == 0) ? frame.height : chromaH;
            c.texelBytes = static_cast<Uint32>(yuv.bytesPerSample * (interleaved ? 2 : 1));
        }
        if (count == 1) {
            copies[0].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UNORM;
            copies[0].width = chromaW;
            copies[0].texelBytes = 8;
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

    SetSource(frame, count);
    return true;
}

void VideoTexture::Release(SDL_GPUDevice* device) {
    RetireImported(device, /*wait=*/true);
    for (Plane& p : m_planes) {
        if (p.texture) SDL_ReleaseGPUTexture(device, p.texture);  // deferred-safe
        p = {};
    }
    if (m_transfer) SDL_ReleaseGPUTransferBuffer(device, m_transfer);
    m_transfer = nullptr;
    m_transferSize = 0;
    m_source = {};
}
