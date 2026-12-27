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
    float exposure;
    int32_t outputMode;  // 0 = SDR tone-map, 1 = HDR passthrough
    float headroom;      // display headroom in SDR-white units
    float sdrWhite;      // OS SDR white in scRGB units (passthrough only)
    int32_t input;       // 0 = RGB, 1 = planar YUV, 2 = Y + interleaved UV
    float chroma[4];     // luma uv -> chroma uv: scale xy, offset zw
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

VideoTonemap::~VideoTonemap() {
    Shutdown();
}

bool VideoTonemap::Init(SDL_GPUDevice* device) {
    if (m_ready) return true;
    PROFILE_SCOPE();
    m_device = device;

    // Pick the shader format the device accepts. A format's blob can be empty
    // when it isn't compiled on this platform (DXBC on macOS) — skip those.
    const SDL_GPUShaderFormat avail = SDL_GetGPUShaderFormats(device);
    SDL_GPUShaderFormat format;
    tonemap_shader::Blob vertBlob, fragBlob;
    const char* entrypoint;
    if ((avail & SDL_GPU_SHADERFORMAT_MSL) && tonemap_shader::kFragMsl.size != 0) {
        format = SDL_GPU_SHADERFORMAT_MSL;
        vertBlob = tonemap_shader::kVertMsl;
        fragBlob = tonemap_shader::kFragMsl;
        entrypoint = "main0";  // SPIRV-Cross renames `main` when emitting MSL
    } else if ((avail & SDL_GPU_SHADERFORMAT_DXBC) && tonemap_shader::kFragDxbc.size != 0) {
        format = SDL_GPU_SHADERFORMAT_DXBC;
        vertBlob = tonemap_shader::kVertDxbc;
        fragBlob = tonemap_shader::kFragDxbc;
        entrypoint = "main";
    } else if ((avail & SDL_GPU_SHADERFORMAT_SPIRV) && tonemap_shader::kFragSpirv.size != 0) {
        format = SDL_GPU_SHADERFORMAT_SPIRV;
        vertBlob = tonemap_shader::kVertSpirv;
        fragBlob = tonemap_shader::kFragSpirv;
        entrypoint = "main";
    } else {
        LOG_ERROR("VideoTonemap: no embedded shader for the device's formats (0x%x)", avail);
        return false;
    }

    SDL_GPUShaderCreateInfo vsInfo = {};
    vsInfo.code = vertBlob.data;
    vsInfo.code_size = vertBlob.size;
    vsInfo.entrypoint = entrypoint;
    vsInfo.format = format;
    vsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    SDL_GPUShader* vs = SDL_CreateGPUShader(device, &vsInfo);

    SDL_GPUShaderCreateInfo fsInfo = {};
    fsInfo.code = fragBlob.data;
    fsInfo.code_size = fragBlob.size;
    fsInfo.entrypoint = entrypoint;
    fsInfo.format = format;
    fsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fsInfo.num_samplers = 3;
    fsInfo.num_uniform_buffers = 1;
    SDL_GPUShader* fs = SDL_CreateGPUShader(device, &fsInfo);

    if (!vs || !fs) {
        LOG_ERROR("VideoTonemap: shader creation failed: %s", SDL_GetError());
        if (vs) SDL_ReleaseGPUShader(device, vs);
        if (fs) SDL_ReleaseGPUShader(device, fs);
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

    SDL_GPUTextureCreateInfo texInfo = {};
    texInfo.type = SDL_GPU_TEXTURETYPE_2D;
    texInfo.format = format;
    texInfo.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texInfo.width = static_cast<Uint32>(width);
    texInfo.height = static_cast<Uint32>(height);
    texInfo.layer_count_or_depth = 1;
    texInfo.num_levels = 1;
    m_outTex = SDL_CreateGPUTexture(m_device, &texInfo);
    if (!m_outTex) {
        LOG_ERROR("VideoTonemap: target texture creation failed: %s", SDL_GetError());
        return false;
    }

    m_outW = width;
    m_outH = height;
    m_outFormat = format;
    return true;
}

void VideoTonemap::RecordRenderPass(SDL_GPUCommandBuffer* cmd, const VideoSource& src,
                                    VideoColorMode mode, VideoColorPrimaries primaries,
                                    Tonemapper tonemapper, bool hdrPassthrough,
                                    float headroom, float sdrWhite) {
    TonemapParams params = {};
    params.transfer = (mode == VideoColorMode::SDR) ? 2 : (mode == VideoColorMode::HDR_HLG) ? 1 : 0;
    params.primaries = static_cast<int32_t>(primaries);
    params.tonemapper = static_cast<int32_t>(tonemapper);
    params.exposure = 1.0f;
    params.outputMode = hdrPassthrough ? 1 : 0;
    params.headroom = headroom;
    params.sdrWhite = sdrWhite;
    if (src.isYUV) {
        params.input = (src.yuv.planes == 2) ? 2 : 1;
        ChromaMapping(src.width, src.yuv.log2ChromaW, src.yuv.chromaPosX,
                      params.chroma[0], params.chroma[2]);
        ChromaMapping(src.height, src.yuv.log2ChromaH, src.yuv.chromaPosY,
                      params.chroma[1], params.chroma[3]);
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
                                      float headroom, float sdrWhite) {
    PROFILE_SCOPE();
    if (!m_ready || !src || src.width <= 0 || src.height <= 0)
        return nullptr;
    if (mode == VideoColorMode::SDR)
        hdrPassthrough = false;
    if (!EnsureTarget(src.width, src.height,
                      hdrPassthrough ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
                                     : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM))
        return nullptr;

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(m_device);
    if (!cmd) {
        LOG_ERROR("VideoTonemap: command buffer acquire failed: %s", SDL_GetError());
        return nullptr;
    }
    RecordRenderPass(cmd, src, mode, primaries, tonemapper, hdrPassthrough, headroom,
                     sdrWhite);
    SDL_SubmitGPUCommandBuffer(cmd);

    return m_outTex;
}

bool VideoTonemap::RenderToBuffer(const VideoFrame& frame, VideoColorMode mode,
                                  VideoColorPrimaries primaries, Tonemapper tonemapper,
                                  uint8_t* dst, size_t dstPitch) {
    PROFILE_SCOPE();
    if (!m_ready || !dst || !m_upload.Upload(m_device, frame, mode))
        return false;
    SDL_GPUTexture* result = Process(m_upload.Source(), mode, primaries, tonemapper);
    if (!result)
        return false;

    const int width = frame.width;
    const int height = frame.height;
    // 256-byte rows, as D3D12 needs; SDL goes through a temporary buffer otherwise.
    const Uint32 pitchPixels = (static_cast<Uint32>(width) + 63) / 64 * 64;
    if (m_downloadTB && (m_downloadW != width || m_downloadH != height)) {
        SDL_ReleaseGPUTransferBuffer(m_device, m_downloadTB);
        m_downloadTB = nullptr;
    }
    if (!m_downloadTB) {
        PROFILE_SCOPE_N("VideoTonemap::CreateDownloadBuffer");
        SDL_GPUTransferBufferCreateInfo tbInfo = {};
        tbInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tbInfo.size = pitchPixels * static_cast<Uint32>(height) * 4;
        m_downloadTB = SDL_CreateGPUTransferBuffer(m_device, &tbInfo);
        if (!m_downloadTB) {
            LOG_ERROR("VideoTonemap: download transfer buffer creation failed: %s", SDL_GetError());
            return false;
        }
        m_downloadW = width;
        m_downloadH = height;
    }

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(m_device);
    if (!cmd) {
        LOG_ERROR("VideoTonemap: command buffer acquire failed: %s", SDL_GetError());
        return false;
    }

    SDL_GPUCopyPass* download = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion downloadSrc = {};
    downloadSrc.texture = result;
    downloadSrc.w = static_cast<Uint32>(width);
    downloadSrc.h = static_cast<Uint32>(height);
    downloadSrc.d = 1;
    SDL_GPUTextureTransferInfo downloadDst = {};
    downloadDst.transfer_buffer = m_downloadTB;
    downloadDst.pixels_per_row = pitchPixels;
    downloadDst.rows_per_layer = static_cast<Uint32>(height);
    SDL_DownloadFromGPUTexture(download, &downloadSrc, &downloadDst);
    SDL_EndGPUCopyPass(download);

    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) {
        LOG_ERROR("VideoTonemap: submit failed: %s", SDL_GetError());
        return false;
    }
    {
        PROFILE_WAIT_SCOPE_N("WaitGpuReadback");
        SDL_WaitForGPUFences(m_device, true, &fence, 1);
    }
    SDL_ReleaseGPUFence(m_device, fence);

    // Rows come back top-first (SDL_GPU standardizes top-left texture origin).
    const uint8_t* mapped = static_cast<const uint8_t*>(
        SDL_MapGPUTransferBuffer(m_device, m_downloadTB, false));
    if (!mapped) {
        LOG_ERROR("VideoTonemap: download map failed: %s", SDL_GetError());
        return false;
    }
    {
        PROFILE_SCOPE_N("VideoTonemap::CopyReadback");
        const size_t rowBytes = static_cast<size_t>(width) * 4;
        for (int y = 0; y < height; y++)
            std::memcpy(dst + y * dstPitch, mapped + y * static_cast<size_t>(pitchPixels) * 4, rowBytes);
    }
    SDL_UnmapGPUTransferBuffer(m_device, m_downloadTB);
    return true;
}

void VideoTonemap::Shutdown() {
    if (m_device) {
        m_upload.Release(m_device);
        if (m_downloadTB) SDL_ReleaseGPUTransferBuffer(m_device, m_downloadTB);
        if (m_outTex) SDL_ReleaseGPUTexture(m_device, m_outTex);
        if (m_sampler) SDL_ReleaseGPUSampler(m_device, m_sampler);
        if (m_pipeline) SDL_ReleaseGPUGraphicsPipeline(m_device, m_pipeline);
        if (m_pipelineFP16) SDL_ReleaseGPUGraphicsPipeline(m_device, m_pipelineFP16);
    }
    m_downloadTB = nullptr;
    m_outTex = nullptr;
    m_sampler = nullptr;
    m_pipeline = nullptr;
    m_device = nullptr;
    m_pipelineFP16 = nullptr;
    m_outFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    m_outW = m_outH = 0;
    m_downloadW = m_downloadH = 0;
    m_ready = false;
}
