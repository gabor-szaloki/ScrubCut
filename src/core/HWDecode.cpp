#include "core/HWDecode.h"
#include "util/CommandLine.h"
#include "util/Log.h"
#include "util/Profiler.h"

#include <future>
#include <mutex>

extern "C" {
#include <libavutil/hwcontext.h>
}

namespace {

#ifdef _WIN32
constexpr AVHWDeviceType kDeviceType = AV_HWDEVICE_TYPE_D3D12VA;
constexpr AVPixelFormat kPixelFormat = AV_PIX_FMT_D3D12;
#else
constexpr AVHWDeviceType kDeviceType = AV_HWDEVICE_TYPE_NONE;
constexpr AVPixelFormat kPixelFormat = AV_PIX_FMT_NONE;
#endif

// H.264 is cheap to decode in software, and seeks there beat hardware (which is
// slow to react after a pause) unless the frames or the bitrate are large.
constexpr int64_t kH264MinPixels = 2560 * 1440 + 1;
constexpr int64_t kH264MinBitRate = 60'000'000;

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

bool ShouldUse(const AVCodecParameters* par, int64_t bitRate) {
    if (!par || kDeviceType == AV_HWDEVICE_TYPE_NONE || CommandLine::Get().HasFlag("-swdecode"))
        return false;

    switch (par->codec_id) {
        case AV_CODEC_ID_H264:
        case AV_CODEC_ID_HEVC:
        case AV_CODEC_ID_VP9:
        case AV_CODEC_ID_AV1: break;
        default: return false;
    }
    // GPUs decode 4:2:0 in 8 or 10 bits, into surfaces of even size. (Most do
    // not take 10-bit H.264: VideoDecoder finds out and falls back.)
    if (par->format != AV_PIX_FMT_YUV420P && par->format != AV_PIX_FMT_YUVJ420P &&
        par->format != AV_PIX_FMT_YUV420P10)
        return false;
    if ((par->width | par->height) & 1)
        return false;

    if (CommandLine::Get().HasFlag("-hwdecode") || par->codec_id != AV_CODEC_ID_H264)
        return true;
    return static_cast<int64_t>(par->width) * par->height >= kH264MinPixels ||
           bitRate >= kH264MinBitRate;
}

void WarmUp() {
    if (CommandLine::Get().HasFlag("-swdecode")) return;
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
