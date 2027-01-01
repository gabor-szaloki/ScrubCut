#pragma once

#include "core/VideoFrame.h"
#include "util/FFmpegUtils.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <vector>

// The frames around the resting playhead that stepping reads from: always one run
// of consecutive frames in display order, so the entry next to a frame is the next
// one in the file. Player::MaintainCache fills it on the seek thread while the main
// thread steps through it, hence the mutex. Entries share ownership of the pixels.
class FrameCache {
public:
    enum class Result {
        Found,
        NotCached,  // not there yet
        FileEdge,   // there is none: the file starts or ends here
    };

    // Replace everything. `frames` are consecutive.
    void Reset(std::vector<VideoFramePtr> frames) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_frames = std::move(frames);
        m_atFileStart = m_atFileEnd = false;
    }
    void Clear() { Reset({}); }

    // Add the frames right before `start`, or right after `end`. Returns false if
    // that's no longer where the run starts or ends.
    bool Prepend(int64_t start, std::vector<VideoFramePtr> frames) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_frames.empty() || m_frames.front()->pts != start) return false;
        m_frames.insert(m_frames.begin(), std::make_move_iterator(frames.begin()),
                        std::make_move_iterator(frames.end()));
        return true;
    }
    bool Append(int64_t end, VideoFramePtr frame) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_frames.empty() || m_frames.back()->pts != end) return false;
        m_frames.push_back(std::move(frame));
        return true;
    }

    // Note that the run reaches the file's first / last frame.
    void SetAtFileStart(int64_t start) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_frames.empty() && m_frames.front()->pts == start) m_atFileStart = true;
    }
    void SetAtFileEnd(int64_t end) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_frames.empty() && m_frames.back()->pts == end) m_atFileEnd = true;
    }

    // Get the frame before (direction < 0) or after the one at `pts`. Decoders can
    // disagree slightly on a guessed pts, so frames within `tolerance` of it count
    // as the same one.
    Result Neighbor(int64_t pts, int direction, int64_t tolerance, VideoFramePtr& out) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int i = IndexOf(pts, tolerance);
        if (i < 0) return Result::NotCached;
        const int next = direction < 0 ? i - 1 : i + 1;
        if (next < 0) return m_atFileStart ? Result::FileEdge : Result::NotCached;
        if (next >= static_cast<int>(m_frames.size()))
            return m_atFileEnd ? Result::FileEdge : Result::NotCached;
        out = m_frames[next];
        return Result::Found;
    }

    // Drop what's further than this many frames from the one at `pts`, or
    // everything if that isn't cached.
    void Trim(int64_t pts, int64_t tolerance, int maxBefore, int maxAfter) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int i = IndexOf(pts, tolerance);
        if (i < 0) {
            m_frames.clear();
            m_atFileStart = m_atFileEnd = false;
            return;
        }
        if (static_cast<int>(m_frames.size()) - 1 - i > maxAfter) {
            m_frames.erase(m_frames.begin() + i + maxAfter + 1, m_frames.end());
            m_atFileEnd = false;
        }
        if (i > maxBefore) {
            m_frames.erase(m_frames.begin(), m_frames.begin() + (i - maxBefore));
            m_atFileStart = false;
        }
    }

    struct Window {
        bool contains = false;  // whether the frame asked for is cached
        int before = 0, after = 0;  // number of frames on either side of it
        int64_t start = AV_NOPTS_VALUE, end = AV_NOPTS_VALUE;
        bool atFileStart = false, atFileEnd = false;
    };
    Window GetWindow(int64_t pts, int64_t tolerance) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        Window w;
        const int i = IndexOf(pts, tolerance);
        if (i < 0) return w;
        w.contains = true;
        w.before = i;
        w.after = static_cast<int>(m_frames.size()) - 1 - i;
        w.start = m_frames.front()->pts;
        w.end = m_frames.back()->pts;
        w.atFileStart = m_atFileStart;
        w.atFileEnd = m_atFileEnd;
        return w;
    }

    int Count() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(m_frames.size());
    }

private:
    // Index of the frame closest to `pts`, or -1 if none is within `tolerance`.
    // Callers hold m_mutex.
    int IndexOf(int64_t pts, int64_t tolerance) const {
        auto it = std::lower_bound(m_frames.begin(), m_frames.end(), pts,
            [](const VideoFramePtr& f, int64_t p) { return f->pts < p; });
        if (it != m_frames.begin() &&
            (it == m_frames.end() || pts - (*std::prev(it))->pts < (*it)->pts - pts))
            --it;
        if (it == m_frames.end() || std::abs((*it)->pts - pts) > tolerance) return -1;
        return static_cast<int>(it - m_frames.begin());
    }

    mutable std::mutex m_mutex;
    std::vector<VideoFramePtr> m_frames;
    bool m_atFileStart = false;
    bool m_atFileEnd = false;
};
