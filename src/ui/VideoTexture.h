#pragma once

#include "core/VideoFrame.h"
#include "util/Types.h"

#include <SDL3/SDL_gpu.h>

// A video frame's textures as the tone-map pass samples them.
struct VideoSource {
    SDL_GPUTexture* planes[3] = {};  // [0] only for RGB; Y+UV or Y,U,V for YUV
    int width = 0;
    int height = 0;
    bool isYUV = false;
    YUVLayout yuv;  // valid when isYUV
    float peakNits = VideoFrame::kDefaultPeakNits;

    explicit operator bool() const { return planes[0] != nullptr; }
};

// GPU textures (plus persistent upload staging) for the current video frame.
// Textures are recreated when the frame size or format changes.
class VideoTexture {
public:
    // True if the device can sample the plane formats YUV frames need.
    static bool SupportsYUV(SDL_GPUDevice* device);

    // Upload a frame on its own command buffer. In-order submission makes it
    // visible to passes submitted later. Returns false on failure.
    bool Upload(SDL_GPUDevice* device, const VideoFrame& frame);
    void Release(SDL_GPUDevice* device);

    // Empty until the first Upload() after creation / Release().
    const VideoSource& Source() const { return m_source; }

private:
    struct Plane {
        SDL_GPUTexture* texture = nullptr;
        SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
        int width = 0;
        int height = 0;
    };
    bool EnsurePlane(SDL_GPUDevice* device, Plane& plane, SDL_GPUTextureFormat format,
                     int width, int height);

    Plane m_planes[3];
    SDL_GPUTransferBuffer* m_transfer = nullptr;
    Uint32 m_transferSize = 0;
    VideoSource m_source;
};
