/* the 3DS target's runner: the program's main, in place of the PC's
 * engine/native/runner.c. it starts the console's services, finds the game's
 * statics in the image's own symbols, opens the engine through the front end
 * (front.c), and runs the game's own main on a stack of its own.
 *
 * the game reaches its RAM by constant address. on the PC the runner maps the
 * console's 16 MB at 0x0c000000. This target allocates the boot page range
 * and the live heap/loader range within that window, leaving the unused
 * original executable range unmapped. rambase.py keeps the game's addresses
 * in the same logical window. the disc is the SD card's sa3ds/disc/, its files as on the disc, and
 * the card's image is sa3ds/card.bin. the log, sa3ds/game.log, holds what the
 * PC's runner writes to stderr */
#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>

#include "native.h"
#include "sa_engine.h"
#include "sa_3ds.h"
#include "route.h"
#include "task_profile.h"

#define ROOT "sdmc:/sa3ds"
#define LOG_PATH ROOT "/game.log"
#define DISC_ROOT ROOT "/disc"
/* the disc a CIA may carry in its RomFS, which the build puts there */
#define ROMFS_DISC "romfs:/disc"
/* the US release's English voices and text, as engine/tools/usdisc.py
 * writes them: the CIA's, else the SD card's */
#define ROMFS_US "romfs:/us"
#define US_ROOT ROOT "/us"
#define CARD_PATH ROOT "/card.bin"
/* the game's main thread's stack, as the PC's runner gives it 16 MB: the
 * game's frames are the SH-4's, and the engine's run on it too */
#define GAME_STACK_SIZE 0x00100000U
/* the exception handler's stack */
#define FAULT_STACK_SIZE 0x4000U

const char *native_disc = DISC_ROOT;
int native_target_stage = -1, native_target_act;
int native_target_character = -1;
int sa3ds_profile, sa3ds_task_profile;
struct sa_engine *native_engine;
unsigned long native_vsyncs;
static void (*vsync_function)(void);
void (*native_pace)(void);

static FILE *log_file;
extern volatile uint32_t sa_3ds_audio_peak;
/* every this many vsyncs a screenshot of the top screen goes to
 * sa3ds/shots/, where sa3ds/settings.txt gives "shots N". 0 takes none */
static unsigned long shot_every, shot_from;

/* the log on the SD card. each line goes out at once, so a fault loses none */
void native_log(const char *format, ...)
{
    va_list args;

    if (!log_file) {
        return;
    }
    va_start(args, format);
    vfprintf(log_file, format, args);
    va_end(args);
    fputc('\n', log_file);
    fflush(log_file);
}

/* the shim's reports go to stderr, which the runner points at the log */
static void open_log(void)
{
    mkdir(ROOT, 0777);
    /* the shim and the adapter write to stderr, which becomes the log */
    log_file = freopen(LOG_PATH, "w", stderr);
    if (log_file) {
        setvbuf(log_file, NULL, _IOLBF, 0);
    }
}

void native_report(const char *why)
{
    fprintf(stderr, "sa1: %s after %lu vsyncs: ", why, native_vsyncs);
    native_report_state(stderr);
    fflush(stderr);
    if (log_file) {
        fsync(fileno(log_file));
    }
}

static volatile int clean_exit = 0;

static void end_run(const char *why, int status) __attribute__((noreturn));
void syBtExit(void) __attribute__((noreturn));

/* the run's end: the hooks hear of it, the front end closes, and the program
 * goes back to the homebrew menu */
static void end_run(const char *why, int status)
{
    clean_exit = 1;
    native_report(why);
    native_hook_run_end();
    if (native_play_close) {
        native_play_close();
    }
    native_log("exit %d", status);
    fflush(NULL);
    romfsExit();
    gfxExit();
    exit(status);
}

extern int loader_error_flag;

void syBtExit(void)
{
    if (loader_error_flag) {
        end_run("the game left at a disc error", 2);
    }
    end_run("the game left", 0);
}

void port_stop(const char *what, const char *name, uint32_t number)
{
    fprintf(stderr, "sa1: the game stopped: %s %s 0x%x\n", what,
            name ? name : "", (unsigned)number);
    end_run("the game stopped", 2);
}

/* the top screen as a 400 by 240 BMP. the framebuffer is RGB8, its bytes
 * blue, green and red, by columns of 240 from the screen's bottom up, as the
 * screen is turned a quarter: so a BMP's rows, from the bottom, are the
 * framebuffer's rows */
