#pragma once

#ifdef __APPLE__

#include <string>

// macOS routes media keys (keyboard, headphones, Control Center) to the system's
// "Now Playing" app rather than the focused window, so SDL never sees them.
// This registers for them and re-posts each as an SDL_EVENT_KEY_DOWN with the
// SDLK_MEDIA_* key that Windows gets natively; App::HandleMediaKey serves both.
void MacMediaKeysInit();
void MacMediaKeysShutdown();

struct MacNowPlaying {
    bool hasMedia = false;
    bool playing = false;
    std::string title;
    double durationSec = 0.0;
    double positionSec = 0.0;
    double speed = 1.0;
};

// Publish playback state — required for macOS to route the keys to us. Cheap to
// call every frame: only forwards to the system when something changed.
void MacUpdateNowPlaying(const MacNowPlaying& state);

#endif
