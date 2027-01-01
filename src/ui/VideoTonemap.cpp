#include "ui/VideoTonemap.h"
#include "scrubcut_shaders.h"  // generated from src/ui/shaders/compiled/* (see EmbedShaders.cmake)
#include "util/Log.h"
#include "util/Profiler.h"

#include <SDL3/SDL.h>

#include <cstring>

// Matches cbuffer TonemapParams in tonemap.frag.hlsl (b0, space3).
struct TonemapParams {
    int32_t transfer;    // 0 = PQ, 1 = HLG, 2 = SDR
    int32_t primaries;   // VideoColorPrimaries
    int32_t tonemapper;  // Tonemapper
    float peakNits;      // content peak (passthrough only)
    int32_t outputMode;  // 0 = SDR tone-map, 1 = HDR passthrough
    float headroom;      // display headroom in SDR-white units
    float whiteNits;     // content nits shown at SDR white (passthrough only)
    int32_t input;       // 0 = RGB, 1 = planar YUV, 2 = Y + interleaved UV, 3 = packed YUYV
    float crop[4];       // picture uv -> texture uv: scale xy, offset zw
    float chroma[4];     // luma texture uv -> chroma texture uv, same order
    float chromaRange[4];  // chroma texture uv that is picture: min xy, max zw
    float toRGB[3][4];
};

// Map luma uv to chroma uv along one axis. `pos` is where the first chroma
// sample sits, in luma pixels (see YUVLayout).
static void ChromaMapping(int lumaSize, int log2Sub, float pos, float& scale, float& offset) {
    const float sub = static_cast<float>(1 << log2Sub);
    const float chromaSize = static_cast<float>(AV_CEIL_RSHIFT(lumaSize, log2Sub));
    scale = static_cast<float>(lumaSize) / (sub * chromaSize);
    offset = (0.5f - (0.5f + pos) / sub) / chromaSize;
}

// Centers of the first and last chroma texel of the picture along one axis, so
// that filtering doesn't blend in what's cropped off.
static void ChromaRange(int start, int size, int textureSize, int log2Sub, float& min, float& max) {
    const float chromaSize = static_cast<float>(AV_CEIL_RSHIFT(textureSize, log2Sub));
    min = (static_cast<float>(start >> log2Sub) + 0.5f) / chromaSize;
    max = (static_cast<float>(AV_CEIL_RSHIFT(start + size, log2Sub)) - 0.5f) / chromaSize;
}

// Create the fullscreen-triangle vertex shader and one of our fragment shaders,
// in the format the device accepts. A format's blob can be empty when it isn't
// compiled on this platform (DXBC on macOS) — skip those.
static bool CreateShaders(SDL_GPUDevice* device, tonemap_shader::Blob msl,
                          tonemap_shader::Blob dxbc, tonemap_shader::Blob spirv,
                          Uint32 samplers, SDL_GPUShader*& vs, SDL_GPUShader*& fs) {
    const SDL_GPUShaderFormat avail = SDL_GetGPUShaderFormats(device);
    SDL_GPUShaderFormat format;
    tonemap_shader::Blob vertBlob, fragBlob;
    const char* entrypoint = "main";
    if ((avail & SDL_GPU_SHADERFORMAT_MSL) && msl.size != 0) {
        format = SDL_GPU_SHADERFORMAT_MSL;
        vertBlob = tonemap_shader::kVertMsl;
        fragBlob = msl;
        entrypoint = "main0";  // SPIRV-Cross renames `main` when emitting MSL
    } else if ((avail & SDL_GPU_SHADERFORMAT_DXBC) && dxbc.size != 0) {
        format = SDL_GPU_SHADERFORMAT_DXBC;
        vertBlob = tonemap_shader::kVertDxbc;
        fragBlob = dxbc;
    } else if ((avail & SDL_GPU_SHADERFORMAT_SPIRV) && spirv.size != 0) {
        format = SDL_GPU_SHADERFORMAT_SPIRV;
        vertBlob = tonemap_shader::kVertSpirv;
        fragBlob = spirv;
    } else {
        LOG_ERROR("VideoTonemap: no embedded shader for the device's formats (0x%x)", avail);
        return false;
    }

    SDL_GPUShaderCreateInfo info = {};
    info.code = vertBlob.data;
    info.code_size = vertBlob.size;
    info.entrypoint = entrypoint;
    info.format = format;
    info.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    vs = SDL_CreateGPUShader(device, &info);

    info.code = fragBlob.data;
    info.code_size = fragBlob.size;
    info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = samplers;
    info.num_uniform_buffers = 1;
    fs = SDL_CreateGPUShader(device, &info);

    if (!vs || !fs) {
        LOG_ERROR("VideoTonemap: shader creation failed: %s", SDL_GetError());
        if (vs) SDL_ReleaseGPUShader(device, vs);
        if (fs) SDL_ReleaseGPUShader(device, fs);
        return false;
    }
    return true;
}