void sa3ds_screenshot(void)
{
    static const uint8_t head[54] = {
        'B', 'M', 0x36, 0x65, 0x04, 0, 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0,
        0x90, 0x01, 0, 0, 0xf0, 0, 0, 0, 1, 0, 24, 0, 0, 0, 0, 0,
        0, 0x65, 0x04, 0, 0x13, 0x0b, 0, 0, 0x13, 0x0b, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0};
    static uint8_t row[400 * 3];
    char path[64];
    u16 w, h;
    const u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
    FILE *out;

    if (!fb || w != 240 || h != 400) {
        return;
    }
    mkdir(ROOT "/shots", 0777);
    snprintf(path, sizeof path, ROOT "/shots/%06lu.bmp", native_vsyncs);
    if (!(out = fopen(path, "wb"))) {
        return;
    }
    fwrite(head, 1, sizeof head, out);
    for (int r = 0; r < 240; r++) {
        for (int x = 0; x < 400; x++) {
            memcpy(&row[x * 3], &fb[(x * 240 + r) * 3], 3);
        }
        fwrite(row, 1, sizeof row, out);
    }
    fclose(out);
    /* and the bottom screen, 320 by 240, as its own BMP beside it, where its
     * framebuffer holds the same bytes */
    {
        static const uint8_t bottom_head[54] = {
            'B', 'M', 0x36, 0x84, 0x03, 0, 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0,
            0x40, 0x01, 0, 0, 0xf0, 0, 0, 0, 1, 0, 24, 0, 0, 0, 0, 0,
            0, 0x84, 0x03, 0, 0x13, 0x0b, 0, 0, 0x13, 0x0b, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0};
        const u8 *bfb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &w, &h);

        if (bfb && w == 240 && h == 320 && gfxGetScreenFormat(GFX_BOTTOM) == GSP_BGR8_OES) {
            snprintf(path, sizeof path, ROOT "/shots/%06lu-bottom.bmp", native_vsyncs);
            if ((out = fopen(path, "wb")) != NULL) {
                fwrite(bottom_head, 1, sizeof bottom_head, out);
                for (int r = 0; r < 240; r++) {
                    for (int x = 0; x < 320; x++) {
                        memcpy(&row[x * 3], &bfb[(x * 240 + r) * 3], 3);
                    }
                    fwrite(row, 1, 320 * 3, out);
                }
                fclose(out);
            }
        }
    }
    sa_3ds_snapshot_info info;

    if (sa_3ds_snapshot(native_engine, &info)) {
        snprintf(path, sizeof path, ROOT "/shots/%06lu.txt", native_vsyncs);
        if ((out = fopen(path, "wb")) != NULL) {
            uint32_t game = native_fpu_host();

            fprintf(out, "vsync %lu\ntick %lu\nstep %lu\npictures %lu\nvertices %lu\n"
                         "batches %lu\nvertices_hash %08lx\ngeometry_dropped_batches %lu\nview",
                    native_vsyncs, (unsigned long)info.tick, (unsigned long)info.step,
                    (unsigned long)info.pictures, (unsigned long)info.vertices,
                    (unsigned long)info.batches, (unsigned long)info.vertices_hash,
                    (unsigned long)info.geometry_dropped_batches);
            for (int i = 0; i < 12; i++) {
                fprintf(out, " %.9g", (double)info.view[i]);
            }
            fprintf(out, "\nproject");
            for (int i = 0; i < 4; i++) {
                fprintf(out, " %.9g", (double)info.project[i]);
            }
            fprintf(out, "\n");
            fclose(out);
            native_fpu_game(game);
        }
    }
}

