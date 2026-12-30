// Temporary: scripted scrubbing, seeking, stepping and playback, to compare
// decoders on different machines. Run `ScrubCut <file> -benchmark` with
// -swdecode or -hwdecode; prints one "Bench:" line per test, then quits.
#include "ScrubBench.h"
#include "core/Player.h"
#include "util/Log.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace bench {
struct Req { double t, target; };
struct G { const char* name; double len; };
static const G kG[] = {{"drag-fast", 3.0}, {"drag-fine", 3.0}, {"random", 3.0}, {"key-hold", 3.5}, {"key-tap", 3.5}, {"step-back", 3.0}, {"step-fwd", 3.0}, {"play-1x", 3.0}, {"play-2x", 3.0}, {"play-4x", 3.0}, {"play-8x", 3.0}};
static int st = 0; static double st0 = 0, sec0 = 0, stepMax = 0; static int nstep = 0;
static int held = 0; static double pressT = 0, lastTarget = -1; static bool wantRight = true;
static void Arrow(int d, bool down, bool rep = false) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.timestamp = SDL_GetTicksNS();
    e.key.scancode = d > 0 ? SDL_SCANCODE_RIGHT : SDL_SCANCODE_LEFT;
    e.key.key = d > 0 ? SDLK_RIGHT : SDLK_LEFT;
#ifdef __APPLE__
    e.key.mod = SDL_KMOD_LALT;   // 1 s seeks, see kKeys in App.cpp
#else
    e.key.mod = SDL_KMOD_LCTRL;
