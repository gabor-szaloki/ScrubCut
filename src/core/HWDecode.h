#pragma once

#include "util/FFmpegUtils.h"

// Hardware video decoding: the platform's decode API, the GPU device all
// decoders share, and which files use it. VideoDecoder does the decoding.
// D3D12VA on Windows, VideoToolbox on macOS.
namespace HWDecode {

// Frame format of the platform's decode API, AV_PIX_FMT_NONE if there is none.
AVPixelFormat PixelFormat();

// Whether to decode this stream in hardware: everything the GPU can decode on
// Windows, only what is faster that way on macOS. -swdecode turns it off, and
// -hwdecode uses it for the rest on macOS too.
bool ShouldUse(const AVCodecParameters* par);

// Start creating the device in the background, as it can take over 100 ms.
void WarmUp();

// New reference to the device, or nullptr if it can't be created. Waits for a
// WarmUp in progress, and creates the device if there wasn't one.
AVBufferRef* RefDevice();

// Release the device. Must precede Profiler::Shutdown().
void Shutdown();

} // namespace HWDecode