/* frame.c's waits call it: the front end paces it to the console's 59.94 Hz */
void native_vsync(void)
{
    native_vsyncs++;
    if (native_pace) {
        native_pace();
    }
    if (vsync_function) {
        vsync_function();
    }
    if (native_vsyncs % 600 == 0) {
        struct mallinfo m = mallinfo();

        native_report("at ten seconds");
        native_log("sa3ds: heap %lu of %lu bytes in use, %lu at the most (the heap's "
                   "reach), %lu bytes of linear memory free of %lu",
                   (unsigned long)m.uordblks, (unsigned long)envGetHeapSize(),
                   (unsigned long)m.arena, (unsigned long)linearSpaceFree(),
                   (unsigned long)envGetLinearHeapSize());
        {
            extern void sa3ds_heapwatch_report(void) __attribute__((weak));

            if (sa3ds_heapwatch_report && native_vsyncs == 1200) {
                sa3ds_heapwatch_report();
            }
            extern uint32_t sa3ds_scene_peaks[5];
            native_log("sa3ds: a picture's most: %lu vertices, %lu with its blend list, %lu blend "
                       "triangles, %lu batches, %lu triangles",
                       (unsigned long)sa3ds_scene_peaks[0], (unsigned long)sa3ds_scene_peaks[1],
                       (unsigned long)sa3ds_scene_peaks[2], (unsigned long)sa3ds_scene_peaks[3],
                       (unsigned long)sa3ds_scene_peaks[4]);
            memset(sa3ds_scene_peaks, 0, sizeof sa3ds_scene_peaks);
            sa1_names_report();
            extern void sa3ds_resident_counts(uint64_t out[4]);
            uint64_t resident[4];

            sa3ds_resident_counts(resident);
            {
                extern void sa3ds_resident_sizes(sa_engine *engine, uint32_t out[2]);
                uint32_t sizes[2];

                sa3ds_resident_sizes(native_engine, sizes);
                native_log("sa3ds: %lu resident entries, %lu bytes of heap for them",
                           (unsigned long)sizes[0], (unsigned long)sizes[1]);
            }
            native_log("sa3ds: resident draws %.1f a vsync, %llu corners uploaded, %llu draws "
                       "placed as the area couldn't take them, a picture's span at most %llu",
                       resident[0] / 600.0, (unsigned long long)resident[1],
                       (unsigned long long)resident[2], (unsigned long long)resident[3]);
            extern uint32_t sa3ds_arena_most;
            native_log("sa3ds: a picture's arena held at most %lu bytes of %lu",
                       (unsigned long)sa3ds_arena_most, (unsigned long)SA_3DS_ARENA);
        }
        extern uint64_t sa3ds_ticks_give, sa3ds_ticks_render, sa3ds_ticks_wait,
            sa3ds_ticks_all;
        double ms = 1000.0 / SYSCLOCK_ARM11 / 600.0;

        /* where the drawing's thread draws, its time is its own core's, and
         * the game's thread's waits for it count among the waits */
        extern int sa3ds_drawing_thread;
        uint64_t drawn_here = sa3ds_drawing_thread ? 0 : sa3ds_ticks_give;
        uint64_t spent = drawn_here + sa3ds_ticks_wait;

        native_log("sa3ds: a vsync's %.2f ms: the game %.2f, records and scene "
                   "%.2f, the GPU's submission %.2f, waiting %.2f%s",
                   sa3ds_ticks_all * ms,
                   (sa3ds_ticks_all > spent ? sa3ds_ticks_all - spent : 0) * ms,
                   (sa3ds_ticks_give - sa3ds_ticks_render) * ms,
                   sa3ds_ticks_render * ms, sa3ds_ticks_wait * ms,
                   sa3ds_drawing_thread ? " (the drawing on its own core)" : "");
        if (sa3ds_profile) {
            /* the GPU's submission by part (backend.cpp) */
            extern uint64_t sa3ds_ticks_begin, sa3ds_ticks_parts[5], sa3ds_ticks_meshes;
            extern uint64_t sa3ds_ticks_capture[4], sa3ds_ticks_model_parts[12];

            native_log("sa3ds: a model's capture: state and matrix %.2f (state %.2f, palettes "
                       "%.2f), part %.2f, the draw %.2f, shape %.2f; %.1f models a vsync, %.1f "
                       "by palette",
                       sa3ds_ticks_model_parts[0] * ms, sa3ds_ticks_model_parts[4] * ms,
                       sa3ds_ticks_model_parts[5] * ms, sa3ds_ticks_model_parts[1] * ms,
                       sa3ds_ticks_model_parts[2] * ms, sa3ds_ticks_model_parts[3] * ms,
                       sa3ds_ticks_model_parts[6] / 600.0, sa3ds_ticks_model_parts[7] / 600.0);
            native_log("sa3ds: a model's draw: mesh %.2f, materials %.2f (%.1f a vsync), list and "
                       "shade %.2f",
                       sa3ds_ticks_model_parts[8] * ms, sa3ds_ticks_model_parts[9] * ms,
                       sa3ds_ticks_model_parts[11] / 600.0, sa3ds_ticks_model_parts[10] * ms);
            memset(sa3ds_ticks_model_parts, 0, sizeof sa3ds_ticks_model_parts);

            extern uint32_t sa3ds_palette_versions;

            native_log("sa3ds: the game's capture: models %.2f, of which their hashes %.2f; "
                       "sprites %.2f; triangles %.2f; %lu new palettes",
                       sa3ds_ticks_capture[0] * ms, sa3ds_ticks_capture[1] * ms,
                       sa3ds_ticks_capture[2] * ms, sa3ds_ticks_capture[3] * ms,
                       (unsigned long)sa3ds_palette_versions);
            sa3ds_palette_versions = 0;
            memset(sa3ds_ticks_capture, 0, sizeof sa3ds_ticks_capture);

            native_log("sa3ds: of which the meshes' points %.2f; C3D_FrameBegin %.2f, the scene's "
                       "end %.2f, placing the corners %.2f, flushing them %.2f, the batches %.2f, "
                       "C3D_FrameEnd %.2f",
                       sa3ds_ticks_meshes * ms, sa3ds_ticks_begin * ms, sa3ds_ticks_parts[0] * ms,
                       sa3ds_ticks_parts[1] * ms, sa3ds_ticks_parts[2] * ms,
                       sa3ds_ticks_parts[3] * ms, sa3ds_ticks_parts[4] * ms);
            extern void sa3ds_reuse(uint64_t *worked, uint64_t *reused);
            uint64_t worked = 0, reused = 0;

            sa3ds_reuse(&worked, &reused);
            native_log("sa3ds: the meshes' points %.0f%% taken again from the picture before, "
                       "%llu placed anew",
                       worked + reused ? 100.0 * reused / (worked + reused) : 0.0,
                       (unsigned long long)worked);
            sa3ds_ticks_begin = 0;
            sa3ds_ticks_meshes = 0;
            memset(sa3ds_ticks_parts, 0, sizeof sa3ds_ticks_parts);
        }
        {
            extern float sa3ds_cmdbuf_peak(uint32_t *dropped);
            uint32_t dropped = 0;
            float peak = sa3ds_cmdbuf_peak(&dropped);

            extern void sa3ds_batch_counts(uint64_t out[5]);
            uint64_t counts[5];

            extern void sa3ds_unsent(uint32_t *triangles, uint32_t *views, uint32_t *uv_out,
                                     uint32_t *moved);
            uint32_t unsent = 0, views = 0, uv_out = 0, moved = 0;

            sa3ds_unsent(&unsent, &views, &uv_out, &moved);
            native_log("sa3ds: the GPU's command buffer at most %d%% full, %lu batches dropped, "
                       "%lu triangles and %lu views it can't take left out, %lu triangles "
                       "for their texture's places, %lu with them moved back",
                       (int)(peak * 100.0F), (unsigned long)dropped, (unsigned long)unsent,
                       (unsigned long)views, (unsigned long)uv_out, (unsigned long)moved);
            uint32_t overflow_pictures, overflow_batches, corner_limit;

            sa3ds_geometry_overflow(&overflow_pictures, &overflow_batches, &corner_limit);
            native_log("sa3ds: geometry overflow: %lu pictures, %lu batches skipped, "
                       "%lu corner limit", (unsigned long)overflow_pictures,
                       (unsigned long)overflow_batches, (unsigned long)corner_limit);
            sa3ds_batch_counts(counts);
            native_log("sa3ds: draws %llu, textures bound %llu, combiners %llu, blends %llu, "
                       "depths %llu",
                       (unsigned long long)counts[0], (unsigned long long)counts[1],
                       (unsigned long long)counts[2], (unsigned long long)counts[3],
                       (unsigned long long)counts[4]);
        }
        {
            extern volatile uint64_t sa3ds_ticks_audio;
            extern uint64_t sa3ds_mix_frames, sa3ds_mix_voices, sa3ds_mix_steps;
            extern uint32_t sa3ds_underruns(void);

            native_log("sa3ds: the sound's mixing took %.1f%% of a core: %llu frames, %.1f voices "
                       "and %.0f DSP steps a frame, %lu times it ran dry",
                       sa3ds_ticks_all ? 100.0 * (double)sa3ds_ticks_audio / (double)sa3ds_ticks_all
                                       : 0.0,
                       (unsigned long long)sa3ds_mix_frames,
                       sa3ds_mix_frames ? (double)sa3ds_mix_voices / (double)sa3ds_mix_frames : 0.0,
                       sa3ds_mix_frames ? (double)sa3ds_mix_steps / (double)sa3ds_mix_frames : 0.0,
                       (unsigned long)sa3ds_underruns());
            sa3ds_ticks_audio = 0;
            sa3ds_mix_frames = sa3ds_mix_voices = sa3ds_mix_steps = 0;
        }
        {
            /* what loaded among the vsyncs of these ten seconds */
            extern void sa3ds_load_report(const char *what, uint64_t span);

            sa3ds_load_report("loads among the vsyncs of", sa3ds_ticks_all);
        }
        sa3ds_ticks_give = sa3ds_ticks_render = sa3ds_ticks_wait = 0;
        sa3ds_ticks_all = 0;
        native_log("sa3ds: the sound's loudest sample %lu",
                   (unsigned long)sa_3ds_audio_peak);
        sa_3ds_audio_peak = 0;
    }
    if (sa3ds_task_profile && native_vsyncs >= sa3ds_task_profile_until) {
        sa3ds_profile_task_report();
    }
    if (shot_every && native_vsyncs >= shot_from && native_vsyncs % shot_every == 0) {
        sa3ds_screenshot();
    }
}