#endif
    e.key.down = down;
    e.key.repeat = rep;
    SDL_PushEvent(&e);
}
static void Release() { if (held) Arrow(held, false); held = 0; }
static double Now() { return SDL_GetTicksNS() / 1e6; }
static double Pct(std::vector<double> v, double p) { if (v.empty()) return 0; std::sort(v.begin(), v.end()); return v[(size_t)(p * (v.size() - 1) + .5)]; }
static int phase = -1; static bool settling = false; static double t0 = 0, lastReq = 0, lastShown = 0, lastCall = 0, relT = 0, finalT = 0, pos = 0, dir = 1; static int nrand = 0;
static std::vector<Req> reqs; static std::vector<double> gaps, ages, calls;
static double born = 0, shownSec = -1;
}
const VideoFrame* ScrubBench::Tick(Player& p_, const VideoFrame* f) {
    using namespace bench;
    double now = Now();
    if (!p_.HasMedia()) return f;
    if (!born) born = now;
    const int N = sizeof(kG) / sizeof(kG[0]);
    if (phase >= N) return f;
    const double tb = p_.GetVideoTimeBaseSec(), fd = p_.GetFrameDuration(), dur = std::min(p_.GetDuration(), 60.0);
    auto begin = [&] { phase++; st = 0; nstep = 0; stepMax = 0; lastTarget = -1; settling = false; reqs.clear(); gaps.clear(); ages.clear(); calls.clear(); t0 = now; lastReq = 0; lastShown = now; lastCall = now; nrand = 0; pos = dur * 0.1; dir = 1;
        if (phase >= N) { SDL_Event e{}; e.type = SDL_EVENT_QUIT; SDL_PushEvent(&e); } else if (phase < 2) p_.SetScrubbing(true); };
    static bool paused = false; static bool started = false; if (!started) { if (!paused && now - born > 1000) { p_.SetMuted(true); p_.Pause(); paused = true; } if (now - born > 2500) { started = true; phase = std::atoi(CommandLine::Get().GetValue("-benchfrom", "0").c_str()) - 1; begin(); } return f; }
    if (phase >= 5) {
        const bool play = phase >= 7;
        const double speed = play ? double(1 << (phase - 7)) : 1.0;
        const double start = phase == 5 ? dur * 0.7 : dur * 0.1;
        if (f) shownSec = f->pts * tb;
        if (st == 0) { p_.SeekTo(start); st = 1; t0 = now; lastCall = now; return f; }
        if (st == 1) {   // landed, then half a second for the step-back cache
            if (now - t0 > 15000) { LOG_INFO("Bench: %s start TIMEOUT: wanted %.3f, last shown %.3f, clock %.3f, playing=%d resume=%d busy=%d eof=%d", kG[phase].name, start, shownSec, p_.GetPlaybackTime(), p_.IsPlaying(), p_.WillResumeAfterSeek(), p_.IsSeekBusy(), p_.IsEOF()); begin(); return f; }
            if (shownSec < start - fd * 2 || shownSec > start + fd * 2) { st0 = now; return f; }
            if (now - st0 < 500) return f;
            if (play) { p_.SetSpeed(speed); p_.Play(); }
            st = 2; st0 = lastShown = lastCall = lastReq = now; sec0 = shownSec; return f;
        }
        calls.push_back(now - lastCall); lastCall = now;
        if (f) { gaps.push_back(now - lastShown); lastShown = now; }
        const double el = (now - st0) / 1000;
        if (el >= kG[phase].len || (play && shownSec > p_.GetDuration() - 0.25) || (phase == 6 && shownSec > dur * .95) || (phase == 5 && shownSec < fd * 3)) {
            gaps.push_back(now - lastShown);
            if (play) { p_.Pause(); p_.SetSpeed(1.0);
                LOG_INFO("Bench: %-10s shown/s=%.1f of %.0f | speed kept=%.0f%% | gap max=%.0f | ui med=%.1f max=%.0f | %.1f s", kG[phase].name, (gaps.size() - 1) / el, speed / fd, 100 * (shownSec - sec0) / (el * speed), Pct(gaps, 1), Pct(calls, .5), Pct(calls, 1), el);
            } else LOG_INFO("Bench: %-10s shown/s=%.1f | gap med=%.0f max=%.0f | step call max=%.0f | ui med=%.1f max=%.0f | n=%d steps", kG[phase].name, (gaps.size() - 1) / el, Pct(gaps, .5), Pct(gaps, 1), stepMax, Pct(calls, .5), Pct(calls, 1), nstep);
            fflush(stdout); begin(); return f;
        }
        if (!play && now - lastReq >= 33) { lastReq = now; p_.StepFrame(phase == 5 ? -1 : 1); stepMax = std::max(stepMax, Now() - now); nstep++; }
        return f;
    }
    if (!settling) { calls.push_back(now - lastCall); }
    lastCall = now;
    // Already on screen when the keys were released: nothing left to wait for.
    const bool there = settling && relT > 0 && !f && shownSec >= finalT - fd * .6 && shownSec < finalT + fd * 1.6;
    if (f) shownSec = f->pts * tb;
    if (f || there) {
        double p = shownSec;
        if (!settling) { gaps.push_back(now - lastShown); lastShown = now;
            for (size_t i = reqs.size(); i-- > 0;) if (p >= reqs[i].target - fd * .6 && p < reqs[i].target + fd * 1.6) { ages.push_back(now - reqs[i].t); break; } }
        else if (p >= finalT - fd * .6 && p < finalT + fd * 1.6 && relT > 0) {
            double el = (relT - t0) / 1000;
            gaps.push_back(relT - lastShown);
            LOG_INFO("Bench: %-10s shown/s=%.1f gap med=%.0f max=%.0f | age med=%.0f p90=%.0f | final=%.0f | ui med=%.1f max=%.0f | n=%d/%d", kG[phase].name, ages.size() / el, Pct(gaps, .5), Pct(gaps, 1), Pct(ages, .5), Pct(ages, .9), there ? 0.0 : now - relT, Pct(calls, .5), Pct(calls, 1), (int)ages.size(), (int)reqs.size());
            fflush(stdout); relT = -now; }
    }
    if (settling) { if (relT < 0 ? now + relT > 700 : now - relT > 8000) { if (relT > 0) LOG_INFO("Bench: %s final TIMEOUT", kG[phase].name); begin(); } return f; }
    double s = (now - t0) / 1000, k = s / kG[phase].len;
    const bool end = k >= 1.0;
    double target = 0; double every = phase == 2 ? 150 : 33;
    switch (phase) {
        case 0: target = dur * (0.05 + 0.85 * (k < .5 ? 2 * k : 2 - 2 * k)); break;                 // sweep there and back
        case 1: target = dur * 0.5 + std::min(1.5, dur * .2) * std::sin(k * 6.2831853); break;      // about 3 s back and forth
        case 2: target = dur * 0.95 * std::fmod(0.137 + nrand * 0.61803398875, 1.0); break;
    }
    if (phase >= 3) {   // key presses, through the event queue
        const double cur = p_.GetSeekTargetTime();
        if (nrand == 0) { p_.SeekTo(dur * 0.1); nrand = 1; pressT = now; wantRight = true; lastTarget = dur * 0.1; return f; }
        if (cur != lastTarget) { reqs.push_back({now, cur}); lastTarget = cur; }
        if (end) { Release(); settling = true; relT = now; finalT = cur; return f; }
        if (cur > dur * .95 - 1) wantRight = false; else if (cur < 1.05) wantRight = true;
        const int want = wantRight ? 1 : -1;
        if (phase == 3) {
            if (held != want) { if (held) Arrow(held, false); const bool turn = held != 0; held = want; Arrow(held, true); pressT = turn ? now : now + 500 - 33; }
            else if (now - pressT >= 33) { Arrow(held, true, true); pressT = now; }
        } else {
            if (held && now - pressT > 60) { Arrow(held, false); held = 0; }
            else if (!held && now - pressT > 166) { held = want; Arrow(held, true); pressT = now; }
        }
        return f;
    }
    if (end) { p_.SetScrubbing(false); settling = true; relT = now; finalT = target + (phase == 0 ? 1.0 / 3 : phase == 1 ? 0.21 : 0); p_.SeekTo(finalT); return f; }
    if (now - lastReq > every) { p_.SeekTo(target); reqs.push_back({now, target}); lastReq = now; nrand++; pos = target; }
    return f;
}
