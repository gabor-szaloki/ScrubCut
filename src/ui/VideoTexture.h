#pragma once

#include "core/VideoFrame.h"
#include "util/Types.h"

#include <SDL3/SDL_gpu.h>

#include <vector>

// A video frame's textures as the tone-map pass samples them.
struct VideoSource {
    SDL_GPUTexture* planes[3] = {};  // [0] only for RGB and packed YUV; Y+UV or Y,U,V
    int width = 0;
    int height = 0;
    // Size of planes[0] in pixels, and where in it the picture starts. Differs from
    // the picture's only for cropped frames in the decoder's own textures.
    int textureWidth = 0;
    int textureHeight = 0;
    int left = 0;
    int top = 0;
    bool isYUV = false;
    YUVLayout yuv;  // valid when isYUV
    float peakNits = VideoFrame::kDefaultPeakNits;

    explicit operator bool() const { return planes[0] != nullptr; }
};

// GPU textures (plus persistent upload staging) for the current video frame.
// Textures are recreated when the frame size or format changes. Frames that are on
// the GPU already aren't uploaded: the textures then refer to the decoder's own.
class VideoTexture {
public:
    // True if the device can sample the plane formats YUV frames need.
    static bool SupportsYUV(SDL_GPUDevice* device);

    // Upload a frame on its own command buffer. In-order submission makes it
    // visible to passes submitted later. All passes that sample the previous frame
    // must have been submitted by then. Returns false on failure.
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
    // Make the planes refer to the texture a frame was decoded to.
    bool Import(SDL_GPUDevice* device, const VideoFrame& frame);
    // Let go of the imported frame once the GPU is done with it: the decoder would
    // reuse its texture right away. `wait`: don't leave any for later.
    void RetireImported(SDL_GPUDevice* device, bool wait = false);
    void SetSource(const VideoFrame& frame, int planes);
    bool EnsurePlane(SDL_GPUDevice* device, Plane& plane, SDL_GPUTextureFormat format,
                     int width, int height);

    Plane m_planes[3];
    AVFrame* m_imported = nullptr;  // m_planes refer to this one's texture
    struct Retired {
        AVFrame* frame;
        SDL_GPUFence* fence;
    };
    std::vector<Retired> m_retired;
    SDL_GPUTransferBuffer* m_transfer = nullptr;
    Uint32 m_transferSize = 0;
    VideoSource m_source;
};
