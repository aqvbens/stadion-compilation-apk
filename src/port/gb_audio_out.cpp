// Audio output for the GB Tower.
//
// The GB Tower mixes the Game Boy's sound itself (gb_tower_emulator_86CB0.c: APU channels -> 16-bit stereo PCM) and
// hands each buffer to the audio interface with osGbSetNextBuffer, pacing itself by osAiGetLength: each frame it
// renders about one frame of samples plus what keeps ~128 samples ahead of the DAC (GbAudio_UpdateFrame), so on the
// N64 the AI never holds more than a few milliseconds.
//
// osAiGetLength here is a virtual AI queue that the audio interface drains by VI frames at the DAC rate (like the
// N64), so the tower sizes its buffers as on hardware (~802 samples per frame) whatever the host's sound device does.
// (Reporting 0 made every buffer the maximum 816 samples and the PORT_GB_WAV dump ran ~1.5 % slow against ares.)
//
// The buffers then go to a small SDL3 audio stream of their own (the game's own sound goes through audio_out.cpp),
// which works like audio_out.cpp's: playback starts once the queue holds its target (a game retrace plus the device's
// request period), the playback ratio follows the fill level to absorb the difference between host frame pacing and
// the N64 DAC rate, and a queue that runs dry is filled up again before playback resumes. (GitHub issue #217: the
// stream used to play whatever the tower had queued, and the tower's own pacing kept that to a few milliseconds, less
// than the device takes at a time, so the device ran dry several times a second: crackling Game Boy sound.)
//
// Off in replay / lockstep runs (PORT_REPLAY, PORT_SPEED=max), where only the virtual queue paces the tower;
// PORT_GB_SOUND=1 forces it on, PORT_GB_SOUND=0 off (if unset, PORT_SOUND decides when it is set).
// PORT_TRACE_GB_AUDIO=1 prints the queue and playback ratio every two seconds and each time the queue ran dry.
#include <SDL3/SDL.h>
#include "web_audio.h" // (web build: an AudioWorklet instead of SDL's audio device)
#include "sound_settings.h" // launcher > Sound: Game Boy volume, master, Sound off, background mute, Sound delay
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include "StadionPort.h"