void njSetVSyncFunction(void (*function)(void))
{
    vsync_function = function;
}

/* The native executable replaces 1ST_READ.BIN's original code and data.
 * Only the boot structures and the live task heap/loader areas need fixed
 * RAM. overlays.py derives the upper range from the memory contract and
 * every program it places in RAM; the linker also includes heap_arena. */
extern char __game_ram[], __game_ram_low_end[];
extern char __game_ram_high_start[], __game_ram_end[];

static int ram_contains(uintptr_t from, size_t size, uintptr_t start,
                        uintptr_t end)
{
    return from >= start && from <= end && size <= end - from;
}

void native_map(void *at, size_t size, const char *what)
{
    uintptr_t from = (uintptr_t)at;

    if (!ram_contains(from, size, (uintptr_t)__game_ram,
                      (uintptr_t)__game_ram_low_end) &&
        !ram_contains(from, size, (uintptr_t)__game_ram_high_start,
                      (uintptr_t)__game_ram_end)) {
        fprintf(stderr, "sa1: can't map %s at %p\n", what, at);
        end_run("stopped", 2);
    }
    memset(at, 0, size);
}

/* the devices' registers, which rambase.py points the game's casts into */
char sa3ds_devices[0x100000] __attribute__((aligned(32)));
/* the store queues' area: 256 KB that a mask of 18 bits keeps a write in,
 * and a page past it for the 32 bytes a write takes past its address */
