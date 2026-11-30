/**
 * SDL3 Audio Output Backend (POSIX hosts)
 *
 * The same xa2_* contract as apu_sdl2.c, against SDL3. Why a second file
 * rather than a patch: SDL2 and SDL3 share symbol names (SDL_Init,
 * SDL_OpenAudioDevice, SDL_GetError, ...) but not their contracts, and one
 * process binds every caller to whichever library the linker sees first. A
 * build that links both -- which is what happens when a GPU back end needs
 * SDL3 while the audio device is SDL2 -- silently hands SDL2's calls to SDL3.
 * The failure is quiet and the message is empty, because nothing inside SDL3
 * went wrong: SDL_InitSubSystem returns true on success in SDL3 and 0 on
 * success in SDL2, so a working audio device read as a failure and printed
 * "audio init failed:" with no reason.
 *
 * What actually changed between the two APIs:
 *
 *   - SDL_InitSubSystem returns bool (true = success), not 0-on-success.
 *   - SDL_AudioSpec lost `samples` and `callback`: a device is opened silent
 *     and fed through a stream, never through a user callback.
 *   - SDL_QueueAudio / SDL_GetQueuedAudioSize / SDL_ClearQueuedAudio are gone.
 *     SDL_AudioStream is the queue: SDL_PutAudioStreamData feeds it,
 *     SDL_GetAudioStreamAvailable reads the depth, and binding the stream to
 *     the device makes the device thread drain it.
 *
 * The APU frame thread still hands over one EP period (256 stereo frames) at
 * a time and the queue depth still paces it, so mcpx_apu_pace_step and the
 * marks keep the same meaning.
 *
 * Headless runs (RECOMP_HEADLESS=1) use the "dummy" driver unless
 * SDL_AUDIODRIVER is already set, exactly as the SDL2 backend does: it drains
 * in real time with no device, so pacing behaves correctly and nothing reaches
 * the speakers.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu_xaudio2.h"

#if !defined(_WIN32)

#include <SDL3/SDL.h>
#include <time.h>

#define SDLA_SAMPLE_RATE   48000
#define SDLA_CHANNELS      2
/* Same defaults and knobs as the SDL2/XAudio2 backends: 512 x 4 is 10.7 ms
 * per buffer, 43 ms queued at the high mark. The count is a pacing mark, not
 * a slot limit -- the stream's buffer is unbounded. */
#define SDLA_BUF_SAMPLES_DEFAULT 512
#define SDLA_NUM_BUFS_DEFAULT    4
#define SDLA_BUF_SAMPLES_MIN     128
#define SDLA_BUF_SAMPLES_MAX     4096
#define SDLA_NUM_BUFS_MIN        2
#define SDLA_NUM_BUFS_MAX        8

#define SDLA_FRAME_BYTES (SDLA_CHANNELS * (int)sizeof(int16_t))

static SDL_AudioDeviceID g_dev;
static SDL_AudioStream  *g_stream;
static int       g_buf_samples = SDLA_BUF_SAMPLES_DEFAULT;
static int       g_num_bufs    = SDLA_NUM_BUFS_DEFAULT;
static int       g_initialized;
static int       g_audio_opened;    /* this backend brought SDL audio up */
static int       g_frames_written;  /* periods handed to the queue */
static unsigned  g_underruns;
static uint64_t  g_samples_queued;  /* sample frames handed over, ever */
static int       g_dry;
static int64_t   g_underrun_logged_ms;