static SDL_GPUTexture* CreateTarget(SDL_GPUDevice* device, int width, int height,
                                    SDL_GPUTextureFormat format) {
    SDL_GPUTextureCreateInfo texInfo = {};
    texInfo.type = SDL_GPU_TEXTURETYPE_2D;
    texInfo.format = format;
    texInfo.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texInfo.width = static_cast<Uint32>(width);
    texInfo.height = static_cast<Uint32>(height);
    texInfo.layer_count_or_depth = 1;
    texInfo.num_levels = 1;
    SDL_GPUTexture* tex = SDL_CreateGPUTexture(device, &texInfo);
    if (!tex)
        LOG_ERROR("VideoTonemap: target texture creation failed: %s", SDL_GetError());
    return tex;
}

VideoTonemap::~VideoTonemap() {
    Shutdown();
}

bool VideoTonemap::Init(SDL_GPUDevice* device) {
    if (m_ready) return true;
    PROFILE_SCOPE();
    m_device = device;

    SDL_GPUShader* vs = nullptr;
    SDL_GPUShader* fs = nullptr;
    if (!CreateShaders(device, tonemap_shader::kFragMsl, tonemap_shader::kFragDxbc,
                       tonemap_shader::kFragSpirv, /*samplers=*/3, vs, fs)) {
        Shutdown();
        return false;
    }

    // Fullscreen triangle: no vertex input, no cull/depth/blend, one color
    // target. Two pipelines: RGBA8 for SDR tone-mapping, FP16 for HDR
    // passthrough (the target format is baked into the pipeline).
    SDL_GPUColorTargetDescription colorTarget = {};
    colorTarget.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

    SDL_GPUGraphicsPipelineCreateInfo pipeInfo = {};
    pipeInfo.vertex_shader = vs;
    pipeInfo.fragment_shader = fs;
    pipeInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pipeInfo.target_info.color_target_descriptions = &colorTarget;
    pipeInfo.target_info.num_color_targets = 1;
    m_pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeInfo);

    colorTarget.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    m_pipelineFP16 = SDL_CreateGPUGraphicsPipeline(device, &pipeInfo);

    SDL_ReleaseGPUShader(device, vs);
    SDL_ReleaseGPUShader(device, fs);

    if (!m_pipeline || !m_pipelineFP16) {
        LOG_ERROR("VideoTonemap: pipeline creation failed: %s", SDL_GetError());
        Shutdown();
        return false;
    }

    SDL_GPUSamplerCreateInfo samplerInfo = {};
    samplerInfo.min_filter = SDL_GPU_FILTER_LINEAR;
    samplerInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
    samplerInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    samplerInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    samplerInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    m_sampler = SDL_CreateGPUSampler(device, &samplerInfo);
    if (!m_sampler) {
        LOG_ERROR("VideoTonemap: sampler creation failed: %s", SDL_GetError());
        Shutdown();
        return false;
    }

    m_ready = true;
    return true;
}

