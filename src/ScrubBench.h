#pragma once

class Player;
struct VideoFrame;

namespace ScrubBench {
// Drives the player when run with -benchmark. Call once per app frame, with the
// frame that is about to be shown (or nullptr), which is also returned.
const VideoFrame* Tick(Player& player, const VideoFrame* frame);
}
