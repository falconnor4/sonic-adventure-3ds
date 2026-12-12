/* Paused route learning through the emulated pad, with no desktop input.
 * Pauses are outside performance measurement: export the accepted commands
 * as a normal keys script and replay with route learning disabled. */
#include <stdio.h>
#include <string.h>
#include <3ds.h>
#include <citro3d.h>
#include "native.h"
#include "route.h"
#define ROOT "sdmc:/sa3ds"
volatile int sa3ds_route_paused;
extern struct sa_engine *native_engine;
void syBtExit(void) __attribute__((noreturn));

static void vector(FILE *out, const float *p, unsigned int n)
{
    fputc('[', out);
    for (unsigned int i = 0; i < n; i++) {
        uint32_t bits;

        if (i) fputc(',', out);
        memcpy(&bits, p + i, sizeof bits);
        if ((bits & 0x7fffffffU) >= 0x7f800000U) fputs("null", out);
        else fprintf(out, "%.9g", (double)p[i]);
    }
    fputc(']', out);
}

static int more(char *line, uint32_t bytes)
{
    static unsigned long sequence, until;
    static int pending;
    uint32_t game;

    if (pending) {
        pending = 0;
        snprintf(line, bytes, "%lu 0 0 0", until);
        return 1;
    }
    sa3ds_route_paused = 1;
    game = native_fpu_host();
    if (native_engine) C3D_FrameSync();
    sa3ds_screenshot();
    struct native_route_observation state;
    FILE *out = fopen(ROOT "/route-state.tmp", "w");

    sa1_route_observe(&state);
    if (out) {
        /* vsync is the clock the script plays by, which commands chain on;
         * shot is the screenshot's name, the vsyncs as they passed */
        fprintf(out, "{\"vsync\":%lu,\"shot\":%lu,\"sequence\":%lu,\"alive\":%d,"
                     "\"game_mode\":%d,\"stage\":%d,\"act\":%d,\"character\":%d,\"mode\":%d,"
                     "\"flags\":%lu,\"position\":", native_keys_clock(), native_vsyncs, sequence,
                state.alive, state.game_mode, state.stage, state.act, state.character, state.mode,
                (unsigned long)state.flags);
        vector(out, state.position, 3);
        fputs(",\"view\":", out);
        vector(out, state.view, 16);
        fputs("}\n", out);
        fclose(out);
        remove(ROOT "/route-state.json");
        rename(ROOT "/route-state.tmp", ROOT "/route-state.json");
    }
    while (aptMainLoop()) {
        FILE *in = fopen(ROOT "/route-command.txt", "r");
        unsigned long next, frames;
        unsigned int held;
        int x, y, got = 0;

        if (in) {
            got = fscanf(in, "%lu %lu %x %d %d", &next, &frames, &held, &x, &y);
            fclose(in);
        }
        if (got == 5 && next == sequence + 1 && frames >= 1 && frames <= 600 &&
            held <= 0xffffU && x >= -128 && x <= 127 && y >= -128 && y <= 127) {
            sequence = next;
            until = native_keys_clock() + frames;
            pending = 1;
            remove(ROOT "/route-command.txt");
            snprintf(line, bytes, "%lu %x %d %d", native_keys_clock(), held, x, y);
            sa3ds_route_paused = 0;
            native_fpu_game(game);
            return 1;
        }
        svcSleepThread(50000000LL);
    }
    native_fpu_game(game);
    syBtExit();
}

void sa3ds_route_start(void)
{
    remove(ROOT "/route-state.json");
    remove(ROOT "/route-command.txt");
    native_keys_more = more;
}