bool VideoTonemap::EnsureTarget(int width, int height, SDL_GPUTextureFormat format) {
    if (m_outTex && m_outW == width && m_outH == height && m_outFormat == format)
        return true;
    PROFILE_SCOPE();

    if (m_outTex) {
        SDL_ReleaseGPUTexture(m_device, m_outTex);
        m_outTex = nullptr;
    }

    m_outTex = CreateTarget(m_device, width, height, format);
    if (!m_outTex)
        return false;

    m_outW = width;
    m_outH = height;
    m_outFormat = format;
    return true;
}

void VideoTonemap::RecordRenderPass(SDL_GPUCommandBuffer* cmd, const VideoSource& src,
                                    VideoColorMode mode, VideoColorPrimaries primaries,
                                    Tonemapper tonemapper, bool hdrPassthrough,
                                    float headroom, float whiteNits) {
    TonemapParams params = {};
    params.transfer = (mode == VideoColorMode::SDR) ? 2 : (mode == VideoColorMode::HDR_HLG) ? 1 : 0;
    params.primaries = static_cast<int32_t>(primaries);
    params.tonemapper = static_cast<int32_t>(tonemapper);
    params.peakNits = src.peakNits;
    params.outputMode = hdrPassthrough ? 1 : 0;
    params.headroom = headroom;
    params.whiteNits = whiteNits;
    const float texW = static_cast<float>(src.textureWidth);
    const float texH = static_cast<float>(src.textureHeight);
    params.crop[0] = static_cast<float>(src.width) / texW;
    params.crop[1] = static_cast<float>(src.height) / texH;
    params.crop[2] = static_cast<float>(src.left) / texW;
    params.crop[3] = static_cast<float>(src.top) / texH;
    if (src.isYUV) {
        params.input = (src.yuv.planes == 1) ? 3 : (src.yuv.planes == 2) ? 2 : 1;
        ChromaMapping(src.textureWidth, src.yuv.log2ChromaW, src.yuv.chromaPosX,
                      params.chroma[0], params.chroma[2]);
        ChromaMapping(src.textureHeight, src.yuv.log2ChromaH, src.yuv.chromaPosY,
                      params.chroma[1], params.chroma[3]);
        ChromaRange(src.left, src.width, src.textureWidth, src.yuv.log2ChromaW,
                    params.chromaRange[0], params.chromaRange[2]);
        ChromaRange(src.top, src.height, src.textureHeight, src.yuv.log2ChromaH,
                    params.chromaRange[1], params.chromaRange[3]);
        static_assert(sizeof(params.toRGB) == sizeof(src.yuv.toRGB));
        std::memcpy(params.toRGB, src.yuv.toRGB, sizeof(params.toRGB));
    }
    SDL_PushGPUFragmentUniformData(cmd, 0, &params, sizeof(params));

    SDL_GPUColorTargetInfo target = {};
    target.texture = m_outTex;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;  // fullscreen triangle covers everything
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.cycle = true;

    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
    SDL_BindGPUGraphicsPipeline(pass, hdrPassthrough ? m_pipelineFP16 : m_pipeline);
    // Every declared slot must be bound; unused ones repeat the first plane.
    SDL_GPUTextureSamplerBinding bindings[3] = {};
    for (int i = 0; i < 3; i++) {
        bindings[i].texture = src.planes[i] ? src.planes[i] : src.planes[0];
        bindings[i].sampler = m_sampler;
    }
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, 3);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

SDL_GPUTexture* VideoTonemap::Process(const VideoSource& src, VideoColorMode mode,
                                      VideoColorPrimaries primaries,
                                      Tonemapper tonemapper, bool hdrPassthrough,
                                      float headroom, float whiteNits) {
    PROFILE_SCOPE();
    return Render(src, mode, primaries, tonemapper, hdrPassthrough, headroom, whiteNits,
                  src.width, src.height);
}