char sa3ds_store_queue[0x41000] __attribute__((aligned(0x40000)));

/* refs.py --check's narrowing has nothing to narrow on a 32-bit target */
uint32_t native_narrow(void *pointer)
{
    return (uint32_t)(uintptr_t)pointer;
}

/* syCacheICI's function, which rambase.py has the game call plainly: the
 * ARM11 holds no line of the game's code that a program's read makes stale,
 * since no program's code is read from the disc */
void syCacheICI_P2_(void)
{
}

/* Shinobi's interrupt mask, which the SH-4 keeps in SR: a word here, since the
 * game only saves and restores it around a critical section */
static int interrupt_mask;

void _builtin_set_imask(int mask)
{
    interrupt_mask = mask;
}

int _builtin_get_imask(void)
{
    return interrupt_mask;
}

/* a fault: the log names where and what, and the program ends */
static const char *fault_kind(ERRF_ExceptionType type)
{
    switch (type) {
    case ERRF_EXCEPTION_PREFETCH_ABORT:
        return "prefetch abort";
    case ERRF_EXCEPTION_DATA_ABORT:
        return "data abort";
    case ERRF_EXCEPTION_UNDEFINED:
        return "undefined instruction";
    case ERRF_EXCEPTION_VFP:
        return "VFP";
    default:
        return "exception";
    }
}

static void fault_hex(char *dst, uint32_t v)
{
    static const char hex[] = "0123456789abcdef";

    for (int i = 7; i >= 0; i--) {
        dst[i] = hex[v & 15];
        v >>= 4;
    }
}

static void fault_write_str(int fd, const char *s)
{
    size_t len = 0;

    while (s[len] != '\0') {
        len++;
    }
    if (len > 0) {
        (void)write(fd, s, len);
    }
}

static void fault(ERRF_ExceptionInfo *info, CpuRegisters *regs)
{
    /* Lock-free raw write()+fsync() so faults never deadlock on newlib stdio
     * locks held by another thread and always commit to SDMC before exit. */
    int fd = log_file ? fileno(log_file) : -1;

    if (fd >= 0) {
        char buf[160];
        const char *kind = fault_kind(info->type);

        fault_write_str(fd, "sa1: ");
        fault_write_str(fd, kind);
        memcpy(buf, " at pc 00000000, address 00000000, lr 00000000, sp 00000000\n", 60);
        fault_hex(buf + 7, regs->pc);
        fault_hex(buf + 25, info->far);
        fault_hex(buf + 38, regs->lr);
        fault_hex(buf + 51, regs->sp);
        (void)write(fd, buf, 60);
        for (int i = 0; i < 13; i++) {
            char rbuf[20];
            int p = 0;

            rbuf[p++] = ' ';
            rbuf[p++] = ' ';
            rbuf[p++] = 'r';
            if (i >= 10) {
                rbuf[p++] = '1';
                rbuf[p++] = (char)('0' + (i - 10));
            } else {
                rbuf[p++] = (char)('0' + i);
            }
            rbuf[p++] = ' ';
            fault_hex(rbuf + p, regs->r[i]);
            p += 8;
            rbuf[p++] = '\n';
            (void)write(fd, rbuf, (size_t)p);
        }
        fsync(fd);
    }
    svcExitProcess();
}

static void catch_faults(void)
{
    static u8 stack[FAULT_STACK_SIZE] __attribute__((aligned(8)));

    threadOnException(fault, stack + sizeof stack,
                      WRITE_DATA_TO_HANDLER_STACK);
}

void sa3ds_catch_thread_faults(void)
{
    static u8 draw_stack[FAULT_STACK_SIZE] __attribute__((aligned(8)));

    threadOnException(fault, draw_stack + sizeof draw_stack,
                      WRITE_DATA_TO_HANDLER_STACK);
}

/* Raw-POSIX zero-malloc diagnostic writer so OOM / abort / unexpected exits
 * always leave an exact reason, caller LR, and heap stats in game.log. */
void sa3ds_log_abort_note(const char *tag, uint32_t lr)
{
    int fd = log_file ? fileno(log_file) : -1;

    if (fd < 0) {
        return;
    }
    struct mallinfo m = mallinfo();
    char line[128];
    int p = 0;

    fault_write_str(fd, tag ? tag : "sa3ds: abort");
    memcpy(line + p, " lr=", 4); p += 4;
    fault_hex(line + p, lr); p += 8;
    memcpy(line + p, " heap=", 6); p += 6;
    fault_hex(line + p, (uint32_t)m.uordblks); p += 8;
    line[p++] = '/';
    fault_hex(line + p, (uint32_t)m.arena); p += 8;
    line[p++] = '/';
    fault_hex(line + p, (uint32_t)envGetHeapSize()); p += 8;
    memcpy(line + p, " linfree=", 9); p += 9;
    fault_hex(line + p, (uint32_t)linearSpaceFree()); p += 8;
    line[p++] = '\n';
    (void)write(fd, line, (size_t)p);
    fsync(fd);
}

