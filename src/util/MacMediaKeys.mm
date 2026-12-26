// macOS media keys via MediaPlayer's remote command center. Built with ARC like
// every .mm in src/.
#include "util/MacMediaKeys.h"

#import <AppKit/AppKit.h>
#import <MediaPlayer/MediaPlayer.h>
#include <SDL3/SDL.h>
#include <cmath>

namespace {

MacNowPlaying g_published;       // last state handed to the system
uint64_t g_publishedNS = 0;      // when, to extrapolate its position

NSTimer* g_holdTimer = nil;      // repeats a held seek key; main thread only

bool PushKey(SDL_Keycode key, bool repeat) {
    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.key = key;
    event.key.down = true;
    event.key.repeat = repeat;
    return SDL_PushEvent(&event);
}

// SDL_PushEvent is thread-safe, so the handler's thread doesn't matter.
void AddCommand(MPRemoteCommand* command, SDL_Keycode key) {
    [command addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent*) {
        return PushKey(key, false) ? MPRemoteCommandHandlerStatusSuccess
                                   : MPRemoteCommandHandlerStatusCommandFailed;
    }];
}

void StopHold() {
    [g_holdTimer invalidate];
    g_holdTimer = nil;
}

// A held key arrives as one begin and one end event, with no repeats between.
// Generate them at the user's key-repeat rate so it feels like a held arrow.
void AddHoldCommand(MPRemoteCommand* command, SDL_Keycode key) {
    [command addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent* e) {
        const bool begin =
            static_cast<MPSeekCommandEvent*>(e).type == MPSeekCommandEventTypeBeginSeeking;
        dispatch_async(dispatch_get_main_queue(), ^{
            StopHold();
            if (!begin || !g_published.hasMedia) return;
            PushKey(key, false);
            g_holdTimer = [NSTimer timerWithTimeInterval:NSEvent.keyRepeatInterval
                                                 repeats:YES
                                                   block:^(NSTimer*) { PushKey(key, true); }];
            [NSRunLoop.mainRunLoop addTimer:g_holdTimer forMode:NSRunLoopCommonModes];
        });
        return MPRemoteCommandHandlerStatusSuccess;
    }];
}

}  // namespace

void MacMediaKeysInit() {
    @autoreleasepool {
        MPRemoteCommandCenter* center = [MPRemoteCommandCenter sharedCommandCenter];
        AddCommand(center.togglePlayPauseCommand, SDLK_MEDIA_PLAY_PAUSE);
        AddCommand(center.playCommand, SDLK_MEDIA_PLAY);
        AddCommand(center.pauseCommand, SDLK_MEDIA_PAUSE);
        AddCommand(center.stopCommand, SDLK_MEDIA_STOP);
        // The keyboard's fast-forward / rewind keys arrive as next / previous
        // track when tapped (sent on release, once it's known not to be a hold)
        // and as seek forward / backward when held.
        AddCommand(center.nextTrackCommand, SDLK_MEDIA_NEXT_TRACK);
        AddCommand(center.previousTrackCommand, SDLK_MEDIA_PREVIOUS_TRACK);
        AddHoldCommand(center.seekForwardCommand, SDLK_MEDIA_FAST_FORWARD);
        AddHoldCommand(center.seekBackwardCommand, SDLK_MEDIA_REWIND);
    }
}

void MacMediaKeysShutdown() {
    @autoreleasepool {
        MPRemoteCommandCenter* center = [MPRemoteCommandCenter sharedCommandCenter];
        for (MPRemoteCommand* command in @[
                 center.togglePlayPauseCommand, center.playCommand, center.pauseCommand,
                 center.stopCommand, center.nextTrackCommand, center.previousTrackCommand,
                 center.seekForwardCommand, center.seekBackwardCommand ])
            [command removeTarget:nil];
        MacUpdateNowPlaying(MacNowPlaying{});
    }
}

void MacUpdateNowPlaying(const MacNowPlaying& s) {
    const uint64_t now = SDL_GetTicksNS();
    // The system advances the position itself from the rate; only re-publish it
    // when ours has drifted from that (a seek, or a stall).
    double expected = g_published.positionSec;
    if (g_published.playing)
        expected += static_cast<double>(now - g_publishedNS) * 1e-9 * g_published.speed;
    if (s.hasMedia == g_published.hasMedia && s.playing == g_published.playing &&
        s.title == g_published.title && s.durationSec == g_published.durationSec &&
        s.speed == g_published.speed && std::fabs(s.positionSec - expected) < 1.0)
        return;
    g_published = s;
    g_publishedNS = now;

    @autoreleasepool {
        MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
        if (!s.hasMedia) {
            StopHold();  // the end event may never come
            center.nowPlayingInfo = nil;
            center.playbackState = MPNowPlayingPlaybackStateStopped;
            return;
        }
        center.nowPlayingInfo = @{
            MPMediaItemPropertyTitle : [NSString stringWithUTF8String:s.title.c_str()] ?: @"ScrubCut",
            MPMediaItemPropertyPlaybackDuration : @(s.durationSec),
            MPNowPlayingInfoPropertyElapsedPlaybackTime : @(s.positionSec),
            MPNowPlayingInfoPropertyPlaybackRate : @(s.playing ? s.speed : 0.0),
            MPNowPlayingInfoPropertyDefaultPlaybackRate : @1.0,
            MPNowPlayingInfoPropertyMediaType : @(MPNowPlayingInfoMediaTypeVideo),
        };
        center.playbackState = s.playing ? MPNowPlayingPlaybackStatePlaying
                                         : MPNowPlayingPlaybackStatePaused;
    }
}