SDL_GPUTexture* VideoTonemap::Render(const VideoSource& src, VideoColorMode mode,
                                     VideoColorPrimaries primaries, Tonemapper tonemapper,
                                     bool hdrPassthrough, float headroom, float whiteNits,
                                     int targetW, int targetH) {
    if (!m_ready || !src || src.width <= 0 || src.height <= 0)
        return nullptr;
    if (mode == VideoColorMode::SDR)
        hdrPassthrough = false;
    if (!EnsureTarget(targetW, targetH,
                      hdrPassthrough ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
                                     : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM))
        return nullptr;

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(m_device);
    if (!cmd) {
        LOG_ERROR("VideoTonemap: command buffer acquire failed: %s", SDL_GetError());
        return nullptr;
    }
    RecordRenderPass(cmd, src, mode, primaries, tonemapper, hdrPassthrough, headroom,
                     whiteNits);
    SDL_SubmitGPUCommandBuffer(cmd);

    return m_outTex;
}

bool VideoTonemap::EnsureResize(int srcH, int dstW, int dstH) {
    constexpr SDL_GPUTextureFormat kFormats[2] = {SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM};
    if (!m_resizePipeline[0] || !m_resizePipeline[1]) {
        PROFILE_SCOPE_N("VideoTonemap::CreateResizePipelines");
        SDL_GPUShader* vs = nullptr;
        SDL_GPUShader* fs = nullptr;
        if (!CreateShaders(m_device, tonemap_shader::kResizeFragMsl,
                           tonemap_shader::kResizeFragDxbc, tonemap_shader::kResizeFragSpirv,
                           /*samplers=*/1, vs, fs))
            return false;
        for (int i = 0; i < 2; i++) {
            SDL_GPUColorTargetDescription colorTarget = {};
            colorTarget.format = kFormats[i];
            SDL_GPUGraphicsPipelineCreateInfo pipeInfo = {};
            pipeInfo.vertex_shader = vs;
            pipeInfo.fragment_shader = fs;
            pipeInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pipeInfo.target_info.color_target_descriptions = &colorTarget;
            pipeInfo.target_info.num_color_targets = 1;
            if (!m_resizePipeline[i])
                m_resizePipeline[i] = SDL_CreateGPUGraphicsPipeline(m_device, &pipeInfo);
        }
        SDL_ReleaseGPUShader(m_device, vs);
        SDL_ReleaseGPUShader(m_device, fs);
        if (!m_resizePipeline[0] || !m_resizePipeline[1]) {
            LOG_ERROR("VideoTonemap: resize pipeline creation failed: %s", SDL_GetError());
            return false;
        }
    }

    if (m_resizeTex[0] && m_resizeTex[1] && m_resizeSrcH == srcH && m_resizeW == dstW &&
        m_resizeH == dstH)
        return true;
    for (int i = 0; i < 2; i++) {
        if (m_resizeTex[i]) SDL_ReleaseGPUTexture(m_device, m_resizeTex[i]);
        m_resizeTex[i] = CreateTarget(m_device, dstW, i == 0 ? srcH : dstH, kFormats[i]);
    }
    m_resizeSrcH = srcH;
    m_resizeW = dstW;
    m_resizeH = dstH;
    return m_resizeTex[0] && m_resizeTex[1];
}

