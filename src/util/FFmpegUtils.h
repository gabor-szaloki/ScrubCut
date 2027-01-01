#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
}

#include <cmath>
#include <cstdint>
#include <string>

namespace ff {

// Convert an FFmpeg error code to a human-readable string.
inline std::string ErrorString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return buf;
}

// Timeline seconds to stream ticks. Seeks and exports both use this, so a mark
// resolves to the same frame on export as on screen: the first one at or after
// the result. Rounds, as a clock time is pts * av_q2d(tb) and dividing it back
// can land just below the pts. Truncating would then give the frame before it
// in files with one tick per frame.
inline int64_t SecondsToPts(double sec, AVRational tb) {
    return std::llround(sec / av_q2d(tb));
}

} // namespace ff