static void on_unexpected_exit(void)
{
    if (!clean_exit) {
        sa3ds_log_abort_note("sa3ds: unexpected exit",
                             (uint32_t)(uintptr_t)__builtin_return_address(0));
    }
}

/* a message on the bottom screen for a run that can't start, until START */
/* set where the console gave the game too little memory to run, with the
 * memory its resource limit grants, and how much of it the image left */
static int short_of_memory;
static u32 granted, granted_free;

static void refuse(const char *words) __attribute__((noreturn));
static void refuse(const char *words)
{
    native_log("sa1: %s", words);
    consoleInit(GFX_BOTTOM, NULL);
    printf("Sonic Adventure 3DS\n\n%s\n\nPress START to leave.\n", words);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    romfsExit();
    gfxExit();
    exit(2);
}

static void find_statics(void)
{
    char words[320];
    const char *lacking;
    int unread = native_read_symbols();

    if (unread) {
        refuse("can't read the image's own symbols, romfs:/symbols.bin: "
               "build the .3dsx with make 3ds, which writes them");
    }
    if ((lacking = sa1_statics_find())) {
        snprintf(words, sizeof words,
                 "the image's symbols hold no object named %s", lacking);
        refuse(words);
    }
}

/* the run's start, from sa3ds/settings.txt where it gives one: a line
 * "stage N" and "act N" begin that act as the opening ends */
static void read_settings(void)
{
    struct stat st, prev_st;
    if (stat(ROOT "/settings.txt", &st) != 0 &&
        stat(ROOT "/settings.txt.sa3ds-prev", &prev_st) == 0 && prev_st.st_size > 0) {
        rename(ROOT "/settings.txt.sa3ds-prev", ROOT "/settings.txt");
    }
    FILE *in = fopen(ROOT "/settings.txt", "r");
    char line[128], keys[96];
    int route = 0;

    if (!in) {
        return;
    }
    while (fgets(line, sizeof line, in)) {
        int n;

        if (sscanf(line, "stage %d", &n) == 1) {
            native_target_stage = n;
        } else if (sscanf(line, "act %d", &n) == 1) {
            native_target_act = n;
        } else if (sscanf(line, "character %d", &n) == 1) {
            /* the stage jump's character: 0 Sonic, 2 Tails, 3 Knuckles,
             * 5 Amy, 6 Gamma, 7 Big */
            native_target_character = n;
        } else if (sscanf(line, "shots %d", &n) == 1 && n > 0) {
            int from = 0;

            shot_every = (unsigned long)n;
            /* "shots N FROM" starts at vsync FROM */
            if (sscanf(line, "shots %*d %d", &from) == 1 && from > 0) {
                shot_from = (unsigned long)from;
            }
        } else if (sscanf(line, "fps %d", &n) == 1) {
            extern int sa3ds_fps;

            sa3ds_fps = n == 60 ? 60 : 30;
        } else if (sscanf(line, "meshonce %d", &n) == 1) {
            extern int sa3ds_mesh_once_keep;

            sa3ds_mesh_once_keep = n;
        } else if (sscanf(line, "movies %d", &n) == 1) {
            extern int sa3ds_skip_movies;

            sa3ds_skip_movies = n == 0;
        } else if (sscanf(line, "corners %d", &n) == 1) {
            extern int sa3ds_corner_limit;

            sa3ds_corner_limit = n;
        } else if (sscanf(line, "batchsort %d", &n) == 1) {
            extern int sa3ds_batch_sort;

            sa3ds_batch_sort = n != 0;
        } else if (sscanf(line, "resident %d", &n) == 1) {
            extern int sa3ds_resident;

            sa3ds_resident = n != 0;
        } else if (strncmp(line, "hud bottom", 10) == 0) {
            extern int sa3ds_hud_bottom;

            sa3ds_hud_bottom = 1;
        } else if (strncmp(line, "hud top", 7) == 0) {
            extern int sa3ds_hud_bottom;

            sa3ds_hud_bottom = 0;
        } else if (sscanf(line, "gardentab %d", &n) == 1) {
            extern void sa3ds_garden_tab(int tab);

            sa3ds_garden_tab(n);
        } else if (sscanf(line, "hudscale %d", &n) == 1) {
            extern int sa3ds_hud_scale;

            sa3ds_hud_scale = n < 30 ? 30 : n > 100 ? 100 : n;
        } else if (sscanf(line, "aa %d", &n) == 1) {
            extern int sa3ds_antialias;

            sa3ds_antialias = n != 0;
        } else if (sscanf(line, "profile %d", &n) == 1) {
            sa3ds_profile = n != 0;
        } else if (sscanf(line, "taskprofile %d", &n) == 1) {
            unsigned long from, until;

            sa3ds_task_profile = n != 0;
            if (sscanf(line, "taskprofile %*d %lu %lu", &from, &until) == 2 &&
                from < until && until <= UINT32_MAX) {
                sa3ds_task_profile_from = from;
                sa3ds_task_profile_until = until;
            }
        } else if (sscanf(line, "thread %d", &n) == 1) {
            extern int sa3ds_drawing_thread;

            sa3ds_drawing_thread = n != 0;
        } else if (sscanf(line, "route %d", &n) == 1) {
            route = n != 0;
        } else if (sscanf(line, "voices %95s", keys) == 1) {
            /* "voices japanese" plays the disc's own, where the US
             * release's English voices lie beside it */
            native_voices_english = strcmp(keys, "japanese") != 0;
        } else if (sscanf(line, "text %95s", keys) == 1) {
            /* "text japanese" shows the disc's own, where the US release's
             * English text lies beside it */
            native_text_english = strcmp(keys, "japanese") != 0;
        } else if (sscanf(line, "keyclock %95s", keys) == 1) {
            /* "keyclock frames" plays a script of keys by the game's frames,
             * each its interval's vsyncs, in place of the vsyncs as they
             * pass: a late frame then moves no later line (native.h) */
            native_keys_by_frame = strcmp(keys, "frames") == 0;
        } else if (sscanf(line, "keys %95s", keys) == 1) {
            /* a script of keys, as the PC's --keys plays one: the pad's
             * record from it in place of the console's buttons */
            native_keys_open(keys);
        }
    }
    fclose(in);
    if (route && native_scripted) {
        extern int sa3ds_drawing_thread, sa3ds_fps;

        sa3ds_drawing_thread = 0;
        sa3ds_fps = 30;
        sa3ds_route_start();
    }
}