SDL_GPUTexture* VideoTonemap::Resize(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* src, int srcW,
                                     int srcH, int dstW, int dstH) {
    PROFILE_SCOPE();
    if (!EnsureResize(srcH, dstW, dstH))
        return nullptr;
    for (int axis = 0; axis < 2; axis++) {
        // Matches cbuffer ResizeParams in resize.frag.hlsl (b0, space3).
        const struct { int32_t axis; float srcSize, dstSize, pad; } params = {
            axis, static_cast<float>(axis == 0 ? srcW : srcH),
            static_cast<float>(axis == 0 ? dstW : dstH), 0.0f};
        SDL_PushGPUFragmentUniformData(cmd, 0, &params, sizeof(params));

        SDL_GPUColorTargetInfo target = {};
        target.texture = m_resizeTex[axis];
        target.load_op = SDL_GPU_LOADOP_DONT_CARE;
        target.store_op = SDL_GPU_STOREOP_STORE;
        target.cycle = true;
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
        SDL_BindGPUGraphicsPipeline(pass, m_resizePipeline[axis]);
        SDL_GPUTextureSamplerBinding binding = {};
        binding.texture = (axis == 0) ? src : m_resizeTex[0];
        binding.sampler = m_sampler;
        SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
    }
    return m_resizeTex[1];
}

bool VideoTonemap::RenderToBuffer(const VideoFrame& frame, Tonemapper tonemapper,
                                  int dstW, int dstH, uint8_t* dst, size_t dstPitch) {
    PROFILE_SCOPE();
    const int readback = StartRender(frame, tonemapper, dstW, dstH);
    return readback >= 0 && FinishRender(readback, dst, dstPitch);
}

// Readback rows are padded to 256 bytes, as D3D12 needs; SDL goes through a
// temporary buffer otherwise.
static Uint32 ReadbackPitchPixels(int width) {
    return (static_cast<Uint32>(width) + 63) / 64 * 64;
}

int VideoTonemap::StartRender(const VideoFrame& frame, Tonemapper tonemapper, int dstW,
                              int dstH) {
    PROFILE_SCOPE();
    if (!m_ready || dstW <= 0 || dstH <= 0 || !m_upload.Upload(m_device, frame))
        return -1;

    // When shrinking a lot, convert at half size: bilinear sampling then
    // averages 2x2 source pixels, and Lanczos has a quarter of the work left.
    // Enough shrinking remains for it to still decide the sharpness.
    int w = frame.width;
    int h = frame.height;
    if (w >= dstW * 4 && h >= dstH * 4) {
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    SDL_GPUTexture* result = Render(m_upload.Source(), frame.colorMode, frame.colorPrimaries,
                                    tonemapper, false, 1.0f, 80.0f, w, h);
    if (!result)
        return -1;

    int id = 0;
    while (id < static_cast<int>(m_readbacks.size()) && m_readbacks[id].fence) id++;
    if (id == static_cast<int>(m_readbacks.size()))
        m_readbacks.emplace_back();
    Readback& rb = m_readbacks[id];
    const Uint32 pitchPixels = ReadbackPitchPixels(dstW);
    const Uint32 size = pitchPixels * static_cast<Uint32>(dstH) * 4;
    if (!rb.buffer || rb.size != size) {
        PROFILE_SCOPE_N("VideoTonemap::CreateDownloadBuffer");
        if (rb.buffer) SDL_ReleaseGPUTransferBuffer(m_device, rb.buffer);
        SDL_GPUTransferBufferCreateInfo tbInfo = {};
        tbInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tbInfo.size = size;
        rb.buffer = SDL_CreateGPUTransferBuffer(m_device, &tbInfo);
        rb.size = rb.buffer ? size : 0;
        if (!rb.buffer) {
            LOG_ERROR("VideoTonemap: download transfer buffer creation failed: %s", SDL_GetError());
            return -1;
        }
    }
    rb.width = dstW;
    rb.height = dstH;

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(m_device);
    if (!cmd) {
        LOG_ERROR("VideoTonemap: command buffer acquire failed: %s", SDL_GetError());
        return -1;
    }
    if (dstW != w || dstH != h) {
        result = Resize(cmd, result, w, h, dstW, dstH);
        if (!result) {
            SDL_CancelGPUCommandBuffer(cmd);
            return -1;
        }
    }

    SDL_GPUCopyPass* download = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion downloadSrc = {};
    downloadSrc.texture = result;
    downloadSrc.w = static_cast<Uint32>(dstW);
    downloadSrc.h = static_cast<Uint32>(dstH);
    downloadSrc.d = 1;
    SDL_GPUTextureTransferInfo downloadDst = {};
    downloadDst.transfer_buffer = rb.buffer;
    downloadDst.pixels_per_row = pitchPixels;
    downloadDst.rows_per_layer = static_cast<Uint32>(dstH);
    SDL_DownloadFromGPUTexture(download, &downloadSrc, &downloadDst);
    SDL_EndGPUCopyPass(download);

    rb.fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!rb.fence) {
        LOG_ERROR("VideoTonemap: submit failed: %s", SDL_GetError());
        return -1;
    }
    return id;
}

