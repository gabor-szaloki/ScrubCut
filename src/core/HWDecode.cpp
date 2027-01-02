#include "core/HWDecode.h"
#include "util/CommandLine.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_properties.h>

#include <atomic>
#include <future>
#include <mutex>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif
#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#endif

extern "C" {
#ifdef __APPLE__
#include <libavcodec/videotoolbox.h>
#endif
#include <libavutil/hwcontext.h>
#ifdef _WIN32
#include <libavutil/hwcontext_d3d12va.h>
#endif
}

using HWDecode::Mode;

namespace {

#ifdef _WIN32
constexpr AVHWDeviceType kDeviceType = AV_HWDEVICE_TYPE_D3D12VA;
constexpr AVPixelFormat kPixelFormat = AV_PIX_FMT_D3D12;
#elif defined(__APPLE__)
constexpr AVHWDeviceType kDeviceType = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
constexpr AVPixelFormat kPixelFormat = AV_PIX_FMT_VIDEOTOOLBOX;
#else
constexpr AVHWDeviceType kDeviceType = AV_HWDEVICE_TYPE_NONE;
constexpr AVPixelFormat kPixelFormat = AV_PIX_FMT_NONE;
#endif

Mode s_mode = Mode::Auto;  // main thread only

std::mutex s_mutex;
bool s_started = false;
std::future<AVBufferRef*> s_pending;
AVBufferRef* s_device = nullptr;
std::atomic<void*> s_renderDevice{nullptr};  // the platform's own device object

AVBufferRef* CreateDevice() {
    PROFILE_SCOPE_N("HWDecode::CreateDevice");
    AVBufferRef* device = nullptr;
    int ret = av_hwdevice_ctx_create(&device, kDeviceType, nullptr, nullptr, 0);
    if (ret < 0) {
        LOG_WARN("Hardware decoding unavailable: %s", ff::ErrorString(ret).c_str());
        return nullptr;
    }
#ifdef _WIN32
    // Drawing a frame while the decoder still reads it as a reference picture, from
    // another queue, is only allowed with this flag. It didn't cost any speed.
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(device->data);
    static_cast<AVD3D12VADeviceContext*>(hw->hwctx)->resource_flags |=
        D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
#endif
    return device;
}

// Whether the machine has a decoder for this codec at all. Where that's cheap to
// ask; elsewhere VideoDecoder finds out and falls back.
bool HasDecoder(AVCodecID codec) {
#ifdef __APPLE__
    // Must be asked: without hardware, VideoToolbox decodes HEVC on the CPU.
    CMVideoCodecType type;
    switch (codec) {
        case AV_CODEC_ID_H264: type = kCMVideoCodecType_H264; break;
        case AV_CODEC_ID_HEVC: type = kCMVideoCodecType_HEVC; break;
        case AV_CODEC_ID_VP9:  type = kCMVideoCodecType_VP9; break;
        case AV_CODEC_ID_AV1:  type = kCMVideoCodecType_AV1; break;
        case AV_CODEC_ID_PRORES: type = kCMVideoCodecType_AppleProRes422; break;
        default: return false;
    }
    // VP9 is only reported once it's registered.
    if (__builtin_available(macOS 11.0, *))
        VTRegisterSupplementalVideoDecoderIfAvailable(type);
    return VTIsHardwareDecodeSupported(type);
#else
    (void)codec;
    return true;
#endif
}

// GPUs decode 4:2:0 in 8 or 10 bits, and some HEVC in 4:2:2 10-bit (on Windows with
// our FFmpeg patch). Apple's also do 4:2:2 and 4:4:4 in H.264 and HEVC, and ProRes.
// Where one can't, as with 10-bit H.264 on most PCs or interlaced 4:2:2 on Macs,
// VideoDecoder finds out and falls back.
bool IsFormatSupported(const AVCodecParameters* par) {
    switch (par->format) {
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P:
        case AV_PIX_FMT_YUV420P10: return true;
#ifdef __APPLE__
        case AV_PIX_FMT_YUV422P:
        case AV_PIX_FMT_YUVJ422P:
        case AV_PIX_FMT_YUV444P:
        case AV_PIX_FMT_YUVJ444P:
        case AV_PIX_FMT_YUV444P10:
            return par->codec_id == AV_CODEC_ID_H264 || par->codec_id == AV_CODEC_ID_HEVC;
        case AV_PIX_FMT_YUV422P10:
            return par->codec_id == AV_CODEC_ID_H264 || par->codec_id == AV_CODEC_ID_HEVC ||
                   par->codec_id == AV_CODEC_ID_PRORES;
        // 4444 without alpha. With it, VideoToolbox returns a packed format we can't draw.
        case AV_PIX_FMT_YUV444P12: return par->codec_id == AV_CODEC_ID_PRORES;
#else
        case AV_PIX_FMT_YUV422P10: return par->codec_id == AV_CODEC_ID_HEVC;
#endif
        default: return false;
    }
}

void StartLocked() {
    if (s_started || kDeviceType == AV_HWDEVICE_TYPE_NONE) return;
    s_started = true;
    s_pending = std::async(std::launch::async, CreateDevice);
}

} // namespace

