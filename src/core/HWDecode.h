#pragma once

#include "util/FFmpegUtils.h"

// Hardware video decoding: the platform's decode API, the GPU device all
// decoders share, and which files use it. VideoDecoder does the decoding.
// D3D12VA on Windows; other platforms always decode in software for now.
namespace HWDecode {

// Frame format of the platform's decode API, AV_PIX_FMT_NONE if there is none.
AVPixelFormat PixelFormat();

// Whether to decode this stream in hardware. `bitRate` is in bits per second,
// 0 if unknown. -hwdecode / -swdecode force it either way.
bool ShouldUse(const AVCodecParameters* par, int64_t bitRate);

// Start creating the device in the background, as it can take over 100 ms.
void WarmUp();

// New reference to the device, or nullptr if it can't be created. Waits for a
// WarmUp in progress, and creates the device if there wasn't one.
AVBufferRef* RefDevice();

// Release the device. Must precede Profiler::Shutdown().
void Shutdown();

} // namespace HWDecode