int main(int argc, char **argv)
{
    FILE *first;
    void *stack;
    Result romfs;

    (void)argc;
    (void)argv;
    /* the New 3DS's 804 MHz and its L2 cache, where the console has them */
    osSetSpeedupEnable(true);
    gfxInitDefault();
    romfs = romfsInit();
    open_log();
    native_log("sa3ds: start, romfs %08lx, %lu MB of application memory",
               (unsigned long)romfs,
               (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) >> 20));
    catch_faults();
    atexit(on_unexpected_exit);
    native_log("sa3ds: fixed RAM %lu bytes, %08lx..%08lx and %08lx..%08lx",
               (unsigned long)((uintptr_t)__game_ram_low_end - (uintptr_t)__game_ram +
                               (uintptr_t)__game_ram_end - (uintptr_t)__game_ram_high_start),
               (unsigned long)(uintptr_t)__game_ram,
               (unsigned long)(uintptr_t)__game_ram_low_end,
               (unsigned long)(uintptr_t)__game_ram_high_start,
               (unsigned long)(uintptr_t)__game_ram_end);
    if (short_of_memory) {
        char words[480];

        snprintf(words, sizeof words,
                 "The console gave the game %lu MB of memory, where it needs "
                 "the New 3DS's 124 MB mode.\n\nMemory type %lu, "
                 "application region %lu MB, %lu MB past the image.\n\n"
                 "Turn the console off and on, then start the game from the "
                 "HOME Menu. If this stays, please send a photo of this "
                 "screen.",
                 (unsigned long)(granted >> 20),
                 (unsigned long)*(volatile u32 *)0x1FF80030,
                 (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) >> 20),
                 (unsigned long)(granted_free >> 20));
        refuse(words);
    }
    read_settings();
    native_log("sa3ds: detailed timing %s", sa3ds_profile ? "on" : "off");
    {
        extern u32 __ctru_heap_size, __ctru_linear_heap_size;
        native_log("sa3ds: startup heap %lu bytes, linear %lu bytes",
                   (unsigned long)__ctru_heap_size, (unsigned long)__ctru_linear_heap_size);
    }
    /* a CIA that carries the disc in its RomFS reads it there; else the
     * disc lies on the SD card */
    native_disc = ROMFS_DISC;
    if (!(first = native_disc_file("1ST_READ.BIN"))) {
        native_disc = DISC_ROOT;
        first = native_disc_file("1ST_READ.BIN");
    }
    if (!first) {
        refuse("no disc at sdmc:/sa3ds/disc: copy the disc's files there, "
               "1ST_READ.BIN and SONICADV/ among them");
    }
    {
        struct stat us;

        native_disc_extra = strcmp(native_disc, ROMFS_DISC) == 0 ? ROMFS_US : US_ROOT;
        if (stat(native_disc_extra, &us) != 0) {
            native_disc_extra = NULL;
        }
    }
    native_log("sa3ds: the disc at %s", native_disc);
    fclose(first);
    native_card_open(CARD_PATH);
    native_threads_reserve();
    find_statics();
    if (native_play_open) {
        native_play_open(native_disc, 0);
    }
    native_fpu_start();
    native_asm_init();
    native_programs_keep();
    stack = memalign(16, GAME_STACK_SIZE);
    if (!stack) {
        refuse("no memory for the game's stack");
    }
    native_log("sa3ds: the game's main");
    native_run_main(stack, GAME_STACK_SIZE);
    native_report("main returned");
    end_run("main returned", 1);
}

