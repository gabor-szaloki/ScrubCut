#pragma once

#include "ui/VideoTexture.h"
#include "util/Types.h"

#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <vector>

// GPU video conversion pass: YUV -> RGB, and tone-mapping for HDR.
//
// Most frames reach us as the decoder's YUV planes (see VideoTexture); the
// fragment shader applies the stream's matrix and range. SDR is then done. HDR
// still carries its PQ/HLG transfer function: the shader decodes it, converts
// BT.2020 -> 709, tone-maps to SDR with the selected operator, and sRGB-encodes
// the result into an 8-bit texture that the rest of the UI composites like an
// ordinary SDR frame. HDR can also arrive as packed 10-bit R'G'B' (CPU
// conversion).
class VideoTonemap {
public:
    ~VideoTonemap();

    // Create the pipeline from the embedded shader blobs (picking the format
    // the device accepts). Returns false (and leaves the tone-mapper inert) on
    // failure.
    bool Init(SDL_GPUDevice* device);
    void Shutdown();

    bool IsReady() const { return m_ready; }

    // Convert `src` (color `mode`) into an internally-owned texture, returning
    // that texture. SDR sources give plain RGBA8 and ignore the parameters
    // after `mode`. For HDR sources, with
    // `hdrPassthrough` false: SDR tone-mapping with the selected operator into
    // an RGBA8 texture (extended-sRGB values clamped to [0,1]). With it true
    // (HDR output active): linear light with a soft rolloff at `headroom`
    // (display peak in SDR-white units), extended-sRGB encoded unclamped into
    // an FP16 texture; the operator is ignored, and dividing by `sdrWhite`
    // (OS SDR white in scRGB units) pre-cancels the composite pass's
    // paper-white scaling so content nits stay display-absolute.
    // Returns nullptr if not ready or on error. The returned handle stays valid
    // until the next Process() with a different size or output format,
    // Shutdown(), or destruction; the render is submitted on its own command
    // buffer, so in-order submission makes the result visible to the frame's
    // later UI submission.
    SDL_GPUTexture* Process(const VideoSource& src, VideoColorMode mode,
                            VideoColorPrimaries primaries, Tonemapper tonemapper,
                            bool hdrPassthrough = false, float headroom = 1.0f,
                            float sdrWhite = 1.0f);

    // Convert a frame into 8-bit RGBA on the CPU side (`dst`, `dstPitch` bytes
    // per row, top row first) — the export path — resized to `dstW` x `dstH`
    // (Lanczos) if that isn't the frame's own size. Same upload and shader as the
    // display (HDR is tone-mapped for SDR output), so exports match it. Returns
    // false if not ready or on error. Blocks until the GPU finishes.
    bool RenderToBuffer(const VideoFrame& frame, Tonemapper tonemapper,
                        int dstW, int dstH, uint8_t* dst, size_t dstPitch);

    // The two halves of RenderToBuffer, to keep several frames in flight:
    // StartRender submits the GPU work and returns a readback id (-1 on error),
    // FinishRender waits for it and copies the pixels out. `frame` isn't needed
    // after StartRender.
    int StartRender(const VideoFrame& frame, Tonemapper tonemapper, int dstW, int dstH);
    bool FinishRender(int readback, uint8_t* dst, size_t dstPitch);

private:
    // Resize `src` into m_resizeTex[1]. Creates what it needs on first use.
    SDL_GPUTexture* Resize(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* src, int srcW, int srcH,
                           int dstW, int dstH);
    bool EnsureResize(int srcH, int dstW, int dstH);

    SDL_GPUTexture* Render(const VideoSource& src, VideoColorMode mode,
                           VideoColorPrimaries primaries, Tonemapper tonemapper,
                           bool hdrPassthrough, float headroom, float sdrWhite,
                           int targetW, int targetH);
    bool EnsureTarget(int width, int height, SDL_GPUTextureFormat format);
    // Record the fullscreen pass rendering `src` into m_outTex.
    void RecordRenderPass(SDL_GPUCommandBuffer* cmd, const VideoSource& src,
                          VideoColorMode mode, VideoColorPrimaries primaries,
                          Tonemapper tonemapper, bool hdrPassthrough, float headroom,
                          float sdrWhite);

    bool m_ready = false;
    SDL_GPUDevice* m_device = nullptr;
    // Pipelines bake their color-target format, so SDR (RGBA8) and HDR
    // passthrough (FP16) output each need their own.
    SDL_GPUGraphicsPipeline* m_pipeline = nullptr;      // RGBA8 target
    SDL_GPUGraphicsPipeline* m_pipelineFP16 = nullptr;  // FP16 target
    SDL_GPUSampler* m_sampler = nullptr;
    SDL_GPUTexture* m_outTex = nullptr;
    SDL_GPUTextureFormat m_outFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    int m_outW = 0;
    int m_outH = 0;
    // Resize for RenderToBuffer: horizontal pass into an FP16 texture (keeps
    // Lanczos overshoot), then vertical into RGBA8.
    SDL_GPUGraphicsPipeline* m_resizePipeline[2] = {};
    SDL_GPUTexture* m_resizeTex[2] = {};
    int m_resizeSrcH = 0;
    int m_resizeW = 0;
    int m_resizeH = 0;
    VideoTexture m_upload;  // source textures for RenderToBuffer

    struct Readback {
        SDL_GPUTransferBuffer* buffer = nullptr;
        Uint32 size = 0;
        SDL_GPUFence* fence = nullptr;  // set while in flight
        int width = 0;
        int height = 0;
    };
    std::vector<Readback> m_readbacks;  // reused
};