namespace HWDecode {

AVPixelFormat PixelFormat() {
    return kPixelFormat;
}

void SetMode(Mode mode) {
    s_mode = mode;
}

Mode GetMode() {
    if (CommandLine::Get().HasFlag("-swdecode")) return Mode::Off;
    if (CommandLine::Get().HasFlag("-hwdecode")) return Mode::On;
    return s_mode;
}

bool IsModeForced() {
    return CommandLine::Get().HasFlag("-swdecode") || CommandLine::Get().HasFlag("-hwdecode");
}

const char* WhyNot(const AVCodecParameters* par) {
    if (GetMode() == Mode::Off)
        return IsModeForced() ? "Turned off by -swdecode on the command line." : "Off is selected.";
    if (!par || kDeviceType == AV_HWDEVICE_TYPE_NONE)
        return "Hardware decoding isn't available.";

    switch (par->codec_id) {
        case AV_CODEC_ID_H264:
        case AV_CODEC_ID_HEVC:
        case AV_CODEC_ID_VP9:
        case AV_CODEC_ID_AV1: break;
#ifdef __APPLE__
        case AV_CODEC_ID_PRORES: break;
        default: return "Hardware decoding only supports H.264, HEVC, VP9, AV1 and ProRes.";
#else
        default: return "Hardware decoding only supports H.264, HEVC, VP9 and AV1.";
#endif
    }
    if (!IsFormatSupported(par))
        return "Hardware decoding doesn't support this video's pixel format.";
    if ((par->width | par->height) & 1)  // surfaces are of even size
        return "The GPU can't decode video with an odd width or height.";

    if (!HasDecoder(par->codec_id))
        return "The GPU can't decode this codec.";
#ifdef __APPLE__
    // 8-bit VP9 varies: hardware is slower to seek at low bitrates, and software is
    // fast on files with tiles and frame-parallel mode, which the stream parameters
    // don't tell. FFmpeg turns both on by default.
    if (GetMode() == Mode::Auto && par->codec_id == AV_CODEC_ID_VP9 &&
        par->format != AV_PIX_FMT_YUV420P10)
        return "Auto uses software decoding for this format, as that's usually faster.";
#endif
    return nullptr;
}

void WarmUp() {
    if (GetMode() == Mode::Off) return;
    std::lock_guard<std::mutex> lock(s_mutex);
    StartLocked();
}

AVBufferRef* RefDevice() {
    PROFILE_SCOPE();
    std::lock_guard<std::mutex> lock(s_mutex);
    StartLocked();
    if (s_pending.valid())
        s_device = s_pending.get();
    return s_device ? av_buffer_ref(s_device) : nullptr;
}

void SetRenderDevice(SDL_GPUDevice* device) {
    void* native = nullptr;
#ifdef __APPLE__
    constexpr const char* kDeviceProperty = "SDL.gpu.device.metal.device";
#else
    constexpr const char* kDeviceProperty = "SDL.gpu.device.d3d12.device";
#endif
    // From our SDL patches, see vcpkg-overlays/sdl3. Not set by other drivers.
    if (device && !CommandLine::Get().HasFlag("-copyframes"))
        native = SDL_GetPointerProperty(SDL_GetGPUDeviceProperties(device), kDeviceProperty, nullptr);
    s_renderDevice.store(native, std::memory_order_relaxed);
}

bool CanDrawDirectly(AVFrame* frame) {
    void* renderDevice = s_renderDevice.load(std::memory_order_relaxed);
    if (!renderDevice || !frame->hw_frames_ctx || frame->format != kPixelFormat)
        return false;
#ifdef _WIN32
    const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (frames->sw_format != AV_PIX_FMT_NV12 && frames->sw_format != AV_PIX_FMT_P010 &&
        frames->sw_format != AV_PIX_FMT_Y210)
        return false;
    // Not the same with two GPUs, when one decodes and the other one draws. Windows
    // has only one device object per GPU, so comparing pointers is enough.
    if (static_cast<const AVD3D12VADeviceContext*>(frames->device_ctx->hwctx)->device != renderDevice)
        return false;
    const auto* d3d = reinterpret_cast<const AVD3D12VAFrame*>(frame->data[0]);
    const D3D12_RESOURCE_DESC desc = d3d->texture->GetDesc();
    // Larger for cropped pictures. The video pass leaves out the rest.
    return desc.DepthOrArraySize == 1 && desc.Width >= static_cast<UINT64>(frame->width) &&
           desc.Height >= static_cast<UINT>(frame->height);
#elif defined(__APPLE__)
    if (!WaitDecoded(frame))
        return false;
    // Any GPU can sample the surfaces, as they're shared between devices.
    auto* pixels = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
    if (!pixels || !CVPixelBufferGetIOSurface(pixels) || CVPixelBufferGetPlaneCount(pixels) != 2)
        return false;
    switch (CVPixelBufferGetPixelFormatType(pixels)) {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
        case kCVPixelFormatType_422YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_422YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange:
        case kCVPixelFormatType_422YpCbCr10BiPlanarFullRange:
        case kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_444YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange:
        case kCVPixelFormatType_444YpCbCr10BiPlanarFullRange:
        case kCVPixelFormatType_444YpCbCr16BiPlanarVideoRange: break;
        default: return false;
    }
    // The picture must start at the surface's first pixel.
    size_t left = 0, top = 0;
    CVPixelBufferGetExtendedPixels(pixels, &left, nullptr, &top, nullptr);
    return !(left | top) && CVPixelBufferGetWidth(pixels) == static_cast<size_t>(frame->width) &&
           CVPixelBufferGetHeight(pixels) == static_cast<size_t>(frame->height);
#else
    return false;
#endif
}

bool WaitDecoded(AVFrame* frame) {
    PROFILE_WAIT_SCOPE_N("HWDecode::WaitDecoded");
#ifdef _WIN32
    const AVD3D12VASyncContext& sync = reinterpret_cast<const AVD3D12VAFrame*>(frame->data[0])->sync_ctx;
    // Without an event, this returns once the fence is there.
    if (sync.fence->GetCompletedValue() < sync.fence_value &&
        FAILED(sync.fence->SetEventOnCompletion(sync.fence_value, nullptr)))
        return false;
    return sync.fence->GetCompletedValue() != UINT64_MAX;  // device lost
#elif defined(__APPLE__)
    // From our FFmpeg patch, see vcpkg-overlays/ffmpeg.
    return av_videotoolbox_wait_frame(frame) >= 0;
#else
    (void)frame;
    return true;
#endif
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_pending.valid())
        s_device = s_pending.get();
    av_buffer_unref(&s_device);
    s_started = false;
}

} // namespace HWDecode