/* the disc's sums, which the PC holds a disc to: the 3DS reads its disc from
 * the SD card, where summing a gigabyte would take minutes, so the table is
 * empty and native_disc_differs passes any disc */
const struct native_disc_sum native_disc_sums[1] = {{NULL, NULL}};
const int native_disc_sum_count = 0;

/* libctru's split of the application's memory past the image: it keeps 32
 * MB of linear memory for the GPU by default, where this program's textures,
 * vertices, framebuffers and sound lie, and gives the rest to the heap,
 * which SA1's client reads the disc's texture files into. this is the least
 * linear heap: __system_allocateHeaps gives it all but HEAP_KEPT */
u32 __ctru_linear_heap_size = 12U << 20;

/* the memory the game needs past its image, heap and linear: under it the
 * console has started the game in a smaller mode */
#define HEAP_NEEDED (40U << 20)

/* the heap a stage keeps past the linear heap: the rest of the 124 MB goes
 * to the linear heap, the textures'. 12 MB left Station Square's road and
 * walls without textures, as the linear heap ran out under them, where the
 * heap held 27 MB in use of 61 MB */
#define HEAP_KEPT (48U << 20)

/* an Old 3DS's split of its 64 MB (__system_allocateHeaps) */
/* 7 MB: with VRAM-first static textures and 65536 resident corners (1.75 MB),
 * 7 MB linear keeps ~0.9-1.0 MB free while reclaiming +2 MB straight to the
 * Old 3DS main heap (25.27 MB -> 27.37 MB) to eliminate stage-load OOMs. */
#define OLD_LINEAR (7U << 20)
#define OLD_HEAP_LEAST (24U << 20)

/* libctru's, which this takes the place of: the heap and the linear heap
 * from the application's memory past the image. libctru's stops the program
 * where there is less than the linear heap asks, before main can say why. a
 * New 3DS sometimes starts a title asking for 124 MB in the Old 3DS's 64 MB,
 * which leaves the image some 11 MB. this then takes a small linear heap, and
 * main tells the player to restart the console */
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap;
extern char *fake_heap_start, *fake_heap_end;
void mappableInit(u32 address_min, u32 address_max);

/* Keep owner-file pointers at their original addresses. The two mapped
 * ranges are page aligned by overlays.py; the rest of the logical 16 MiB
 * window needs no physical memory. This runs before the ordinary heap. */
static int allocate_game_ram(u32 start, u32 end, u32 *free)
{
    u32 at = 0, size = end - start;

    if (*free < size ||
        R_FAILED(svcControlMemory(&at, start, 0, size, MEMOP_ALLOC,
                                  MEMPERM_READ | MEMPERM_WRITE))) {
        return 0;
    }
    memset((void *)start, 0, size);
    *free -= size;
    return 1;
}

void __system_allocateHeaps(void)
{
    Handle limits = 0;
    s64 most = 0, used = 0;
    ResourceLimitType kind = RESLIMIT_COMMIT;
    u32 free, at = 0;

    if (R_FAILED(svcGetResourceLimit(&limits, CUR_PROCESS_HANDLE))) {
        svcBreak(USERBREAK_PANIC);
    }
    svcGetResourceLimitLimitValues(&most, limits, &kind, 1);
    svcGetResourceLimitCurrentValues(&used, limits, &kind, 1);
    svcCloseHandle(limits);
    free = (u32)(most - used) & ~0xfffU;
    granted = (u32)most;
    granted_free = free;
    /* the game's RAM first, at its own address in the heap's region: where
     * it can't be had, main tells the player, and nothing reads it */
    if (!allocate_game_ram((u32)__game_ram, (u32)__game_ram_low_end, &free) ||
        !allocate_game_ram((u32)__game_ram_high_start, (u32)__game_ram_end, &free)) {
        short_of_memory = 1;
    }
    if (free < __ctru_linear_heap_size + HEAP_NEEDED) {
        /* an Old 3DS's 64 MB: the GPU takes OLD_LINEAR, and the heap the
         * rest, which must hold OLD_HEAP_LEAST. the stages' heaps reached
         * at most 25.4 MB (Ice Cap, Azahar), and the linear heap held some
         * 7 MB with the Old 3DS's command and corner buffers */
        if (free >= OLD_LINEAR + OLD_HEAP_LEAST) {
            __ctru_linear_heap_size = OLD_LINEAR;
        } else {
            short_of_memory = 1;
            __ctru_linear_heap_size = (free / 2) & ~0xfffU;
        }
    } else if (free > __ctru_linear_heap_size + HEAP_KEPT) {
        __ctru_linear_heap_size = (free - HEAP_KEPT) & ~0xfffU;
    }
    __ctru_heap_size = free - __ctru_linear_heap_size;
    __ctru_heap = OS_HEAP_AREA_BEGIN;
    if (R_FAILED(svcControlMemory(&at, __ctru_heap, 0, __ctru_heap_size,
                                  MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)) ||
        R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0,
                                  __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR,
                                  MEMPERM_READ | MEMPERM_WRITE))) {
        svcBreak(USERBREAK_PANIC);
    }
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