namespace {
constexpr double kViRate = 48681812.0 / (3094.0 * 263.0); // ~59.826 frames per second (audio_out.cpp)
#if defined(__APPLE__)
constexpr double kDefaultQueueTarget = 0.045;
#else
constexpr double kDefaultQueueTarget = 0.070;
#endif
constexpr double kMaxQueueTarget = 0.120; // the most the target grows to after the queue ran dry (s)

std::mutex gLock;
SDL_AudioStream* gStream = nullptr;
float gGain = -1.0f; // the stream's gain as last set (-1: not set on this stream)
int gFreq = 0;
int gStreamFreq = 0;
int gEnabled = -1;
// virtual AI queue: bytes queued, VI tick of the last drain, fractional bytes
uint64_t gVirtQueued = 0;
uint64_t gVirtTick = 0;
double gVirtFrac = 0;
// output stream pacing (as audio_out.cpp)
double gQueueTarget = kDefaultQueueTarget;
double gRatio = 1.0;
double gRateIntegral = 0.0;
double gQueueAvg = 0.0;  // smoothed fill level (s)
uint64_t gLastOutNs = 0; // host time of the previous buffer (SDL_GetTicksNS)
bool gPlaying = false;   // the device runs (paused while the queue fills up)
uint64_t gRuns = 0;      // times the queue ran dry while playing (PORT_TRACE_GB_AUDIO)

bool Trace() {
    static const bool trace = getenv("PORT_TRACE_GB_AUDIO") != nullptr;
    return trace;
}

bool Enabled() {
    if (gEnabled < 0) {
        const char* e = getenv("PORT_GB_SOUND");
        if (e == nullptr) {
            e = getenv("PORT_SOUND"); // the switch for all sound output (audio_out.cpp)
        }
        if (e != nullptr) {
            gEnabled = atoi(e) != 0;
        } else {
            const char* speed = getenv("PORT_SPEED");
            gEnabled = getenv("PORT_REPLAY") == nullptr && !(speed != nullptr && strcmp(speed, "max") == 0);
        }
    }
    return gEnabled != 0;
}

// N64 NTSC: VI clock 48681812 Hz, DAC rate = clock / round(clock / f), VI ~59.826 frames per second
void DrainVirtualQueue() {
    const double clock = 48681812.0;
    const int f = gFreq > 0 ? gFreq : 48000;
    const double dac = clock / (double)(long)(clock / f + 0.5);
    const uint64_t tick = Port_ViTick();
    if (tick > gVirtTick) {
        gVirtFrac += (double)(tick - gVirtTick) * dac / kViRate * 4.0;
        const uint64_t drain = (uint64_t)gVirtFrac & ~(uint64_t)3;
        gVirtFrac -= (double)drain;
        gVirtQueued = gVirtQueued > drain ? gVirtQueued - drain : 0;
        gVirtTick = tick;
    }
}

void OpenStream(int freq) {
    if (gStream != nullptr && gStreamFreq == freq) {
        return;
    }
    if (gStream != nullptr) {
        SDL_DestroyAudioStream(gStream);
        gStream = nullptr;
    }
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        gEnabled = 0;
        return;
    }
    SDL_AudioSpec spec = { SDL_AUDIO_S16, 2, freq };
    gStream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (gStream == nullptr) {
        gEnabled = 0;
        return;
    }
    gStreamFreq = freq;
    gQueueTarget = kDefaultQueueTarget;
#if !defined(__EMSCRIPTEN__)
    // one game retrace plus the device's request period, with a floor for scheduling jitter (as audio_out.cpp)
    SDL_AudioSpec deviceSpec = {};
    int periodFrames = 0;
    if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(gStream), &deviceSpec, &periodFrames) &&
        deviceSpec.freq > 0 && periodFrames > 0) {
        const double period = static_cast<double>(periodFrames) / deviceSpec.freq;
        gQueueTarget = std::clamp(1.0 / kViRate + period, 0.023, kDefaultQueueTarget);
    }
#endif
    gQueueTarget = Port::SoundQueueTarget(gQueueTarget); // launcher > Sound > Sound delay
    if (Trace()) fprintf(stderr, "[gb-audio] %d Hz, queue target %.1f ms\n", freq, gQueueTarget * 1000);
    gGain = -1.0f;
    gRatio = 1.0;
    gRateIntegral = 0.0;
    gLastOutNs = 0;
    gPlaying = false; // (the device stream opens paused: playback starts once the queue reaches its target)
}

