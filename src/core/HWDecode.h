#pragma once

#include "util/FFmpegUtils.h"

// Hardware video decoding: the platform's decode API, the GPU device all
// decoders share, and which files use it. VideoDecoder does the decoding.
// D3D12VA on Windows, VideoToolbox on macOS.
namespace HWDecode {

// Frame format of the platform's decode API, AV_PIX_FMT_NONE if there is none.
AVPixelFormat PixelFormat();

// The user's choice. Auto: everything the GPU can decode on Windows, only what is
// faster that way on macOS. On: everything it can decode. The values are saved in
// the preferences.
enum class Mode { Off = 0, On = 1, Auto = 2 };
inline constexpr int kModeCount = 3;

// Applies to files opened from then on, see Player::UpdateHardwareDecoding.
void SetMode(Mode mode);
// The mode in effect: forced by -swdecode / -hwdecode, else the one set.
Mode GetMode();
bool IsModeForced();

// Why not to decode this stream in hardware, going by the mode: a sentence for the
// user, or nullptr if hardware should be used.
const char* WhyNot(const AVCodecParameters* par);
inline bool ShouldUse(const AVCodecParameters* par) { return !WhyNot(par); }

// Start creating the device in the background, as it can take over 100 ms.
void WarmUp();

// New reference to the device, or nullptr if it can't be created. Waits for a
// WarmUp in progress, and creates the device if there wasn't one.
AVBufferRef* RefDevice();

// Release the device. Must precede Profiler::Shutdown().
void Shutdown();

} // namespace HWDecode