bool VideoTonemap::FinishRender(int readback, uint8_t* dst, size_t dstPitch) {
    PROFILE_SCOPE();
    Readback& rb = m_readbacks[readback];
    bool finished;
    {
        PROFILE_WAIT_SCOPE_N("WaitGpuReadback");
        finished = SDL_WaitForGPUFences(m_device, true, &rb.fence, 1);
    }
    SDL_ReleaseGPUFence(m_device, rb.fence);
    rb.fence = nullptr;
    if (!finished) {
        LOG_ERROR("VideoTonemap: waiting for the GPU failed: %s", SDL_GetError());
        return false;
    }

    // Rows come back top-first (SDL_GPU standardizes top-left texture origin).
    const uint8_t* mapped = static_cast<const uint8_t*>(
        SDL_MapGPUTransferBuffer(m_device, rb.buffer, false));
    if (!mapped) {
        LOG_ERROR("VideoTonemap: download map failed: %s", SDL_GetError());
        return false;
    }
    {
        PROFILE_SCOPE_N("VideoTonemap::CopyReadback");
        const size_t rowBytes = static_cast<size_t>(rb.width) * 4;
        const size_t srcPitch = static_cast<size_t>(ReadbackPitchPixels(rb.width)) * 4;
        for (int y = 0; y < rb.height; y++)
            std::memcpy(dst + y * dstPitch, mapped + y * srcPitch, rowBytes);
    }
    SDL_UnmapGPUTransferBuffer(m_device, rb.buffer);
    return true;
}

void VideoTonemap::Shutdown() {
    if (m_device) {
        m_upload.Release(m_device);
        for (Readback& rb : m_readbacks) {
            if (rb.fence) SDL_ReleaseGPUFence(m_device, rb.fence);  // canceled export
            if (rb.buffer) SDL_ReleaseGPUTransferBuffer(m_device, rb.buffer);
        }
        for (int i = 0; i < 2; i++) {
            if (m_resizeTex[i]) SDL_ReleaseGPUTexture(m_device, m_resizeTex[i]);
            if (m_resizePipeline[i]) SDL_ReleaseGPUGraphicsPipeline(m_device, m_resizePipeline[i]);
        }
        if (m_outTex) SDL_ReleaseGPUTexture(m_device, m_outTex);
        if (m_sampler) SDL_ReleaseGPUSampler(m_device, m_sampler);
        if (m_pipeline) SDL_ReleaseGPUGraphicsPipeline(m_device, m_pipeline);
        if (m_pipelineFP16) SDL_ReleaseGPUGraphicsPipeline(m_device, m_pipelineFP16);
    }
    for (int i = 0; i < 2; i++) {
        m_resizeTex[i] = nullptr;
        m_resizePipeline[i] = nullptr;
    }
    m_readbacks.clear();
    m_outTex = nullptr;
    m_sampler = nullptr;
    m_pipeline = nullptr;
    m_device = nullptr;
    m_pipelineFP16 = nullptr;
    m_outFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    m_outW = m_outH = 0;
    m_ready = false;
}