void Output(const void* samples, uint32_t bytes) {
    if (gStream == nullptr) {
        OpenStream(gFreq > 0 ? gFreq : 48000); // the GB Tower mixes at 48 kHz (its osAiSetFrequency(0xBB80))
        if (gStream == nullptr) {
            return;
        }
    }
    constexpr double kMaxQueue = 0.280, kKp = 0.16, kKi = 0.01, kSmoothing = 0.5; // (audio_out.cpp Output)
    const double bytesPerSecond = gStreamFreq * 4.0;
    int queued = SDL_GetAudioStreamQueued(gStream);
    // a queue that ran dry is filled up again before playback resumes (instead of a succession of short buffers);
    // an excessive backlog (the tower ran ahead, the host stalled) is dropped
    const bool drained = gPlaying && queued >= 0 && queued < static_cast<int>(bytes) &&
                         SDL_GetAudioStreamAvailable(gStream) == 0;
    const uint64_t now = SDL_GetTicksNS();
    const double sinceLast = gLastOutNs != 0 ? (now - gLastOutNs) / 1e9 : 0.0;
    if (drained || queued > kMaxQueue * bytesPerSecond) {
        if (drained) gRuns++;
        if (Trace()) fprintf(stderr, "[gb-audio] rebuffering (%s)\n", drained ? "empty queue" : "excess backlog");
        // ran dry without a long stall: the host's frames come too unevenly for the target, so keep more queued
        if (drained && sinceLast < 0.1 && gQueueTarget < kMaxQueueTarget) {
            gQueueTarget = std::min(gQueueTarget * 1.5, kMaxQueueTarget);
            if (Trace()) fprintf(stderr, "[gb-audio] queue target raised to %.1f ms\n", gQueueTarget * 1000);
        }
        SDL_PauseAudioStreamDevice(gStream);
        SDL_ClearAudioStream(gStream);
        gPlaying = false;
        gRateIntegral = 0.0;
        gRatio = 1.0;
        SDL_SetAudioStreamFrequencyRatio(gStream, 1.0f);
        queued = 0;
    }
    const double dt = std::min(sinceLast, 0.1);
    gLastOutNs = now;
    if (gPlaying) {
        gQueueAvg += (queued / bytesPerSecond - gQueueAvg) * std::min(1.0, dt / kSmoothing);
        const double err = gQueueAvg - gQueueTarget; // s
        gRateIntegral = std::clamp(gRateIntegral + err * kKi * dt, -0.03, 0.03);
        gRatio = std::clamp(1.0 + gRateIntegral + std::clamp(err * kKp, -0.005, 0.005), 0.97, 1.03);
        SDL_SetAudioStreamFrequencyRatio(gStream, (float)gRatio);
    }
    const float gain = Port::SoundOutputGain(true);
    if (gain != gGain) {
        SDL_SetAudioStreamGain(gStream, gain);
        gGain = gain;
    }
    SDL_PutAudioStreamData(gStream, samples, (int)bytes);
    if (!gPlaying && SDL_GetAudioStreamQueued(gStream) >= gQueueTarget * bytesPerSecond) {
        gPlaying = true;
        gQueueAvg = gQueueTarget;
        SDL_ResumeAudioStreamDevice(gStream);
    }
    if (Trace()) {
        static uint64_t lastNs = 0;
        if (now - lastNs > 2000000000ull) {
            lastNs = now;
            fprintf(stderr, "[gb-audio] queued %.1f ms (avg %.1f, target %.1f) ratio %.4f, ran dry %llu times\n",
                    queued * 1000.0 / bytesPerSecond, gQueueAvg * 1000.0, gQueueTarget * 1000.0, gRatio,
                    (unsigned long long)gRuns);
        }
    }
}
} // namespace

extern "C" {

// osAiSetFrequency: the GB Tower sets its mixing rate here.
void Port_GbAudioSetFrequency(int32_t freq) {
    std::lock_guard<std::mutex> g(gLock);
    if (getenv("PORT_GB_WAV")) fprintf(stderr, "[gbsound] rate %d\n", (int)freq);
    if (freq <= 0) {
        return;
    }
    gFreq = freq;
    if (Enabled() && gStream != nullptr) {
        OpenStream(freq); // (otherwise opened on the first buffer: osAiSetFrequency is also the game's own call)
    }
}

// One mixed buffer: 16-bit stereo samples in host byte order. PORT_GB_WAV=<file> also writes the raw PCM there
// (16-bit stereo, the rate set by osAiSetFrequency; tools/pcm2wav.py makes a .wav of it).
void Port_GbAudioSubmit(const void* samples, uint32_t bytes) {
    std::lock_guard<std::mutex> g(gLock);
    static FILE* sDump = getenv("PORT_GB_WAV") ? fopen(getenv("PORT_GB_WAV"), "wb") : nullptr;
    if (sDump != nullptr && samples != nullptr) {
        fwrite(samples, 1, bytes, sDump);
        fflush(sDump);
    }
    if (samples == nullptr || bytes == 0) {
        return;
    }
    DrainVirtualQueue();
    gVirtQueued += bytes;
    if (Enabled()) {
        Output(samples, bytes);
    }
}

// osAiGetLength for the GB Tower: bytes still queued in the virtual audio interface.
uint32_t Port_GbAudioQueuedBytes(void) {
    std::lock_guard<std::mutex> g(gLock);
    DrainVirtualQueue();
    return (uint32_t)gVirtQueued;
}

} // extern "C"
