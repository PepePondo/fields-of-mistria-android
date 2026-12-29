// The mixer may start before, during or after SDL's audio. Run with SDL_AUDIO_DRIVER=dummy, no game files.
#include <assert.h>
#include <stdarg.h>
#include "../runtime/src/fmod_steam_bridge.c"
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

static int opens, waits, failures;

void ol_log(const char *fmt, ...)
{
    char line[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    puts(line);
    if (strstr(line, "AudioStream ready")) opens++;
    if (strstr(line, "waiting for SDL")) waits++;
    if (strstr(line, "unavailable")) failures++;
}

static void set_params(alsa_pcm_t *p)
{
    alsa_hw_t hw = { ALSA_FMT_S16_LE, 48000, 2, 1024, 4096 };
    memset(p, 0, sizeof *p);
    SeCpu cpu = {0};
    cpu.r[R_RDI] = (uintptr_t)p;
    cpu.r[R_RSI] = (uintptr_t)&hw;
    imp_snd_pcm_hw_params(&cpu);
    assert(!cpu.r[R_RAX]);
}

static double submit(alsa_pcm_t *p, int blocks)
{
    static int16_t block[1024 * 2];
    uint64_t start = audio_now_ns();
    for (int i = 0; i < blocks; i++) {
        SeCpu cpu = {0};
        cpu.r[R_RDI] = (uintptr_t)p;
        cpu.r[R_RSI] = (uintptr_t)block;
        cpu.r[R_RDX] = 1024;
        imp_snd_pcm_writei(&cpu);
        assert(cpu.r[R_RAX] == 1024);
    }
    return (audio_now_ns() - start) / 1e6;
}

int main(void)
{
    SDL_SetMainReady();
    alsa_pcm_t p;

    // Mixer first. SDL counts the subsystem as started before it is, so that alone must not open a stream.
    set_params(&p);
    assert(SDL_InitSubSystem(SDL_INIT_AUDIO));
    double ms = submit(&p, 10);
    assert(!p.stream && !opens && !failures && waits == 1);
    assert(ms > 200); // still paced at 21 ms a block
    fom_audio_set_ready(1);
    submit(&p, 1);
    assert(p.stream && p.audio_ok && opens == 1); // the next write, not 10 seconds later
    submit(&p, 5);
    assert(opens == 1);

    // Shut down and started again.
    fom_audio_set_ready(0);
    assert(!p.stream && !p.audio_ok);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    submit(&p, 2);
    assert(!p.stream && opens == 1 && !failures);
    assert(SDL_InitSubSystem(SDL_INIT_AUDIO));
    fom_audio_set_ready(1);
    submit(&p, 1);
    assert(p.stream && opens == 2);
    fom_audio_set_ready(0);

    // SDL first.
    waits = 0;
    fom_audio_set_ready(1);
    set_params(&p);
    assert(p.stream && opens == 3 && !waits);
    fom_audio_set_ready(0);

    // Ready while the app is in the background: nothing opens until it returns.
    set_params(&p);
    fom_audio_set_paused(1);
    fom_audio_set_ready(1);
    submit(&p, 3);
    assert(!p.stream && opens == 3);
    fom_audio_set_paused(0);
    submit(&p, 1);
    assert(p.stream && opens == 4 && !SDL_AudioStreamDevicePaused(p.stream));
    fom_audio_set_ready(0);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);

    // A device that really fails keeps the 10-second wait between attempts.
    fom_audio_set_ready(1);
    set_params(&p);
    assert(!p.stream && failures == 1);
    submit(&p, 10);
    assert(failures == 1 && p.retry_after_ns > audio_now_ns() + 9000000000ULL);
    fom_audio_set_ready(0);

    g_active_pcm = NULL;
    SDL_Quit();
    puts("audio start passed");
    return 0;
}
