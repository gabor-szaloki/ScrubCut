#include "core/HWDecode.h"
#include "util/CommandLine.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <future>
#include <mutex>

#ifdef __APPLE__
#include <VideoToolbox/VideoToolbox.h>
#endif

extern "C" {
#include <libavutil/hwcontext.h>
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

AVBufferRef* CreateDevice() {
    PROFILE_SCOPE_N("HWDecode::CreateDevice");
    AVBufferRef* device = nullptr;
    int ret = av_hwdevice_ctx_create(&device, kDeviceType, nullptr, nullptr, 0);
    if (ret < 0) {
        LOG_WARN("Hardware decoding unavailable: %s", ff::ErrorString(ret).c_str());
        return nullptr;
    }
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
        default: return "Hardware decoding only supports H.264, HEVC, VP9 and AV1.";
    }
    // GPUs decode 4:2:0 in 8 or 10 bits, into surfaces of even size. (Most do
    // not take 10-bit H.264: VideoDecoder finds out and falls back.)
    if (par->format != AV_PIX_FMT_YUV420P && par->format != AV_PIX_FMT_YUVJ420P &&
        par->format != AV_PIX_FMT_YUV420P10)
        return "Hardware decoding only supports 8 and 10-bit 4:2:0 video.";
    if ((par->width | par->height) & 1)
        return "The GPU can't decode video with an odd width or height.";

    if (!HasDecoder(par->codec_id))
        return "The GPU can't decode this codec.";
#ifdef __APPLE__
    // Apple's decoder takes about the same time whatever the bitrate, and FFmpeg
    // makes it convert every 8-bit picture (to be OpenGL compatible), so seeks
    // are only faster than in software for the formats that are heavy there.
    // VP9 varies: software is slow on files without tiles and frame-parallel
    // mode, which the stream parameters don't tell.
    if (GetMode() == Mode::Auto &&
        (par->format != AV_PIX_FMT_YUV420P10 || par->codec_id == AV_CODEC_ID_H264))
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

void Shutdown() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_pending.valid())
        s_device = s_pending.get();
    av_buffer_unref(&s_device);
    s_started = false;
}

} // namespace HWDecode