static int env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v;
    if (!e || !*e) return def;
    v = atoi(e);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int xa2_init(void)
{
    SDL_AudioSpec want;
    const char *driver;
    const char *e;
    int dev_frames = 0;

    if (g_initialized) return 1;

    g_buf_samples = env_int("RECOMP_AUDIO_BUF_SAMPLES", SDLA_BUF_SAMPLES_DEFAULT,
                            SDLA_BUF_SAMPLES_MIN, SDLA_BUF_SAMPLES_MAX);
    g_num_bufs    = env_int("RECOMP_AUDIO_BUF_COUNT", SDLA_NUM_BUFS_DEFAULT,
                            SDLA_NUM_BUFS_MIN, SDLA_NUM_BUFS_MAX);

    /* A headless run has no reason to grab a speaker. */
    e = getenv("RECOMP_HEADLESS");
    if (e && *e && *e != '0')
        setenv("SDL_AUDIODRIVER", "dummy", 0);

    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        /* SDL3: true means it worked. This single inverted check is what made
         * the SDL2 backend report a silent failure under SDL3. */
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            fprintf(stderr, "[SDL3] audio init failed: %s\n", SDL_GetError());
            return 0;
        }
        g_audio_opened = 1;
    }

    memset(&want, 0, sizeof(want));
    want.format   = SDL_AUDIO_S16;      /* the mixer's native s16 */
    want.channels = SDLA_CHANNELS;
    want.freq     = SDLA_SAMPLE_RATE;

    /* NULL device = the system default. No allowed_changes: the mixer's
     * 48 kHz s16 stereo is what the stream is built for, and SDL converts
     * for the device on the way out if it has to. */
    /* SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK is SDL 3.4's sentinel for "whatever
     * the system is playing through now"; a literal 0 is an invalid instance
     * id and fails with "Invalid audio device instance ID". */
    g_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want);
    if (g_dev == 0) {
        fprintf(stderr, "[SDL3] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        if (g_audio_opened) { SDL_QuitSubSystem(SDL_INIT_AUDIO); g_audio_opened = 0; }
        return 0;
    }

    /* The stream is the queue SDL2 used to keep inside the device. Its source
     * format is what the APU produces; the destination is filled in from the
     * device when it is bound. */
    g_stream = SDL_CreateAudioStream(&want, NULL);
    if (!g_stream) {
        fprintf(stderr, "[SDL3] SDL_CreateAudioStream failed: %s\n", SDL_GetError());
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
        if (g_audio_opened) { SDL_QuitSubSystem(SDL_INIT_AUDIO); g_audio_opened = 0; }
        return 0;
    }
    if (!SDL_BindAudioStream(g_dev, g_stream)) {
        fprintf(stderr, "[SDL3] SDL_BindAudioStream failed: %s\n", SDL_GetError());
        SDL_DestroyAudioStream(g_stream);
        g_stream = NULL;
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
        if (g_audio_opened) { SDL_QuitSubSystem(SDL_INIT_AUDIO); g_audio_opened = 0; }
        return 0;
    }

    /* SDL3 has no samples field on the spec; the device's real buffer depth
     * comes from SDL_GetAudioDeviceFormat. The pacing marks want it, because
     * a driver that grants a bigger buffer than asked needs marks sized for
     * what it actually gave. */
    if (SDL_GetAudioDeviceFormat(g_dev, NULL, &dev_frames) && dev_frames > 0) {
        if (dev_frames != g_buf_samples) {
            fprintf(stderr, "[SDL3] device buffer is %d samples (asked %d)\n",
                    dev_frames, g_buf_samples);
            g_buf_samples = dev_frames;
            if (g_buf_samples > SDLA_BUF_SAMPLES_MAX)
                g_buf_samples = SDLA_BUF_SAMPLES_MAX;
        }
    }

    g_frames_written = 0;
    g_samples_queued = 0;
    g_dry = 0;
    g_initialized = 1;
    SDL_ResumeAudioDevice(g_dev);

    driver = SDL_GetCurrentAudioDriver();
    fprintf(stderr, "[SDL3] audio initialized: driver %s (%d Hz stereo 16-bit, %d x %d-sample buffers, %.1f ms queued max)%s\n",
            driver ? driver : "?", SDLA_SAMPLE_RATE, g_num_bufs, g_buf_samples,
            1000.0 * g_num_bufs * g_buf_samples / SDLA_SAMPLE_RATE,
            driver && !strcmp(driver, "dummy") ? " [silent: no device output]" : "");
    return 1;
}

void xa2_shutdown(void)
{
    if (g_stream) {
        SDL_UnbindAudioStreams(&g_stream, 1);
        SDL_DestroyAudioStream(g_stream);
        g_stream = NULL;
    }
    if (g_dev) {
        SDL_PauseAudioDevice(g_dev);
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
    }
    if (g_audio_opened) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        g_audio_opened = 0;
    }
    if (g_initialized)
        fprintf(stderr, "[SDL3] shut down (%d periods written, %u underruns)\n",
                g_frames_written, g_underruns);
    g_initialized = 0;
}

int xa2_is_active(void)
{
    return g_initialized;
}

/* Hand one EP period to the stream. SDL copies the samples, so the caller's
 * buffer is free on return. Nothing is refused for depth: the stream grows,
 * and pacing by depth holds it at the marks. */
int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    int bytes;

    if (!g_initialized || !g_stream || num_samples <= 0) return 0;

    bytes = num_samples * SDLA_FRAME_BYTES;
    if (!SDL_PutAudioStreamData(g_stream, samples, bytes)) {
        fprintf(stderr, "[SDL3] SDL_PutAudioStreamData failed: %s\n", SDL_GetError());
        return 0;
    }
    g_frames_written++;
    g_samples_queued += (uint64_t)num_samples;
    return 1;
}

int xa2_get_buffer_size(void)
{
    return g_buf_samples;
}

int xa2_get_buffer_count(void)
{
    return g_num_bufs;
}

/* Sample frames sitting in the stream that the device has not pulled. The
 * device holds up to one more buffer in flight, which this does not count,
 * the same way XAudio2's BuffersQueued does not count the one playing.
 * Also the underrun detector: an empty stream after audio has started means
 * the device's last pull was short and padded with silence; counted once per
 * dry spell and reported at most once a second. A drain announced by
 * xa2_expect_drain (the frame thread pausing) is not one. */
int xa2_queued_samples(void)
{
    int bytes;

    if (!g_initialized || !g_stream) return 0;
    bytes = SDL_GetAudioStreamAvailable(g_stream);
    if (bytes <= 0 && g_frames_written > 0) {
        if (!g_dry) {
            int64_t now = now_ms();
            g_dry = 1;
            g_underruns++;
            if (now - g_underrun_logged_ms >= 1000) {
                g_underrun_logged_ms = now;
                fprintf(stderr, "[SDL3] underrun x%u\n", g_underruns);
            }
        }
    } else {
        g_dry = 0;
    }
    return bytes > 0 ? bytes / SDLA_FRAME_BYTES : 0;
}

void xa2_expect_drain(void)
{
    g_dry = 1;
}

unsigned xa2_underruns(void)
{
    return g_underruns;
}

/* What the device has pulled off the stream; it leads the speaker by up to one
 * device buffer. */
uint64_t xa2_samples_played(void)
{
    uint64_t queued;

    if (!g_initialized || !g_stream) return 0;
    queued = (uint64_t)(SDL_GetAudioStreamAvailable(g_stream) / SDLA_FRAME_BYTES);
    return g_samples_queued > queued ? g_samples_queued - queued : 0;
}

#endif /* !_WIN32 */
