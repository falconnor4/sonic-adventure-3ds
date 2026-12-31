/* the 3DS backend: the engine's services on a New 3DS. the runtime's core
 * keeps the events, arenas and handles; this file answers the rest: the
 * clock, the pad, storage on the SD card, resources and pictures.
 *
 * a picture goes through the PC's scene (engine/pc/scene.cpp), which lights
 * and places each of the game's points as the game would, on the CPU, and
 * sorts the blend list after the opaque. here its corners are carried into
 * clip space on the CPU too, turned to the top screen's rotation, and the
 * PICA200 draws them in batches through citro3d's texture combiner. the
 * PowerVR sorts translucent fragments per pixel, which the PICA200 can't:
 * the scene sorts the blend list by triangle instead.
 *
 * the picture is the game's 640 by 480, projected onto the top screen's 400
 * by 240. The 3DS build sets the wide window to the screen’s 5:3 */
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <new>
#include <string>
#include <vector>

#include <3ds.h>
#include <citro3d.h>

#include "load_stats.h"
#include "pvr.h"
#include "runtime.h"
#include "sa_3ds.h"
#include "save_file.h"
#include "garden_view.h"
#include "../native/vmu.h"

/* the card's mini-game for the VMU GAME tab (engine/native/card.c) */
extern "C" uint32_t native_card_game(uint8_t *out);
extern "C" int native_card_game_store(const uint8_t *image);
#include "font5x7.h"
#include "sa_pc.h"
#include "sa_sa1.h"
#include "scene.h"
#include "sound.h"
#include "texels.h"
#include "texture_commands.h"

#include "draw.v.shbin.h"
#include "lit.v.shbin.h"
#include "prelude.h"

/* the time the frame takes, which the runner logs (front.c) */
extern "C" uint64_t sa3ds_ticks_begin, sa3ds_ticks_render;
/* where a picture's drawing stands, which front.c's watchdog reports: the
 * records, the scene's end, the wait for the GPU in C3D_FrameBegin, the
 * corners' places, each screen's batches, and C3D_FrameEnd */
extern "C" volatile int sa3ds_draw_step;
volatile int sa3ds_draw_step;
extern "C" volatile int sa3ds_texture_step, sa3ds_audio_busy;
/* the ticks the sound's mixing took since the log last read them (main.c),
 * and the drawing's thread's choice (front.c), which the sound's core
 * follows */
extern "C" volatile uint64_t sa3ds_ticks_audio;
/* the GPU's submission, by part, since the log last read it (main.c): the
 * scene's end, its blend list's sort among it, the corners' places, the
 * cache's flush of them, the batches' state and draws, and C3D_FrameEnd */
extern "C" uint64_t sa3ds_ticks_parts[5];
uint64_t sa3ds_ticks_parts[5];
/* the scene's work on the meshes' points, among the records' time (main.c) */
extern "C" uint64_t sa3ds_ticks_meshes;
uint64_t sa3ds_ticks_meshes;
volatile uint64_t sa3ds_ticks_audio;
extern "C" int sa3ds_drawing_thread;
extern "C" int sa3ds_has_core2;
extern "C" volatile int sa3ds_bottom_dirty;
/* the lock the drawing's thread holds, which a storage call from the game's
 * thread takes too (front.c) */
extern "C" LightLock sa3ds_engine_lock;
/* the game's mode, src/main.h's enum game_mode: 4 and 5 are play in a stage
 * or a field, and 9 a stage the menus picked */
extern "C" int game_mode;
/* settings.txt's "aa 0" draws the top screen without its supersampling, and
 * "fps 30" holds the game at one picture a frame (front.c) */
extern "C" int sa3ds_antialias, sa3ds_fps, sa3ds_resident, sa3ds_batch_sort, sa3ds_corner_limit;
extern "C" int native_voices_english, native_text_english;
uint64_t merged_batches;

/* State binding remains citro3d's; only the fixed array-draw packet is
 * copied as one block after the first ordinary draw of a framebuffer. */
extern "C" void C3Di_UpdateContext(void);
extern "C" void C3Di_RenderQueueWaitDone(void);
extern "C" int sa3ds_uniforms_unchanged;

#include "touch_camera.hpp"

static TouchCamera orbit;
static bool cancelOrbit;

extern "C" int sa3ds_touch_read(int allowed, int *dx, int *dy, int *zoom)
{
    if (!allowed || (!orbit.enabled && !sa3ds_has_core2 && !orbit.dx && !orbit.dy && !orbit.zoom)) {
        orbit.clear();
        return 0;
    }
    orbit.active = true;
    orbit.lastFrame = osGetTime();
    if (cancelOrbit) {
        orbit.dx = orbit.dy = orbit.zoom = 0;
        orbit.reset = false;
        return 0;
    }
    *dx = orbit.dx * orbit.sensitivity * orbit.sx;
    *dy = orbit.dy * orbit.sensitivity * orbit.sy / 2;
    *zoom = orbit.zoom * orbit.sensitivity;
    int result = orbit.reset ? 3 : (orbit.drag || *dx || *dy || *zoom) ? 2 : 1;
    orbit.dx = orbit.dy = orbit.zoom = 0;
    orbit.reset = false;
    return result;
}

namespace {

/* the top screen, as the GPU's framebuffer holds it: 240 wide and 400 tall,
 * turned a quarter */
constexpr int SCREEN_W = 400;
constexpr int SCREEN_H = 240;
constexpr uint32_t DISPLAY_FLAGS =
    GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) |
    GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
    GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
/* the top screen's antialiasing: each eye's picture drawn twice as fine
 * across the framebuffer's 240, the screen's height, and the display
 * transfer's 2x1 scaling averaging each two pixels into one as it copies the
 * picture to the screen. 2x2 would take some 6 MB of VRAM for the two eyes'
 * colors and depths, all there is; 2x1 takes 3 */
constexpr int AA_SCALE = 2;
constexpr uint32_t AA_DISPLAY_FLAGS =
    (DISPLAY_FLAGS & ~GX_TRANSFER_SCALING(3)) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_X);
/* the corners a picture may send the GPU */
/* the corners a frame may place: an Old 3DS's 64 MB takes less room. the
 * stages' busiest picture held 43269 vertices (Emerald Coast, Azahar) */
constexpr uint32_t MOST_CORNERS_NEW = 3U << 15;
constexpr uint32_t MOST_CORNERS_OLD = 1U << 16;
uint32_t most_corners = MOST_CORNERS_NEW;
/* the resident area past the frame's corners (pc::Scene::resident): a ring
 * of a draw's own corners, kept from picture to picture. settings.txt's
 * "resident 1" turns it on. with it, an Old 3DS's frame places fewer corners
 * of its own */
constexpr uint32_t RESIDENT_CORNERS_NEW = 1U << 17;
/* 65536 of 28 bytes (1.75 MB): Emerald Coast peaks at ~19K resident span, so
 * 65536 leaves 3.4x headroom while freeing 896 KB linear RAM so OLD_LINEAR can
 * drop from 9 MB -> 7 MB (+2 MB main heap on Old 3DS). */
constexpr uint32_t RESIDENT_CORNERS_OLD = 65536U;
/* the frame's own corners still carry every blend, sprite and draw the
 * resident area can't: with resident lighting on, Emerald Coast's busiest
 * picture held 22194 with its blend list, and 16384 cut Sonic's face and the
 * palms from the draw list's end */
constexpr uint32_t MOST_CORNERS_OLD_RESIDENT = 1U << 15;
uint32_t resident_corners = 0;
/* the resident area lies in VRAM, which needs no flush of the CPU's cache */
bool lit_in_vram = false;
uint32_t vram_fallback_textures = 0;
constexpr uint32_t NO_VIEW = UINT32_MAX;
/* the most materials a draw's list may hold */
constexpr uint32_t MOST_MATERIALS = 4096;
/* the nearest a corner may stand. Ninja's drawers clip at z = 1 */
constexpr float NEAR = 1.0F;
/* the stereoscopic screen: at the slider's top, how far an eye's picture
 * moves a point at infinite depth, of the picture's width of 2 in normalized
 * coordinates, some 6 pixels. a point at the convergence's depth stays at
 * the screen, and a nearer one stands out of it. a character stands some 30
 * units from SA1's camera, so the screen's depth is about there */
constexpr float STEREO_SEPARATION = 0.03F;
constexpr float STEREO_CONVERGENCE = 30.0F;
/* the bottom screen, 320 by 240, as its framebuffer holds it turned */
constexpr int BOTTOM_W = 320;
constexpr int BOTTOM_H = 240;
/* in play, the HUD moves to the bottom screen: each sprite the game pins to
 * an edge (SA_SPRITE_HUD) keeps its corner of the picture, the picture's 640
 * by 480, at HUD_SCALE bottom pixels to the picture's. the top screen shows a
 * picture's pixel at 0.625, so they show 1.6 times as large. the rest of the
 * 2D, a tally's or a menu's, stays on the top screen where the game drew it */
constexpr float HUD_SCALE = 1.0F;
/* where the HUD goes in play: by default it stays on the top screen, each
 * sprite drawn toward its anchor (a third of the picture's width or height
 * from its edge, else its middle) at sa3ds_hud_scale percent, which leaves
 * the bottom screen to the VMU. settings.txt's "hud bottom" moves it to the
 * bottom screen as above, and "hudscale N" sets the percent */
extern "C" int sa3ds_hud_bottom, sa3ds_hud_scale;
int sa3ds_hud_bottom = 0, sa3ds_hud_scale = 80;
/* the sound's buffers on the DSP, and the frames of two samples each holds:
 * four of 1024 frames keep some 90 ms ahead of the DSP */
/* six buffers of 1024 frames keep ~188 ms ahead of the DSP on channel 0,
 * and six of 2048 frames keep ~278 ms ahead on hardware stream channels 1..2 */
constexpr uint32_t AUDIO_BUFFERS = 6;
constexpr uint32_t AUDIO_FRAMES = 1024;
constexpr uint32_t STREAM_HW_FRAMES = 2048;
constexpr uint32_t STREAM_HW_COUNT = pc::STREAMS;

/* a corner as the GPU takes it: clip space, uv, and RGBA bytes */
struct Corner {
    float at[4];
    float uv[2];
    uint32_t color;
};

struct Texture {
    C3D_Tex tex;
    bool live = false;
    uint8_t burst_ok = 0;
    uint32_t last_sample = UINT32_MAX;
    sa3ds_texture_commands commands;
};

inline bool same_state_words(const pc::State &a, const pc::State &b)
{
    static_assert(sizeof(pc::State) == 20, "state is five words");
    uint32_t x[5], y[5];

    memcpy(x, &a, sizeof x);
    memcpy(y, &b, sizeof y);
    return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]) |
            (x[4] ^ y[4])) == 0;
}

struct Resource {
    pc::MeshView mesh;
    const sa_material *materials = nullptr;
    uint32_t material_count = 0;
    uint32_t texture = 0; /* its index in textures, from 1 */
    uint32_t resolved_gen = 0;
    bool resolved_ok = false;
    std::vector<uint32_t> resolved_textures;
};

struct Backend {
    u64 started = 0;
    bool gpu = false;
    C3D_RenderTarget *target = nullptr; /* the left eye's, and the only */
    C3D_RenderTarget *right = nullptr;
    C3D_RenderTarget *bottom = nullptr;
    int eye_uniform = 0;
    /* the shader's place, and the picture's: its view and lens as four rows
     * over a world corner less the camera's point, which world_place gives */
    int place_uniform = 0;
    float world_place[16] = {};
    float camera[3] = {};
    /* a world point a little ahead of the camera, less its point: where
     * guard puts a triangle it can't send. world_bad holds where the
     * picture's view gives rows the GPU can't take */
    float ahead[3] = {};
    bool world_bad = false;
    DVLB_s *shader_dvlb = nullptr;
    shaderProgram_s program;
    C3D_AttrInfo attributes;
    C3D_BufInfo buffers;
    /* most_corners of them for the frame, then resident_corners of the
     * resident area, in linear memory */
    Corner *corners = nullptr;
    uint32_t geometry_dropped_batches = 0; /* most recent picture */
    pc::ResidentHost resident;
    /* the resident draws' corners, resident_corners of them in linear
     * memory, their shader, and the palettes' base colors it reads, a row of
     * 256 for each of the eight */
    pc::LitCorner *lit = nullptr;
    DVLB_s *lit_dvlb = nullptr;
    shaderProgram_s lit_program;
    C3D_AttrInfo lit_attributes;
    C3D_BufInfo lit_buffers;
    int lit_eye = 0, lit_place = 0, lit_light = 0, lit_env = 0, lit_sel = 0;
    int lit_matclr = -1, lit_ramp = -1;
    C3D_Tex palette_tex;
    bool palette_made = false;
    /* palette_words newer than the texture's texels */
    bool palette_due = false;
    uint32_t palette_words[SA_PALETTES * SA_PALETTE_ENTRIES * 2] = {};
    std::vector<Resource> resources;
    /* textures by index - 1, and the indices free for reuse. a texture
     * released goes once the GPU's last picture is drawn */
    std::vector<Texture> textures;
    std::vector<uint8_t> texture_alphas;
    std::vector<uint32_t> free_textures;
    std::vector<uint32_t> dying_textures;
    void *vram_stage = nullptr; /* persistent 128 KB linear staging ring for batched VRAM DMA */
    uint32_t vram_stage_used = 0;
    uint32_t vram_pending_copies = 0;
    pc::Scene scene;
    sa::Arena *picture = nullptr;
    sa_shade shades[256];
    uint32_t shade_count = 0;
    uint32_t last_shade_id = UINT32_MAX;
    const sa_shade *last_shade = nullptr;
    uint32_t texture_gen = 1;
    const sa_lights *lights[64];
    uint32_t light_count = 0;
    uint32_t views[SA_VIEWS + 1];
    bool homed = false;
    uint32_t home = 0;
    /* the picture's own view, whose lens projects every draw */
    sa_view lens;
    uint32_t pictures = 0;
    uint32_t refused = 0;
    uint32_t pad_held = 0;
    /* the sound, as the PC's engine renders it, played through the DSP by
     * a thread of its own */
    pc::Sound sound;
    bool sound_made = false;
    Thread audio = nullptr;
    std::atomic<bool> audio_quit{false};
    LightEvent audio_due;
    ndspWaveBuf waves[AUDIO_BUFFERS];
    int16_t *wave_data = nullptr;
    /* Hardware NDSP channels 1..2 for the 2 ADX music/voice streams */
    bool hw_streams = false;
    int16_t *stream_wave_data = nullptr;
    ndspWaveBuf stream_waves[STREAM_HW_COUNT][AUDIO_BUFFERS] = {};
    uint32_t stream_serial[STREAM_HW_COUNT] = {};
    uint32_t stream_rate[STREAM_HW_COUNT] = {};
    uint32_t stream_channels[STREAM_HW_COUNT] = {};
    bool stream_active[STREAM_HW_COUNT] = {};
    float stream_gain[STREAM_HW_COUNT] = {};
    bool stream_mono[STREAM_HW_COUNT] = {};
    /* Hardware NDSP channels 3..23 for cached-PCM AICA voices (using a
     * dedicated 512 KB linear pool allocated once at open_sound so audio_main
     * NEVER calls libctru's non-thread-safe linearAlloc/linearFree while
     * Core 1 allocates/frees GPU textures). */
    bool hw_voices = false;
    uint8_t *hw_pcm_pool = nullptr;
    ndspWaveBuf hw_voice_waves[pc::Sound::HW_VOICES][2] = {};
    bool hw_voice_active[pc::Sound::HW_VOICES] = {};
    uint64_t hw_voice_age[pc::Sound::HW_VOICES] = {};
    const int16_t *hw_voice_pcm[pc::Sound::HW_VOICES] = {};
    float hw_voice_rate[pc::Sound::HW_VOICES] = {};
    float hw_voice_left[pc::Sound::HW_VOICES] = {};
    float hw_voice_right[pc::Sound::HW_VOICES] = {};
    bool hw_voice_filtered[pc::Sound::HW_VOICES] = {};
    int hw_voice_filter_at[pc::Sound::HW_VOICES] = {};
};

void open_sound(Backend &b);
void close_sound(Backend &b);

Backend &backend(sa_engine &engine)
{
    return **static_cast<Backend **>(engine.backend);
}

void post(sa_engine &engine, uint32_t kind, sa_handle handle, int32_t result)
{
    sa_event event = {};

    event.kind = kind;
    event.handle = handle;
    event.result = result;
    event.tick = engine.tick;
    event.time_ns = sa_clock_ns(&engine);
    sa::event_post(engine, event);
}

Resource *live(sa_engine &engine, sa_handle handle, uint32_t kind)
{
    int32_t slot = engine.resources.find(handle);

    if (slot < 0 || SA_HANDLE_KIND(handle) != kind) {
        return nullptr;
    }
    return &backend(engine).resources[slot];
}

bool texture_of(sa_engine &engine, sa_handle handle, uint32_t &texture)
{
    texture = 0;
    if (handle == SA_NULL) {
        return true;
    }
    Resource *r = live(engine, handle, SA_KIND_TEXTURE);

    if (r == nullptr) {
        return false;
    }
    texture = r->texture;
    return true;
}

const sa_shade *shade_of(Backend &b, uint32_t id)
{
    if (b.last_shade != nullptr && b.last_shade_id == id) {
        return b.last_shade;
    }
    for (uint32_t i = b.shade_count; i > 0; i--) {
        if (b.shades[i - 1].shade == id) {
            b.last_shade_id = id;
            b.last_shade = &b.shades[i - 1];
            return b.last_shade;
        }
    }
    return nullptr;
}

const sa_lights *lights_of(const Backend &b, uint32_t shade)
{
    for (uint32_t i = b.light_count; i > 0; i--) {
        if (b.lights[i - 1]->shade == shade) {
            return b.lights[i - 1];
        }
    }
    return nullptr;
}

/* the view the picture's first draw names becomes the scene's home. a draw
 * whose view the home can't carry goes as the home shows it */
uint32_t take_view(Backend &b, uint32_t id)
{
    uint32_t view = b.views[id];

    if (!b.homed) {
        b.home = view;
        b.homed = true;
        b.scene.home(b.home);
    }
    return b.scene.carries(b.home, view) ? view : b.home;
}

/* a PVR's bytes, a GBIX chunk before its PVRT or not, as RGBA */
bool pvr_file(const void *data, uint32_t size, pc::Image &image)
{
    const auto *from = static_cast<const uint8_t *>(data);
    std::vector<uint8_t> bytes(from, from + size);
    std::string why;
    uint32_t at = 0;

    if (size >= 8 && memcmp(from, "GBIX", 4) == 0) {
        uint32_t length;

        memcpy(&length, from + 4, sizeof length);
        if (length > size - 8) {
            return false;
        }
        at = 8 + length;
    }
    return pc::pvr_decode(bytes, at, image, why);
}

void flush_dying_textures(Backend &b, bool sync_gpu);

/* a texture's place among the backend's */
uint32_t keep_texture(Backend &b, const Texture &made, uint8_t alpha_kind)
{
    if (b.free_textures.empty() && !b.dying_textures.empty() && b.picture == nullptr &&
        b.textures.size() >= b.textures.capacity()) {
        flush_dying_textures(b, true);
    }
    if (!b.free_textures.empty()) {
        uint32_t index = b.free_textures.back();

        b.free_textures.pop_back();
        b.textures[index - 1] = made;
        b.texture_alphas[index - 1] = alpha_kind;
        b.scene.texture_alphas(b.texture_alphas.data(), b.texture_alphas.size());
        return index;
    }
    b.textures.push_back(made);
    b.texture_alphas.push_back(alpha_kind);
    b.scene.texture_alphas(b.texture_alphas.data(), b.texture_alphas.size());
    return (uint32_t)b.textures.size();
}

static constexpr uint32_t VRAM_STAGE_BYTES = 131072U;
static constexpr uint32_t VRAM_HEADROOM_BYTES = 512U << 10;
/* 64x64 ETC1 is exactly 2048 bytes: include all >= 64x64 compressed world
 * textures in VRAM-first placement, batched through the 128 KB staging ring. */
static constexpr uint32_t VRAM_PREFER_MIN_BYTES = 2048U;
static constexpr uint32_t VRAM_MAX_PENDING_COPIES = 16U;

static void vram_stage_flush(Backend &b)
{
    if (b.vram_pending_copies != 0) {
        C3Di_RenderQueueWaitDone();
        b.vram_stage_used = 0;
        b.vram_pending_copies = 0;
    }
}

static bool dma_upload_vram(Backend &b, const uint8_t *src, uint8_t *dst, uint32_t bytes)
{
    if (b.vram_stage != nullptr) {
        for (uint32_t off = 0; off < bytes; ) {
            uint32_t n = std::min<uint32_t>(VRAM_STAGE_BYTES, bytes - off);
            uint32_t aligned_n = (n + 15U) & ~15U;

            if (b.vram_stage_used + aligned_n > VRAM_STAGE_BYTES ||
                b.vram_pending_copies >= VRAM_MAX_PENDING_COPIES) {
                vram_stage_flush(b);
            }
            uint8_t *slot = static_cast<uint8_t *>(b.vram_stage) + b.vram_stage_used;

            memcpy(slot, src + off, n);
            GSPGPU_FlushDataCache(slot, n);
            C3D_SyncTextureCopy(reinterpret_cast<u32 *>(slot), 0,
                                reinterpret_cast<u32 *>(dst + off), 0, n,
                                GX_TRANSFER_RAW_COPY(1));
            b.vram_stage_used += aligned_n;
            b.vram_pending_copies++;
            off += n;
        }
        return true;
    }
    uint32_t chunk = std::min<uint32_t>(bytes, 16384U);
    void *stage = nullptr;

    while (chunk >= 1024U) {
        stage = linearAlloc(chunk);
        if (stage != nullptr) {
            break;
        }
        chunk >>= 1;
    }
    if (stage == nullptr && bytes < 1024U) {
        stage = linearAlloc(bytes);
        chunk = bytes;
    }
    if (stage == nullptr) {
        return false;
    }
    for (uint32_t off = 0; off < bytes; off += chunk) {
        uint32_t n = std::min(chunk, bytes - off);

        memcpy(stage, src + off, n);
        GSPGPU_FlushDataCache(stage, n);
        C3D_SyncTextureCopy(static_cast<u32 *>(stage), 0, reinterpret_cast<u32 *>(dst + off), 0, n,
                            GX_TRANSFER_RAW_COPY(1));
        C3Di_RenderQueueWaitDone();
    }
    linearFree(stage);
    return true;
}

static uint8_t classify_etc1a4_alpha(const uint8_t *texels, uint32_t bytes)
{
    bool opaque = true;
    bool binary = true;

    for (uint32_t off = 0; off + 16 <= bytes; off += 16) {
        for (uint32_t k = 0; k < 8; k++) {
            uint8_t b = texels[off + k];

            if (b != 0xFF) {
                opaque = false;
                uint8_t lo = b & 0x0F;
                uint8_t hi = b >> 4;

                if ((lo != 0x0 && lo != 0xF) || (hi != 0x0 && hi != 0xF)) {
                    return pc::Scene::TEX_ALPHA_TRANSLUCENT;
                }
            }
        }
    }
    return opaque ? pc::Scene::TEX_ALPHA_OPAQUE
         : binary ? pc::Scene::TEX_ALPHA_CUTOUT
                  : pc::Scene::TEX_ALPHA_TRANSLUCENT;
}

static uint8_t format_alpha_kind(uint32_t format, const uint8_t *texels, uint32_t bytes)
{
    if (format == TEXELS_RGB565 || format == TEXELS_ETC1) {
        return pc::Scene::TEX_ALPHA_OPAQUE;
    }
    if (format == TEXELS_RGBA5551) {
        return pc::Scene::TEX_ALPHA_CUTOUT;
    }
    if (format == TEXELS_ETC1A4) {
        return classify_etc1a4_alpha(texels, bytes);
    }
    return pc::Scene::TEX_ALPHA_TRANSLUCENT;
}

/* Free textures retired by sa_resource_release once the GPU has finished
 * reading them. Only wait for the GPU when called on the OOM retry path. */
void flush_dying_textures(Backend &b, bool sync_gpu)
{
    if (b.dying_textures.empty()) {
        return;
    }
    if (sync_gpu) {
        C3Di_RenderQueueWaitDone();
        b.vram_stage_used = 0;
        b.vram_pending_copies = 0;
    } else {
        vram_stage_flush(b);
    }
    C3D_TexBind(0, nullptr);
    for (uint32_t index : b.dying_textures) {
        C3D_TexDelete(&b.textures[index - 1].tex);
        b.textures[index - 1].tex.data = nullptr;
        b.textures[index - 1].live = false;
        b.textures[index - 1].burst_ok = 0;
        b.textures[index - 1].last_sample = UINT32_MAX;
        b.texture_alphas[index - 1] = pc::Scene::TEX_ALPHA_TRANSLUCENT;
        b.free_textures.push_back(index);
    }
    b.dying_textures.clear();
}

static bool alloc_texture_mem(Backend &b, C3D_Tex &tex, uint16_t w, uint16_t h,
                              GPU_TEXCOLOR fmt, bool &in_vram, uint32_t bytes,
                              bool prefer_vram)
{
    in_vram = false;
    /* Place immutable stage textures (>= 2 KB) in idle VRAM first while keeping
     * 512 KB VRAM headroom: relieves PICA200 <-> ARM11 FCRAM bus contention and
     * frees ~3.5 MB of linear RAM on Old 3DS. */
    if (prefer_vram && bytes >= VRAM_PREFER_MIN_BYTES &&
        vramSpaceFree() >= bytes + VRAM_HEADROOM_BYTES &&
        C3D_TexInitVRAM(&tex, w, h, fmt)) {
        in_vram = true;
        return true;
    }
    if (C3D_TexInit(&tex, w, h, fmt)) {
        return true;
    }
    /* During stage/train transitions, old textures sit in dying_textures until
     * the next render() frame. Flush them now so linear RAM recovers before
     * spilling to VRAM (where a DMA staging buffer still needs linear RAM). */
    if (!b.dying_textures.empty() && b.picture == nullptr) {
        flush_dying_textures(b, true);
        if (prefer_vram && bytes >= VRAM_PREFER_MIN_BYTES &&
            vramSpaceFree() >= bytes + VRAM_HEADROOM_BYTES &&
            C3D_TexInitVRAM(&tex, w, h, fmt)) {
            in_vram = true;
            return true;
        }
        if (C3D_TexInit(&tex, w, h, fmt)) {
            return true;
        }
    }
    if (C3D_TexInitVRAM(&tex, w, h, fmt)) {
        in_vram = true;
        return true;
    }
    return false;
}

/* image as a texture of the GPU's, as texels.h makes one: a power of two on
 * each side, sampled from image's nearest texel, in the 16-bit format its
 * alphas choose */
bool make_texture(Backend &b, const pc::Image &image, uint32_t &index)
{
    uint32_t w = texels_side(image.width), h = texels_side(image.height);
    uint32_t format = texels_format16(image.rgba.data(), image.width, image.height);
    static uint32_t columns[1024];
    Texture made;
    bool in_vram = false;

    if (!alloc_texture_mem(b, made.tex, (u16)w, (u16)h, (GPU_TEXCOLOR)format, in_vram,
                           w * h * 2U, false)) {
        return false;
    }
    if (in_vram) {
        uint32_t bytes = w * h * 2U;
        uint16_t *stage = static_cast<uint16_t *>(linearAlloc(bytes));

        if (stage != nullptr) {
            texels_make16(image.rgba.data(), image.width, image.height, format,
                          stage, w, h, columns);
            GSPGPU_FlushDataCache(stage, bytes);
            C3D_SyncTextureCopy(reinterpret_cast<u32 *>(stage), 0,
                                static_cast<u32 *>(made.tex.data), 0, bytes,
                                GX_TRANSFER_RAW_COPY(1));
            C3Di_RenderQueueWaitDone();
            linearFree(stage);
        } else {
            /* Linear RAM too fragmented for a full staging buffer: convert and
             * upload in 8-row Morton tile strips (at most 16 KB for 1024-wide). */
            static const TexelsMorton morton;
            uint32_t strip_bytes = w * 8U * 2U;
            bool owned_strip = false;
            vram_stage_flush(b);
            uint16_t *strip = strip_bytes <= VRAM_STAGE_BYTES
                                  ? static_cast<uint16_t *>(b.vram_stage)
                                  : nullptr;

            if (strip == nullptr) {
                strip = static_cast<uint16_t *>(linearAlloc(strip_bytes));
                owned_strip = (strip != nullptr);
            }
            if (strip == nullptr) {
                C3D_TexDelete(&made.tex);
                return false;
            }
            for (uint32_t x = 0; x < w; x++) {
                columns[x] = image.width == w ? x : x * image.width / w;
            }
            for (uint32_t gy_base = 0; gy_base < h; gy_base += 8) {
                for (uint32_t ly = 0; ly < 8; ly++) {
                    uint32_t gy = gy_base + ly;
                    uint32_t y = h - 1 - gy;
                    const uint8_t *line = &image.rgba[(size_t)(image.height == h ? y : y * image.height / h) * image.width * 4];
                    const uint8_t *place = &morton.at[ly * 8];

                    for (uint32_t x = 0; x < w; x++) {
                        const uint8_t *p = &line[columns[x] * 4];
                        uint16_t v;

                        if (format == TEXELS_RGB565) {
                            v = (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3);
                        } else if (format == TEXELS_RGBA5551) {
                            v = (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 3) << 6 | (p[2] >> 3) << 1 | (p[3] >> 7));
                        } else {
                            v = (uint16_t)((p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4);
                        }
                        strip[(x >> 3) * 64 + place[x & 7]] = v;
                    }
                }
                GSPGPU_FlushDataCache(strip, strip_bytes);
                C3D_SyncTextureCopy(reinterpret_cast<u32 *>(strip), 0,
                                    reinterpret_cast<u32 *>(static_cast<uint8_t *>(made.tex.data) +
                                                            (size_t)gy_base * w * 2U),
                                    0, strip_bytes, GX_TRANSFER_RAW_COPY(1));
                C3Di_RenderQueueWaitDone();
            }
            if (owned_strip) {
                linearFree(strip);
            }
        }
        vram_fallback_textures++;
    } else {
        texels_make16(image.rgba.data(), image.width, image.height, format,
                      static_cast<uint16_t *>(made.tex.data), w, h, columns);
        C3D_TexFlush(&made.tex);
    }
    made.live = true;
    made.commands = sa3ds_make_texture_commands(made.tex);
    index = keep_texture(b, made, format_alpha_kind(format, nullptr, 0));
    return true;
}

/* texels the host made ready (SA_FORMAT_GPU), copied as they are */
bool copy_texture(Backend &b, const sa_gpu_texels &head, const uint8_t *texels, uint32_t &index)
{
    Texture made;
    bool in_vram = false;
    uint32_t bytes = texels_bytes(head.width, head.height, head.format);

    sa3ds_texture_step = 3;
    if (!alloc_texture_mem(b, made.tex, head.width, head.height, (GPU_TEXCOLOR)head.format,
                           in_vram, bytes, true)) {
        return false;
    }
    sa3ds_texture_step = 4;
    if (in_vram) {
        if (!dma_upload_vram(b, texels, static_cast<uint8_t *>(made.tex.data), bytes)) {
            C3D_TexDelete(&made.tex);
            sa3ds_texture_step = 2;
            return false;
        }
        vram_fallback_textures++;
    } else {
        memcpy(made.tex.data, texels, bytes);
        sa3ds_texture_step = 5;
        C3D_TexFlush(&made.tex);
    }
    sa3ds_texture_step = 2;
    made.live = true;
    made.commands = sa3ds_make_texture_commands(made.tex);
    index = keep_texture(b, made, format_alpha_kind(head.format, texels, bytes));
    return true;
}

GPU_BLENDFACTOR blend_factor(uint8_t factor, bool source)
{
    switch (factor) {
    case SA_BLEND_ZERO:
        return GPU_ZERO;
    case SA_BLEND_ONE:
        return GPU_ONE;
    case SA_BLEND_OTHER:
        return source ? GPU_DST_COLOR : GPU_SRC_COLOR;
    case SA_BLEND_INV_OTHER:
        return source ? GPU_ONE_MINUS_DST_COLOR : GPU_ONE_MINUS_SRC_COLOR;
    case SA_BLEND_SRC_ALPHA:
        return GPU_SRC_ALPHA;
    case SA_BLEND_INV_SRC_ALPHA:
        return GPU_ONE_MINUS_SRC_ALPHA;
    case SA_BLEND_DST_ALPHA:
        return GPU_DST_ALPHA;
    default:
        return GPU_ONE_MINUS_DST_ALPHA;
    }
}

GPU_TESTFUNC depth_func(uint8_t depth)
{
    static const GPU_TESTFUNC funcs[8] = {GPU_NEVER,  GPU_LESS,    GPU_EQUAL,
                                          GPU_LEQUAL, GPU_GREATER, GPU_NOTEQUAL,
                                          GPU_GEQUAL, GPU_ALWAYS};

    return funcs[depth & 7];
}

GPU_TEXTURE_WRAP_PARAM wrap(uint32_t sample, uint32_t clamp, uint32_t flip)
{
    return sample & clamp  ? GPU_CLAMP_TO_EDGE
           : sample & flip ? GPU_MIRRORED_REPEAT
                           : GPU_REPEAT;
}

/* the combiner for a batch: the texel times the point's color, the texel
 * alone under a decal, or the point's color alone. an opaque batch counts
 * the texel's alpha as 1, as the PC's shader does */
void combine(uint32_t flags, bool textured, bool lit = false)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    /* a lit draw's point color is its palette's, the second texture's, except
     * under BATCH_WHITE where lit.v.pica's primary color is already white */
    const GPU_TEVSRC color =
        (lit && !(flags & pc::BATCH_WHITE)) ? GPU_TEXTURE1 : GPU_PRIMARY_COLOR;

    C3D_TexEnvInit(env);
    if (!textured) {
        C3D_TexEnvSrc(env, C3D_Both, color, color,
                      color);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        return;
    }
    bool decal = (flags & pc::BATCH_DECAL) != 0;
    bool opaque = (flags & pc::BATCH_OPAQUE) != 0;
    bool cutout = (flags & pc::BATCH_CUTOUT) != 0;

    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, color,
                  color);
    C3D_TexEnvFunc(env, C3D_RGB, decal ? GPU_REPLACE : GPU_MODULATE);
    if (opaque && !cutout) {
        C3D_TexEnvSrc(env, C3D_Alpha, decal ? GPU_CONSTANT : color,
                      color, color);
        C3D_TexEnvColor(env, 0xffffffff);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    } else {
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, color,
                      color);
        C3D_TexEnvFunc(env, C3D_Alpha, decal ? GPU_REPLACE : GPU_MODULATE);
    }
}

/* a corner of the scene's into clip space. a world corner goes through the
 * home's view and the picture's lens: on the screen at center + focal * xy
 * / z, with w the view's z, so the GPU clips at z = NEAR and divides as the
 * PowerVR does. a screen corner lies in pixels with its z. depth is 1/z
 * either way, as the PowerVR keeps it, and the GPU's depth map stores it as
 * given: z / w is -NEAR / z, and the map's scale of -1 makes it NEAR / z.
 * the top screen's framebuffer is turned a quarter, so clip x runs up the
 * picture and clip y to its left. a texture's rows lie from the bottom up,
 * and its t runs the same way, so a picture's v is t as it is */
/* the triangles guard collapsed since the log last read them, and the
 * pictures whose view it found the GPU can't take */
uint32_t unsent_triangles, unsent_views, uv_unsent, uv_moved;
/* the meshes made, each one's number */
uint64_t mesh_serial;
/* the times the DSP played out every buffer before the sound's thread gave
 * it the next: each a gap in the sound, heard as a crackle. sixty() reads
 * them, and the log */
volatile uint32_t audio_underruns, audio_underruns_logged;

/* whether the PICA200 takes these: finite, and short of 2^24. the shader
 * multiplies a corner by world_place's rows, which hold to the same bound, so
 * a product stays short of 2^50, well inside its 24-bit floats' range, where
 * two of 2^40 would pass it. a NaN or an infinity in a corner can stop the GPU
 * for good, where the Dreamcast's PowerVR draws nothing of its triangle; the
 * game makes some, as at Casinopolis's switch */
inline bool sendable(float x, float y, float z)
{
    uint32_t a, b, c;

    memcpy(&a, &x, 4);
    memcpy(&b, &y, 4);
    memcpy(&c, &z, 4);
    uint32_t most = std::max(a & 0x7f800000U, std::max(b & 0x7f800000U, c & 0x7f800000U));

    return most < (127U + 24U) << 23;
}

/* texture coordinates past UV_FAR go back toward 0 by a whole number of
 * the texture's repeats, an even one, which leaves a mirrored wrap as it was
 * too. a triangle whose coordinates span UV_SPAN or more, or that holds a
 * NaN or an infinity, the texture unit can't take: the PICA200's float24
 * sampler stops on them, where the PowerVR samples something */
constexpr float UV_FAR = 256.0F;
constexpr float UV_SPAN = 4096.0F;

/* whether a triangle's texture coordinates can go, after a shift toward 0 */
inline bool uv_sendable(Corner *t)
{
    bool far = false;

    for (int a = 0; a < 2; a++) {
        float lo = std::min(t[0].uv[a], std::min(t[1].uv[a], t[2].uv[a]));
        float hi = std::max(t[0].uv[a], std::max(t[1].uv[a], t[2].uv[a]));

        /* false for a NaN, as each comparison is */
        if (!(hi - lo < UV_SPAN)) {
            return false;
        }
        if (lo > -UV_FAR && hi < UV_FAR) {
            continue;
        }
        float shift = 2.0F * floorf(lo * 0.5F);

        for (int k = 0; k < 3; k++) {
            t[k].uv[a] -= shift;
        }
        far = true;
    }
    uv_moved += far;
    return true;
}

/* the triangles of count corners at out that any corner of keeps from the
 * GPU, each collapsed to safe, which draws nothing */
void guard(Corner *out, uint32_t count, const float *safe, bool positions_bounded = false,
            bool uv_bounded = false)
{
    for (uint32_t i = 0; i + 2 < count; i += 3) {
        Corner *t = out + i;
        bool placed = positions_bounded ||
                      (sendable(t[0].at[0], t[0].at[1], t[0].at[2]) &&
                       sendable(t[1].at[0], t[1].at[1], t[1].at[2]) &&
                       sendable(t[2].at[0], t[2].at[1], t[2].at[2]));

        if (placed && (uv_bounded || uv_sendable(t))) {
            continue;
        }
        if (placed) {
            uv_unsent++;
        }
        for (int k = 0; k < 3; k++) {
            t[k].uv[0] = t[k].uv[1] = 0.0F;
            t[k].at[0] = safe[0];
            t[k].at[1] = safe[1];
            t[k].at[2] = safe[2];
            t[k].at[3] = 1.0F;
        }
        unsent_triangles++;
    }
}

/* pc::Scene's upload of a draw's own corners into the resident area. a
 * triangle the GPU can't take refuses the whole draw, which then goes as
 * placed corners */
bool resident_upload(void *context, uint32_t slot, const pc::LitCorner *corners, uint32_t count)
{
    pc::LitCorner *out = static_cast<pc::LitCorner *>(context) + slot;

    if (slot + count > resident_corners || count % 3 != 0) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        const pc::LitCorner &c = corners[i];

        /* the PICA200's 24-bit floats take a point this side of 2^24,
         * and a texture coordinate inside UV_SPAN */
        if (!sendable(c.at[0], c.at[1], c.at[2]) ||
            !(fabsf(c.uv[0]) < UV_FAR && fabsf(c.uv[1]) < UV_FAR)) {
            return false;
        }
    }
    memcpy(out, corners, count * sizeof *out);
    if (!lit_in_vram) {
        GSPGPU_FlushDataCache(out, count * sizeof *out);
    }
    return true;
}

/* place's rows for a resident draw: the picture's world rows times its own
 * matrix, its point less the camera's in the CPU's full floats, as place
 * subtracts it from a world corner. then its light, l in the draw's own space
 * and the palette's row. they go straight into the command buffer, the four
 * rows and the light in one write where the shader keeps them together, as
 * citro3d's C3D_UpdateUniforms writes a run of dirty uniforms. citro3d's own
 * copy takes the same values, left clean: a later upload sends what the GPU
 * holds, and no draw of a resident run scans the uniforms for dirty ones
 * (github.com/devkitPro/citro3d/blob/v1.7.1/source/uniforms.c) */
/* the 28 floats send_resident_uniforms writes, in its order: the rows (16),
 * the light (4) and the env map's rows (8). false where one isn't sendable's,
 * finite and short of 2^24: the shader multiplies a corner by the rows, as it
 * does a world corner by world_place's, which hold to the same bound */
bool resident_rows(const Backend &b, const float *w, const float *l, float *out, bool need_env)
{
    /* in floats: the PICA200 takes the rows in 24 bits, and the draw's point
     * goes less the camera's before any product, so a far point keeps its
     * place. the VFP's doubles took 1% of an Old 3DS frame here */
    const float t0 = w[3] - b.camera[0];
    const float t1 = w[7] - b.camera[1];
    const float t2 = w[11] - b.camera[2];
    const float inv_scale = 1.0F / pc::LIT_NORMAL_SCALE;

    for (int i = 0; i < 4; i++) {
        const float *p = &b.world_place[i * 4];
        const float p0 = p[0], p1 = p[1], p2 = p[2];

        out[i * 4] = p0 * w[0] + p1 * w[4] + p2 * w[8];
        out[i * 4 + 1] = p0 * w[1] + p1 * w[5] + p2 * w[9];
        out[i * 4 + 2] = p0 * w[2] + p1 * w[6] + p2 * w[10];
        out[i * 4 + 3] = p0 * t0 + p1 * t1 + p2 * t2 + p[3];
    }
    /* the normals come times LIT_NORMAL_SCALE, so the light goes multiplied
     * by 1/LIT_NORMAL_SCALE. the palette's row's middle, of the texture's 8 */
    out[16] = l[0] * inv_scale;
    out[17] = l[1] * inv_scale;
    out[18] = l[2] * inv_scale;
    out[19] = (7.5F - l[3]) * 0.125F;
    {
        /* IEEE-754 finite & |x| < 2^24 check across all 20 words without VFP
         * compare/branch overhead: exponent bits < 0x4b800000U rejects NaN,
         * Inf, and any |x| >= 0x1p24F in one check. */
        uint32_t words[20];

        memcpy(words, out, sizeof words);
        for (int i = 0; i < 20; i++) {
            if ((words[i] & 0x7f800000U) >= 0x4b800000U) {
                return false;
            }
        }
    }
    if (!need_env) {
        return true;
    }
    /* the env map's rows: the view's first two rows times the draw's turn */
    const float *v = b.scene.world_to_view();

    for (int r = 0; r < 2; r++) {
        const float vr0 = v[r * 4] * inv_scale;
        const float vr1 = v[r * 4 + 1] * inv_scale;
        const float vr2 = v[r * 4 + 2] * inv_scale;

        for (int k = 0; k < 3; k++) {
            out[20 + r * 4 + k] = vr0 * w[k] + vr1 * w[4 + k] + vr2 * w[8 + k];
        }
        out[20 + r * 4 + 3] = 0.0F;
        if (!sendable(out[20 + r * 4], out[20 + r * 4 + 1], out[20 + r * 4 + 2])) {
            return false;
        }
    }
    return true;
}

void send_resident_uniforms(const Backend &b, const float *made, bool send_env)
{
    C3D_FVec *rows = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_place];
    C3D_FVec *light = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_light];
    C3D_FVec *env = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_env];

    for (int i = 0; i < 4; i++) {
        rows[i].x = made[i * 4];
        rows[i].y = made[i * 4 + 1];
        rows[i].z = made[i * 4 + 2];
        rows[i].w = made[i * 4 + 3];
    }
    light->x = made[16];
    light->y = made[17];
    light->z = made[18];
    light->w = made[19];
    if (send_env) {
        for (int r = 0; r < 2; r++) {
            env[r].x = made[20 + r * 4];
            env[r].y = made[21 + r * 4];
            env[r].z = made[22 + r * 4];
            env[r].w = made[23 + r * 4];
        }
        if (b.lit_light == b.lit_place + 4 && b.lit_env == b.lit_place + 5) {
            if (gpuCmdBufOffset + 34 > gpuCmdBufSize) {
                return;
            }
            GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_place);
            GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(rows), 28);
            return;
        }
    }
    if (!send_env && b.lit_light == b.lit_place + 4 && gpuCmdBufOffset + 24 <= gpuCmdBufSize) {
        const auto *w = reinterpret_cast<const uint32_t *>(rows);
        uint32_t *dst = gpuCmdBuf + gpuCmdBufOffset;

        dst[0] = 0x80000000U | (u32)b.lit_place;
        dst[1] = GPUCMD_HEADER(0, 15, GPUREG_VSH_FLOATUNIFORM_CONFIG);
        dst[2] = w[0];
        dst[3] = GPUCMD_HEADER(0, 15, GPUREG_VSH_FLOATUNIFORM_DATA) | (19U << 20);
        for (int i = 1; i < 20; i++) {
            dst[3 + i] = w[i];
        }
        dst[23] = 0;
        gpuCmdBufOffset += 24;
        return;
    }
    if (gpuCmdBufOffset + (send_env ? 44U : 32U) > gpuCmdBufSize) {
        return;
    }
    if (b.lit_light == b.lit_place + 4) {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_place);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(rows), 20);
    } else {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_place);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(rows), 16);
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_light);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(light), 4);
    }
    if (send_env) {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_env);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(env), 8);
    }
}

/* which uv a resident batch's corners take, the mesh's or the env map's, as
 * the lit shader's sel picks it, written as send_resident_uniforms writes */
void send_resident_sel(const Backend &b, bool env)
{
    if (gpuCmdBufOffset + 8 > gpuCmdBufSize) {
        return;
    }
    C3D_FVec *sel = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_sel];

    sel->x = env ? 0.0F : 1.0F;
    sel->y = env ? 1.0F : 0.0F;
    sel->z = 0.0F;
    sel->w = 0.0F;
    GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_sel);
    GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(sel), 4);
}

void send_resident_color(const Backend &b, const float matclr[4], const float ramp[4])
{
    if (b.lit_matclr < 0 || b.lit_ramp < 0 || gpuCmdBufOffset + 16 > gpuCmdBufSize) {
        return;
    }
    C3D_FVec *mc = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_matclr];
    C3D_FVec *rm = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_ramp];

    mc->x = matclr[0];
    mc->y = matclr[1];
    mc->z = matclr[2];
    mc->w = matclr[3];
    rm->x = ramp[0];
    rm->y = ramp[1];
    rm->z = ramp[2];
    rm->w = ramp[3];
    if (b.lit_ramp == b.lit_matclr + 1) {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_matclr);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(mc), 8);
    } else {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_matclr);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(mc), 4);
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_ramp);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(rm), 4);
    }
}

/* the palettes' base colors as the palette texture's texels: entry e of
 * palette p at texel (e, p) of 256 by 8, in the PICA200's tiles of 8 by 8,
 * each a Morton order, as RGBA8 words. a color is pc::rgba's, ARGB taken to
 * the texel's R, G, B, A */
/* memcmp's equality for word arrays, a block of 64 words at a time: newlib's
 * memcmp took 2% of an Old 3DS route on 24 KB of palettes a picture */
bool words_equal(const uint32_t *a, const uint32_t *b, size_t words)
{
    size_t i = 0;

    for (; i + 64 <= words; i += 64) {
        uint32_t differ = 0;

        for (size_t k = 0; k < 64; k++) {
            differ |= a[i + k] ^ b[i + k];
        }
        if (differ != 0) {
            return false;
        }
    }
    for (; i < words; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

void palette_texture(Backend &b, const uint32_t *words)
{
    if (!b.palette_made) {
        if (!C3D_TexInit(&b.palette_tex, 256, 8, GPU_RGBA8)) {
            return;
        }
        C3D_TexSetFilter(&b.palette_tex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&b.palette_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        b.palette_made = true;
    } else if (words_equal(b.palette_words, words, sizeof b.palette_words / 4)) {
        return;
    }
    memcpy(b.palette_words, words, sizeof b.palette_words);
    b.palette_due = true;
}

/* the palette texture's texels from palette_texture's words, once
 * C3D_FrameBegin has waited for the GPU: the last picture may sample them
 * until then */
void write_palette_texture(Backend &b)
{
    if (!b.palette_due) {
        return;
    }
    b.palette_due = false;
    const uint32_t *words = b.palette_words;
    uint32_t *texels = static_cast<uint32_t *>(b.palette_tex.data);

    for (uint32_t p = 0; p < SA_PALETTES; p++) {
        for (uint32_t e = 0; e < SA_PALETTE_ENTRIES; e++) {
            uint32_t argb = words[p * SA_PALETTE_ENTRIES * 2 + e * 2];
            uint32_t x = e & 7, y = p & 7;
            uint32_t morton = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 |
                              (x & 4) << 2 | (y & 4) << 3;

            texels[(e >> 3) * 64 + morton] = (argb & 0x00ffffffU) << 8 | argb >> 24;
        }
    }
    GSPGPU_FlushDataCache(texels, 256 * 8 * 4);
}

inline void place(const pc::Vertex &v, bool screen, const float *view,
                  const sa_view &lens, const float *camera, Corner &out)
{
    if (screen) {
        float z = v.at[2] > NEAR ? v.at[2] : NEAR;
        /* products by the reciprocals, where the VFP's divide takes many
         * times as long, each point of each picture */
        float px = v.at[0] * (1.0F / 320.0F) - 1.0F;
        float py = 1.0F - v.at[1] * (1.0F / 240.0F);

        out.at[0] = py;
        out.at[1] = -px;
        out.at[2] = -NEAR / z;
        out.at[3] = 1.0F;
    } else {
        /* the shader carries a world corner through world_place's rows. the
         * point goes less the camera's, in the CPU's full floats: the
         * PICA200's 24-bit floats would lose a far point's place where its
         * view subtracts the camera from it */
        (void)view, (void)lens;
        out.at[0] = v.at[0] - camera[0];
        out.at[1] = v.at[1] - camera[1];
        out.at[2] = v.at[2] - camera[2];
        out.at[3] = 1.0F;
    }
    out.uv[0] = v.uv[0];
    out.uv[1] = v.uv[1];
    /* the scene's RGBA bytes, as the GPU's attribute reads them */
    out.color = v.base;
}

/* the picture's place for world corners: the camera's point, which the view
 * [R | t] holds at -R^-1 t, and the rows that carry a point less it into
 * clip space as place did on the CPU. with x, y and z the view's, clip x is z
 * less the pixel's y times w over 240, clip y z less its x times w over 320,
 * clip z -NEAR, and w z, each a line in x, y and z */
void world_place(Backend &b, const float *view)
{
    double r[3][3], t[3], inv[3][3];

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            r[i][j] = view[i * 4 + j];
        }
        t[i] = view[i * 4 + 3];
    }
    double c00 = r[1][1] * r[2][2] - r[1][2] * r[2][1];
    double c01 = r[1][2] * r[2][0] - r[1][0] * r[2][2];
    double c02 = r[1][0] * r[2][1] - r[1][1] * r[2][0];
    double det = r[0][0] * c00 + r[0][1] * c01 + r[0][2] * c02;

    if (det == 0.0) {
        det = 1.0;
    }
    inv[0][0] = c00 / det;
    inv[0][1] = (r[0][2] * r[2][1] - r[0][1] * r[2][2]) / det;
    inv[0][2] = (r[0][1] * r[1][2] - r[0][2] * r[1][1]) / det;
    inv[1][0] = c01 / det;
    inv[1][1] = (r[0][0] * r[2][2] - r[0][2] * r[2][0]) / det;
    inv[1][2] = (r[0][2] * r[1][0] - r[0][0] * r[1][2]) / det;
    inv[2][0] = c02 / det;
    inv[2][1] = (r[0][1] * r[2][0] - r[0][0] * r[2][1]) / det;
    inv[2][2] = (r[0][0] * r[1][1] - r[0][1] * r[1][0]) / det;
    double cam[3], left[3];

    for (int i = 0; i < 3; i++) {
        cam[i] = -(inv[i][0] * t[0] + inv[i][1] * t[1] + inv[i][2] * t[2]);
        b.camera[i] = (float)cam[i];
    }
    /* what the view leaves of the camera's point as the floats hold it,
     * near 0, kept so the rows give the view's own x, y and z */
    for (int i = 0; i < 3; i++) {
        left[i] = r[i][0] * b.camera[0] + r[i][1] * b.camera[1] + r[i][2] * b.camera[2] + t[i];
    }
    const sa_view &lens = b.lens;
    double rows[4][4];

    for (int j = 0; j < 3; j++) {
        double x = r[0][j], y = r[1][j], z = r[2][j];

        rows[0][j] = z - (lens.focal[1] * y + lens.center[1] * z) / 240.0;
        rows[1][j] = z - (lens.focal[0] * x + lens.center[0] * z) / 320.0;
        rows[2][j] = 0.0;
        rows[3][j] = z;
    }
    rows[0][3] = left[2] - (lens.focal[1] * left[1] + lens.center[1] * left[2]) / 240.0;
    rows[1][3] = left[2] - (lens.focal[0] * left[0] + lens.center[0] * left[2]) / 320.0;
    rows[2][3] = -NEAR;
    rows[3][3] = left[2];
    b.world_bad = !sendable(b.camera[0], b.camera[1], b.camera[2]);
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            b.world_place[i * 4 + j] = (float)rows[i][j];
        }
        b.world_bad |= !sendable(b.world_place[i * 4], b.world_place[i * 4 + 1],
                                 b.world_place[i * 4 + 2]) ||
                       !sendable(b.world_place[i * 4 + 3], 0.0F, 0.0F);
    }
    /* the view's z row, as a world direction, at 4 NEAR ahead */
    double length = sqrt(r[2][0] * r[2][0] + r[2][1] * r[2][1] + r[2][2] * r[2][2]);

    for (int j = 0; j < 3; j++) {
        b.ahead[j] = length > 0.0 ? (float)(r[2][j] / length * 4.0 * NEAR) : 0.0F;
    }
}

/* place's rows for a batch: the picture's for a world batch, else the
 * identity, its corners placed on the CPU */
void set_place(const Backend &b, bool world)
{
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float *m = world ? b.world_place : identity;

    for (int i = 0; i < 4; i++) {
        C3D_FVUnifSet(GPU_VERTEX_SHADER, b.place_uniform + i, m[i * 4], m[i * 4 + 1],
                      m[i * 4 + 2], m[i * 4 + 3]);
    }
}

/* a batch as render places it: its corners' first in the GPU's buffer */
struct Placed {
    const pc::Batch *batch;
    uint32_t first, count;
};

bool in_play()
{
    return game_mode == 4 || game_mode == 5 || game_mode == 9;
}

/* a HUD corner on the bottom screen: kept at its corner of the picture,
 * HUD_SCALE as large, in the bottom screen's clip space */
inline void place_bottom(const pc::Vertex &v, bool right, bool lower, Corner &out)
{
    float x = right ? BOTTOM_W - (640.0F - v.at[0]) * HUD_SCALE : v.at[0] * HUD_SCALE;
    float y = lower ? BOTTOM_H - (480.0F - v.at[1]) * HUD_SCALE : v.at[1] * HUD_SCALE;
    float z = v.at[2] > NEAR ? v.at[2] : NEAR;

    out.at[0] = 1.0F - y / (BOTTOM_H / 2.0F);
    out.at[1] = 1.0F - x / (BOTTOM_W / 2.0F);
    out.at[2] = -NEAR / z;
    out.at[3] = 1.0F;
    out.uv[0] = v.uv[0];
    out.uv[1] = v.uv[1];
    out.color = v.base;
}

/* draw the placed batches, under an eye's separation. the screen's own
 * draws, the 2D layer, stand at the screen's depth */
/* the GPU's command buffer, which C3D_Init allocates from linear memory.
 * libctru's GPUCMD_Add stops the program where a frame passes its end, which
 * Emerald Coast did on a console with the 3D slider up, its top screen's
 * batches sent once for each eye. a frame takes the buffer to CMDBUF_FULL at
 * most, and drops the batches past it, which shows as a frame's missing
 * geometry and not a stop */
constexpr uint32_t CMDBUF_BYTES = C3D_DEFAULT_CMDBUF_SIZE * 12;
/* an Old 3DS's: the stages' frames took at most 13% of CMDBUF_BYTES with the
 * slider down (Azahar), some 800 KB with both eyes, 64% of this */
constexpr uint32_t CMDBUF_BYTES_OLD = C3D_DEFAULT_CMDBUF_SIZE * 5;
constexpr float CMDBUF_FULL = 0.95F;
uint32_t dropped_batches;
float cmdbuf_peak;
/* Distinct from the GPU command buffer: the frame's corner buffer can
 * truncate the scene before any of those draw commands are emitted. */
std::atomic<uint32_t> geometry_overflow_pictures{0};
std::atomic<uint32_t> geometry_overflow_batches{0};
/* the batches' draws and their state's changes since the log last read them:
 * draws, textures bound, combiners, blends, depths */
uint64_t batch_counts[5];

/* The same register writes as citro3d's C3D_DrawArrays, in the same order
 * (devkitPro/citro3d, source/drawArrays.c).
 * The first draw goes through that public function and checks its actual
 * packet before enabling this path. No framebuffer changes within
 * draw_batches, so its DrawUsed flag stays set by that first draw.
 * State and uniform updates still run before every subsequent packet. */
void draw_triangles(uint32_t *packet, bool &ready, uint32_t first, uint32_t count,
                    bool uniforms_changed)
{
    packet[6] = count;
    packet[8] = first;
    if (!ready) {
        C3D_DrawArrays(GPU_TRIANGLES, (int)first, (int)count);
        ready = gpuCmdBufOffset >= 22 &&
                memcmp(gpuCmdBuf + gpuCmdBufOffset - 22, packet, 22 * sizeof(uint32_t)) == 0;
        static bool reported = false;
        if (!reported) {
            fprintf(stderr, "engine: triangle draw packet %s\n",
                    ready ? "matched, bulk submission enabled" : "differs, using citro3d");
            reported = true;
        }
        return;
    }
    sa3ds_uniforms_unchanged = !uniforms_changed;
    C3Di_UpdateContext();
    sa3ds_uniforms_unchanged = 0;
    if (gpuCmdBufOffset + 22 <= gpuCmdBufSize) {
        memcpy(gpuCmdBuf + gpuCmdBufOffset, packet, 22 * sizeof(uint32_t));
        gpuCmdBufOffset += 22;
    }
}

/* a single-sided face that turns away goes, as the PC's raster drops it: its
 * front winds counter-clockwise on the screen, y up. place's turn of the
 * picture onto the GPU's axes keeps a winding, as Mtx_PerspTilt's does.
 * without it, a translucent shape showed its inside through its outside.
 * the bottom screen's HUD, which place_bottom moves, culls nothing */
/* Per-frame cache of computed resident_rows() matrices keyed by s.reserved
 * (world_index). With texture-first opaque sorting (and 3D dual-eye), each
 * world_index is referenced across multiple texture groups; caching avoids
 * repeating 4x3 * 4x4 VFP multiplies and NaN checks on Core 1. */
struct ResidentRowEntry {
    uint32_t gen = 0;
    uint8_t ok = 0;
    uint8_t has_env = 0;
    float rows[28];
};
std::vector<ResidentRowEntry> resident_row_cache;
uint32_t resident_row_gen = 0;

const float *cached_resident_rows(const Backend &b, uint32_t world_idx, bool need_env)
{
    if (world_idx >= resident_row_cache.size()) {
        resident_row_cache.resize(world_idx + 1U);
    }
    ResidentRowEntry &e = resident_row_cache[world_idx];

    if (e.gen == resident_row_gen && (!need_env || e.has_env)) {
        return e.ok ? e.rows : nullptr;
    }
    e.gen = resident_row_gen;
    e.has_env = need_env ? 1U : 0U;
    e.ok = resident_rows(b, b.scene.resident_world(world_idx),
                         b.scene.resident_light(world_idx), e.rows, need_env)
               ? 1U
               : 0U;
    return e.ok ? e.rows : nullptr;
}

void draw_batches(Backend &b, const std::vector<Placed> &placed, float separation,
                  bool culls)
{
    /* the state the last batch set, so a batch sets only what differs: each
     * of citro3d's calls marks state the next draw sends the GPU again */
    float shown = NAN;
    int placed_world = -1;
    /* the resident draw in hand: its rows, and whether the GPU can take them */
    bool resident_bad = false;
    const float *resident_made = nullptr;
    uint32_t bound = UINT32_MAX, sampled = UINT32_MAX, combined = UINT32_MAX;
    uint32_t blended = UINT32_MAX, tested = UINT32_MAX, alpha_tested = UINT32_MAX;
    bool packet_ready = false;
    uint32_t packet[] = {
        GPU_TRIANGLES, GPUCMD_HEADER(0, 2, GPUREG_PRIMITIVE_CONFIG),
        1, GPUCMD_HEADER(0, 15, GPUREG_RESTART_PRIMITIVE),
        0x80000000, GPUCMD_HEADER(0, 15, GPUREG_INDEXBUFFER_CONFIG),
        0, GPUCMD_HEADER(0, 15, GPUREG_NUMVERTICES),
        0, GPUCMD_HEADER(0, 15, GPUREG_VERTEX_OFFSET),
        1, GPUCMD_HEADER(0, 1, GPUREG_GEOSTAGE_CONFIG2),
        0, GPUCMD_HEADER(0, 1, GPUREG_START_DRAW_FUNC0),
        1, GPUCMD_HEADER(0, 15, GPUREG_DRAWARRAYS),
        1, GPUCMD_HEADER(0, 1, GPUREG_START_DRAW_FUNC0),
        0, GPUCMD_HEADER(0, 1, GPUREG_GEOSTAGE_CONFIG2),
        1, GPUCMD_HEADER(0, 15, GPUREG_VTX_FUNC)
    };
    int culled = 0;
    bool lit_bound = false; /* the lit shader's program and buffers are bound */
    bool palette_bound = false;
    int env_sent = -1; /* the sel last sent: 0 the mesh's uv, 1 the env map's */
    bool color_sent = false;
    float last_matclr[4] = {}, last_ramp[4] = {};
    const uint32_t cmdbuf_limit = static_cast<uint32_t>(gpuCmdBufSize * CMDBUF_FULL);
    constexpr uint32_t MAX_BURST_TAIL = 44;
    bool burst_prefix_ready = false;
    uint32_t burst_tex_w1 = 0, burst_tex_w7 = 0, burst_tail_len = 0;
    uint32_t burst_tail[MAX_BURST_TAIL]{};
    bool lit_burst_prefix_ready = false;
    uint32_t lit_burst_tex_w1 = 0, lit_burst_tex_w7 = 0, lit_burst_tail_len = 0;
    uint32_t lit_burst_tail[MAX_BURST_TAIL]{};
    bool resident_env_ready = false;

    for (size_t idx = 0; idx < placed.size(); idx++) {
        const Placed &p = placed[idx];
        if (p.count == 0) {
            continue;
        }
        const pc::Batch &batch = *p.batch;
        const pc::State &s = batch.state;
        bool lit = (s.flags & pc::BATCH_RESIDENT) != 0;
        bool program_switched = false;

        if (lit != lit_bound) {
            /* each program keeps its own uniforms' places: the next batch
             * sets them all again */
            C3D_BindProgram(lit ? &b.lit_program : &b.program);
            C3D_SetAttrInfo(lit ? &b.lit_attributes : &b.attributes);
            C3D_SetBufInfo(lit ? &b.lit_buffers : &b.buffers);
            if (lit && b.palette_made && !palette_bound) {
                C3D_TexBind(1, &b.palette_tex);
                palette_bound = true;
            }
            lit_bound = lit;
            program_switched = true;
            env_sent = -1;
            color_sent = false;
            placed_world = -1;
            resident_env_ready = false;
            shown = NAN;
            combined = UINT32_MAX;
        }
        float shift = s.flags & pc::BATCH_SCREEN ? 0.0F : separation;
        int world = (s.flags & pc::BATCH_SCREEN) ? 0 : 1;

        if (world && b.world_bad) {
            continue;
        }

        bool uniforms_changed = program_switched;
        bool resident_due = false;
        bool need_env = (s.flags & pc::BATCH_ENV) != 0;
        if (s.flags & pc::BATCH_RESIDENT) {
            /* each resident draw's own rows; the next batch sets its own. a
             * draw whose rows the GPU can't take goes undrawn, as guard
             * collapses a placed triangle it can't take */
            if (placed_world != 2 + (int)s.reserved || (need_env && !resident_env_ready)) {
                resident_due = true;
                placed_world = 2 + (int)s.reserved;
                resident_env_ready = need_env;
                resident_made = cached_resident_rows(b, s.reserved, need_env);
                resident_bad = resident_made == nullptr;
                if (resident_bad) {
                    unsent_triangles += p.count / 3;
                }
            }
            if (resident_bad) {
                continue;
            }
        } else if (world != placed_world) {
            set_place(b, world != 0);
            placed_world = world;
            uniforms_changed = true;
        }
        if (shift != shown) {
            C3D_FVUnifSet(GPU_VERTEX_SHADER, lit ? b.lit_eye : b.eye_uniform, shift,
                          STEREO_CONVERGENCE, 0.0F, 0.0F);
            shown = shift;
            uniforms_changed = true;
        }
        bool textured = s.texture != 0 && s.texture <= b.textures.size() &&
                        b.textures[s.texture - 1].live;

        if (textured && (s.texture != bound || s.sample != sampled)) {
            Texture &trec = b.textures[s.texture - 1];
            C3D_Tex *tex = &trec.tex;

            if (s.sample != trec.last_sample) {
                GPU_TEXTURE_FILTER_PARAM filter =
                    (s.sample & pc::SAMPLE_FILTER) == SA_FILTER_POINT ? GPU_NEAREST
                                                                      : GPU_LINEAR;

                C3D_TexSetFilter(tex, filter, filter);
                C3D_TexSetWrap(tex,
                               wrap(s.sample, pc::SAMPLE_CLAMP_U, pc::SAMPLE_FLIP_U),
                               wrap(s.sample, pc::SAMPLE_CLAMP_V, pc::SAMPLE_FLIP_V));
                trec.commands.words[3] = tex->param;
                trec.last_sample = s.sample;
            }
            C3D_TexBind(0, tex);
            batch_counts[1]++;
            bound = s.texture;
            sampled = s.sample;
        }
        uint32_t combine_key = (s.flags & (pc::BATCH_DECAL | pc::BATCH_OPAQUE | pc::BATCH_WHITE | pc::BATCH_CUTOUT)) |
                               (textured ? 1U << 31 : 0) | (lit ? 1U << 30 : 0);
        bool combine_changed = combine_key != combined;

        if (combine_changed) {
            batch_counts[2]++;
            combine(s.flags, textured, lit);
            combined = combine_key;
        }
        uint32_t atest = (s.flags & pc::BATCH_CUTOUT) ? 1U : 0U;

        if (atest != alpha_tested) {
            C3D_AlphaTest(atest != 0, GPU_GEQUAL, atest != 0 ? 128 : 0);
            alpha_tested = atest;
        }
        uint32_t blend_key = s.blend ? 0x10000U | s.src << 8 | s.dst : 0;

        if (blend_key != blended) {
            batch_counts[3]++;
            if (s.blend) {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                               blend_factor(s.src, true), blend_factor(s.dst, false),
                               blend_factor(s.src, true), blend_factor(s.dst, false));
            } else {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO,
                               GPU_ONE, GPU_ZERO);
            }
            blended = blend_key;
        }
        /* a blend's triangles come farthest first, and write no depth, as
         * the PC's blend list writes none: one written would cut the rest of
         * the blend that lies behind it out where the sort put it first */
        bool writes = s.depth_write && !s.blend;
        uint32_t depth_key = (uint32_t)s.depth << 1 | writes;

        if (depth_key != tested) {
            batch_counts[4]++;
            C3D_DepthTest(true, depth_func(s.depth), writes ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
            tested = depth_key;
        }
        int cull = culls && s.cull;

        if (cull != culled) {
            C3D_CullFace(cull ? GPU_CULL_BACK_CCW : GPU_CULL_NONE);
            culled = cull;
        }
        if (gpuCmdBufOffset >= cmdbuf_limit) {
            dropped_batches += (uint32_t)(&placed.back() - &p) + 1;
            break;
        }
        /* The descriptor is borrowed only while this draw updates context;
         * no pointer into the texture vector survives a resource change. */
        if (textured) {
            Texture &texture = b.textures[s.texture - 1];

            texture.commands.words[3] = texture.tex.param;
            sa3ds_bound_texture = &texture.tex;
            sa3ds_bound_texture_commands = &texture.commands;
        }
        if (resident_due) {
            send_resident_uniforms(b, resident_made, resident_env_ready);
            resident_due = false;
        }
        if (lit && env_sent != (need_env ? 1 : 0)) {
            env_sent = need_env ? 1 : 0;
            send_resident_sel(b, need_env);
        }
        if (lit && (s.flags & pc::BATCH_WHITE)) {
            const float *mc = b.scene.resident_matclr(s.reserved);
            const float *rm = b.scene.resident_ramp(s.reserved);

            if (!color_sent || memcmp(last_matclr, mc, sizeof last_matclr) != 0 ||
                memcmp(last_ramp, rm, sizeof last_ramp) != 0) {
                send_resident_color(b, mc, rm);
                memcpy(last_matclr, mc, sizeof last_matclr);
                memcpy(last_ramp, rm, sizeof last_ramp);
                color_sent = true;
            }
        }
        uint32_t before_draw = gpuCmdBufOffset;
        draw_triangles(packet, packet_ready, p.first, p.count, uniforms_changed);
        sa3ds_bound_texture = nullptr;
        sa3ds_bound_texture_commands = nullptr;
        batch_counts[0]++;
        /* Burst consecutive textured draws (placed world, 2D screen/menu/HUD,
         * and same-world resident, each with its own self-calibrated command
         * tail so citro3d's exact texture-status + unit-1 palette words are
         * preserved). STATE_FLAGS_MASK includes BATCH_SCREEN so screen and
         * world draws never mix inside a burst. */
        if (textured && packet_ready &&
            p.count != 0 && p.count % 3 == 0) {
            bool &b_ready = lit ? lit_burst_prefix_ready : burst_prefix_ready;
            uint32_t &b_w1 = lit ? lit_burst_tex_w1 : burst_tex_w1;
            uint32_t &b_w7 = lit ? lit_burst_tex_w7 : burst_tex_w7;
            uint32_t &b_tlen = lit ? lit_burst_tail_len : burst_tail_len;
            uint32_t *b_tail = lit ? lit_burst_tail : burst_tail;

            /* Only calibrate the burst tail when citro3d emitted ONLY the
             * texture bind (8 words) + texunit config/clear/lod (6 words) +
             * draw packet (22 words) = 36 words total (tlen == 28), never when
             * combine() also emitted TexEnv registers into the tail. */
            if (!b_ready && !combine_changed && gpuCmdBufOffset == before_draw + 36) {
                uint32_t total = 36;
                uint32_t tlen = 28;
                const uint32_t *prefix = gpuCmdBuf + before_draw;
                const Texture &cur_tex = b.textures[s.texture - 1];

                if (cur_tex.live && cur_tex.tex.data != nullptr &&
                    cur_tex.tex.data == cur_tex.commands.data &&
                    memcmp(prefix, cur_tex.commands.words, sizeof cur_tex.commands.words) == 0 &&
                    memcmp(prefix + total - 22, packet, 22 * sizeof(uint32_t)) == 0) {
                    b_w1 = cur_tex.commands.words[1];
                    b_w7 = cur_tex.commands.words[7];
                    b_tlen = tlen;
                    memcpy(b_tail, prefix + 8, tlen * sizeof(uint32_t));
                    b_ready = true;
                }
            }
            if (b_ready && idx + 1 < placed.size() &&
                gpuCmdBufOffset >= 22 &&
                memcmp(gpuCmdBuf + gpuCmdBufOffset - 22, packet, 22 * sizeof(uint32_t)) == 0) {
                constexpr uint32_t STATE_FLAGS_MASK =
                    pc::BATCH_RESIDENT | pc::BATCH_SCREEN | pc::BATCH_DECAL |
                    pc::BATCH_OPAQUE | pc::BATCH_ENV | pc::BATCH_WHITE |
                    pc::BATCH_CUTOUT;
                const uint32_t burst_words = 8 + b_tlen;
                const uint32_t draw_off = b_tlen - 22;
                const uint32_t count_off = burst_words - 16;
                const uint32_t first_off = burst_words - 14;
                uint32_t last_first = p.first;
                uint32_t last_count = p.count;
                uint32_t cur_reserved = s.reserved;
                uint32_t burst_draws = 0;
                uint32_t burst_binds = 0;
                struct Words8 {
                    uint32_t w[8];
                };
                struct Words22 {
                    uint32_t w[22];
                };
                struct Words28 {
                    uint32_t w[28];
                };

                while (idx + 1 < placed.size()) {
                    const Placed &np = placed[idx + 1];
                    const pc::State &ns = np.batch->state;

                    if (((ns.flags ^ s.flags) & STATE_FLAGS_MASK) != 0 ||
                        ns.texture == 0 || ns.texture > b.textures.size() ||
                        ns.blend != s.blend || ns.src != s.src || ns.dst != s.dst ||
                        ns.depth != s.depth || ns.depth_write != s.depth_write ||
                        ns.cull != s.cull || np.count == 0 || np.count % 3 != 0) {
                        break;
                    }
                    const bool world_changed = lit && ns.reserved != cur_reserved;
                    const bool tex_same = (ns.texture == bound && ns.sample == sampled);

                    if (world_changed) {
                        const bool need_color = (s.flags & pc::BATCH_WHITE) != 0;
                        const float *nmc = need_color ? b.scene.resident_matclr(ns.reserved) : nullptr;
                        const float *nrm = need_color ? b.scene.resident_ramp(ns.reserved) : nullptr;
                        const bool color_changed =
                            need_color && (!color_sent ||
                                           memcmp(last_matclr, nmc, sizeof last_matclr) != 0 ||
                                           memcmp(last_ramp, nrm, sizeof last_ramp) != 0);
                        const uint32_t need_words =
                            (need_env ? 34U : 26U) + (color_changed ? 16U : 0U) +
                            (tex_same ? 22U : burst_words);

                        if (gpuCmdBufOffset + need_words >= cmdbuf_limit) {
                            break;
                        }
                        const float *nm = cached_resident_rows(b, ns.reserved, need_env);

                        if (nm == nullptr) {
                            break;
                        }
                        resident_made = nm;
                        send_resident_uniforms(b, resident_made, need_env);
                        if (color_changed) {
                            send_resident_color(b, nmc, nrm);
                            memcpy(last_matclr, nmc, sizeof last_matclr);
                            memcpy(last_ramp, nrm, sizeof last_ramp);
                            color_sent = true;
                        }
                        cur_reserved = ns.reserved;
                        placed_world = 2 + (int)cur_reserved;
                        resident_env_ready = need_env;
                    }
                    if (tex_same) {
                        if (!world_changed &&
                            np.first == last_first + last_count &&
                            last_count <= 65535U - np.count && np.count <= 65535U) {
                            gpuCmdBuf[gpuCmdBufOffset - 16] += np.count;
                            last_count += np.count;
                            idx++;
                            continue;
                        }
                        if (gpuCmdBufOffset + 22 >= cmdbuf_limit) {
                            break;
                        }
                        uint32_t *dst = gpuCmdBuf + gpuCmdBufOffset;
                        *reinterpret_cast<Words22 *>(dst) =
                            *reinterpret_cast<const Words22 *>(b_tail + draw_off);
                        dst[6] = np.count;
                        dst[8] = np.first;
                        gpuCmdBufOffset += 22;
                        last_first = np.first;
                        last_count = np.count;
                        burst_draws++;
                        idx++;
                        continue;
                    }
                    if (gpuCmdBufOffset + burst_words >= cmdbuf_limit) {
                        break;
                    }
                    Texture &nt = b.textures[ns.texture - 1];

                    if (!nt.burst_ok) {
                        if (!nt.live || nt.tex.data == nullptr ||
                            nt.tex.data != nt.commands.data ||
                            nt.commands.words[0] != nt.tex.border ||
                            nt.commands.words[2] != nt.tex.dim ||
                            nt.commands.words[4] != nt.tex.lodParam) {
                            break;
                        }
                        nt.burst_ok = 1;
                    }
                    if (nt.commands.words[1] != b_w1 || nt.commands.words[7] != b_w7) {
                        break;
                    }
                    if (ns.sample != nt.last_sample) {
                        GPU_TEXTURE_FILTER_PARAM nfilter =
                            (ns.sample & pc::SAMPLE_FILTER) == SA_FILTER_POINT ? GPU_NEAREST
                                                                               : GPU_LINEAR;
                        C3D_TexSetFilter(&nt.tex, nfilter, nfilter);
                        C3D_TexSetWrap(&nt.tex,
                                       wrap(ns.sample, pc::SAMPLE_CLAMP_U, pc::SAMPLE_FLIP_U),
                                       wrap(ns.sample, pc::SAMPLE_CLAMP_V, pc::SAMPLE_FLIP_V));
                        nt.commands.words[3] = nt.tex.param;
                        nt.last_sample = ns.sample;
                    }
                    uint32_t *dst = gpuCmdBuf + gpuCmdBufOffset;
                    *reinterpret_cast<Words8 *>(dst) =
                        *reinterpret_cast<const Words8 *>(nt.commands.words);
                    if (b_tlen == 28) {
                        *reinterpret_cast<Words28 *>(dst + 8) =
                            *reinterpret_cast<const Words28 *>(b_tail);
                    } else {
                        memcpy(dst + 8, b_tail, b_tlen * sizeof(uint32_t));
                    }
                    dst[count_off] = np.count;
                    dst[first_off] = np.first;
                    gpuCmdBufOffset += burst_words;
                    bound = ns.texture;
                    sampled = ns.sample;
                    last_first = np.first;
                    last_count = np.count;
                    burst_draws++;
                    burst_binds++;
                    idx++;
                }
                if (burst_binds != 0) {
                    C3D_TexBind(0, &b.textures[bound - 1].tex);
                    batch_counts[1] += burst_binds;
                }
                batch_counts[0] += burst_draws;
            }
        }
    }
    /* the next caller draws placed corners under the plain shader */
    if (alpha_tested == 1U) {
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
    }
    if (lit_bound) {
        C3D_BindProgram(&b.program);
        C3D_SetAttrInfo(&b.attributes);
        C3D_SetBufInfo(&b.buffers);
    }
}

/* the bottom screen's backdrop under its HUD: a plain gradient, the game's
 * deep blue at the top to a lighter blue at the bottom, as six corners from
 * at. it returns the corner after them */
constexpr uint32_t BACKDROP_TOP = 0xff401c08;    /* RGBA bytes: 08 1c 40 */
constexpr uint32_t BACKDROP_BOTTOM = 0xffa0581c; /* RGBA bytes: 1c 58 a0 */

uint32_t backdrop(Backend &b, uint32_t at)
{
    static const int order[6][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};

    if (at + 6 > most_corners) {
        return at;
    }
    for (int k = 0; k < 6; k++) {
        Corner &c = b.corners[at + k];
        int i = order[k][0], j = order[k][1];

        c.at[0] = j ? -1.0F : 1.0F;
        c.at[1] = i ? -1.0F : 1.0F;
        c.at[2] = -NEAR;
        c.at[3] = 1.0F;
        c.uv[0] = 0.0F;
        c.uv[1] = 0.0F;
        c.color = j ? BACKDROP_BOTTOM : BACKDROP_TOP;
    }
    return at + 6;
}

/* the first pad's VMU, on the bottom screen where the HUD stays on top: the
 * last picture the game wrote (engine/native/lcd.c), from the game's thread
 * into one of two buffers, which the drawing reads whole */
constexpr int VMU_W = 48, VMU_H = 32, VMU_BYTES = VMU_W * VMU_H / 8;
/* Packed RGBA. Approximate the reflective LCD in daylight. */
constexpr uint32_t VMU_SHELL = 0xffd5dcde;
constexpr uint32_t VMU_GROUND = 0xffb6c7a8;
constexpr uint32_t VMU_INK = 0xff452638;
/* Presentation only. The VMU's original 1-bit image stays intact. */
constexpr const char *VMU_PREF = "sdmc:/sa3ds/vmu-display.txt";
std::atomic<bool> vmu_digital{false};

void toggle_vmu_display()
{
    bool digital = !vmu_digital.load();

    vmu_digital.store(digital);
    if (FILE *file = fopen(VMU_PREF, "wb")) {
        int written = fputs(digital ? "digital" : "lcd", file);

        if (fclose(file) == 0 && written >= 0) {
            return;
        }
    }
    fprintf(stderr, "sa3ds: VMU display changed for this session only\n");
}

uint8_t vmu_pictures[2][VMU_BYTES];
volatile int vmu_latest = -1;

extern "C" void sa3ds_vmu_show(const uint8_t *bitmap)
{
    int next = vmu_latest == 0 ? 1 : 0;

    memcpy(vmu_pictures[next], bitmap, VMU_BYTES);
    __sync_synchronize();
    vmu_latest = next;
}

/* whether the game has a VMU screen to show (front.c set the hook) */
extern "C" void (*native_vmu_show)(const uint8_t *bitmap);
bool native_vmu_show_on()
{
    return native_vmu_show != nullptr;
}

/* a rectangle of the bottom screen, as six corners onto out: x and y its
 * pixels from the top left, u and v its texture's from the top left */
void bottom_quad(std::vector<Corner> &out, float x0, float y0, float x1, float y1,
                 uint32_t color, float u0 = 0.0F, float v0 = 0.0F, float u1 = 0.0F,
                 float v1 = 0.0F)
{
    static const int order[6][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};

    for (int k = 0; k < 6; k++) {
        Corner c;
        bool right = order[k][0] != 0, lower = order[k][1] != 0;
        float x = right ? x1 : x0, y = lower ? y1 : y0;

        c.at[0] = 1.0F - y / (BOTTOM_H / 2.0F);
        c.at[1] = 1.0F - x / (BOTTOM_W / 2.0F);
        c.at[2] = -NEAR;
        c.at[3] = 1.0F;
        c.uv[0] = right ? u1 : u0;
        c.uv[1] = lower ? v1 : v0;
        c.color = color;
        out.push_back(c);
    }
}

/* the VMU at dot bottom pixels a pixel, its screen's top at top, centred
 * across: its shell, its screen's ground, and a rectangle for each run of
 * lit pixels in a row */
void vmu_rects(std::vector<Corner> &flat, float dot, float top, const uint8_t *picture, bool digital)
{
    float left = (BOTTOM_W - VMU_W * dot) / 2.0F;
    float right = left + VMU_W * dot, bottom = top + VMU_H * dot;
    float pad = dot * 4.0F;

    /* Keep the LCD at integral scale, with the lip outside the active picture. */
    auto frame = [&](float margin, float offset, uint32_t color) {
        bottom_quad(flat, left - margin, top - margin + offset,
                    right + margin, bottom + margin + offset, color);
    };
    frame(pad, 2, 0xff838588);
    frame(pad, 0, VMU_SHELL);
    frame(9, 1, 0xffefefee);
    frame(9, 0, 0xff747170);
    frame(7, 0, 0xff433e3c);
    frame(5, 1, digital ? 0xffeeeeee : 0xff899980);
    frame(4, 2, digital ? 0xffffffff : VMU_GROUND);
    for (int y = 0; picture && y < VMU_H; y++) {
        for (int x = 0; x < VMU_W;) {
            if (!(picture[(y * VMU_W + x) / 8] >> (7 - x % 8) & 1)) {
                x++;
                continue;
            }
            int run = x;

            while (run < VMU_W && (picture[(y * VMU_W + run) / 8] >> (7 - run % 8) & 1)) {
                run++;
            }
            bottom_quad(flat, left + x * dot, top + y * dot, left + run * dot,
                        top + (y + 1) * dot, digital ? 0xff000000 : VMU_INK);
            x = run;
        }
    }
}

/* the garden's menu (garden_view.h): the game's thread hands over its view
 * of the garden's Chao each frame, through two buffers as the VMU's
 * pictures. a tap picks the tab and the Chao (sa_input_sample) */
sa1_garden_view garden_views[2];
volatile int garden_latest = -1;
enum { TAB_VMU, TAB_CHAO, TAB_ADVENTURE, TAB_SHOP, TABS };
volatile int garden_tab = TAB_VMU, garden_pick = 0;
/* settings.txt's "gardentab N": the tab a garden's menu starts on */
extern "C" void sa3ds_garden_tab(int tab)
{
    garden_tab = tab < 0 ? 0 : tab >= TABS ? TABS - 1 : tab;
}

extern "C" void sa3ds_garden_publish(const sa1_garden_view *view)
{
    int next = garden_latest == 0 ? 1 : 0;

    garden_views[next] = *view;
    __sync_synchronize();
    garden_latest = next;
}

const sa1_garden_view *garden_now()
{
    int latest = garden_latest;

    __sync_synchronize();
    return latest < 0 || garden_views[latest].garden < 0 ? nullptr : &garden_views[latest];
}

/* the letters' texture: font5x7.h's 64, sixteen to a row of cells 8 texels
 * square, white where a letter's pixel is and clear elsewhere, in the
 * PICA200's 8 by 8 tiles. seen in Azahar, bottom_text's v of 1 at a cell
 * row's top reads the first tiles' first rows */
constexpr int FONT_TEX_W = 128, FONT_TEX_H = 32;
C3D_Tex font_tex;
bool font_made = false;

void make_font()
{
    if (font_made || !C3D_TexInit(&font_tex, FONT_TEX_W, FONT_TEX_H, GPU_RGBA8)) {
        return;
    }
    C3D_TexSetFilter(&font_tex, GPU_NEAREST, GPU_NEAREST);
    uint32_t *texels = static_cast<uint32_t *>(font_tex.data);

    for (int y = 0; y < FONT_TEX_H; y++) {
        for (int x = 0; x < FONT_TEX_W; x++) {
            int letter = (y / 8) * 16 + x / 8, gx = x % 8, gy = y % 8;
            bool on = gx < 5 && gy < 7 && (font5x7[letter][gy] >> (4 - gx) & 1);
            /* as bottom_text's v takes the cells, from the top: so a sample
             * at 1 - y / height reads row y of tile row y / 8 */
            uint32_t tile = (y >> 3) * (FONT_TEX_W >> 3) + (x >> 3);
            uint32_t morton = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 |
                              (x & 4) << 2 | (y & 4) << 3;

            texels[tile * 64 + morton] = on ? 0xffffffffU : 0;
        }
    }
    C3D_TexFlush(&font_tex);
    font_made = true;
}

/* text at x, y (its top left), each letter scale bottom pixels a pixel and
 * 6 scale apart. lower case shows as upper, and a letter past the font as
 * a space. it returns the x after the last */
float bottom_text(std::vector<Corner> &text, float x, float y, int scale, uint32_t color,
                  const char *s)
{
    /* on whole pixels: a letter half a pixel across samples its texels at
     * their edges, and the nearest takes the neighbour's */
    x = floorf(x + 0.5F);
    y = floorf(y + 0.5F);
    for (; *s; s++, x += 6.0F * scale) {
        int c = (unsigned char)*s;

        c = c >= 'a' && c <= 'z' ? c - 32 : c;
        if (c <= 32 || c > 95) {
            continue;
        }
        int letter = c - 32, cx = letter % 16, cy = letter / 16;
        float u0 = cx * 8.0F / FONT_TEX_W, u1 = (cx * 8.0F + 5.0F) / FONT_TEX_W;
        float v0 = 1.0F - cy * 8.0F / FONT_TEX_H, v1 = 1.0F - (cy * 8.0F + 7.0F) / FONT_TEX_H;

        bottom_quad(text, x, y, x + 5.0F * scale, y + 7.0F * scale, color, u0, v0, u1, v1);
    }
    return x;
}

float text_width(const char *s, int scale)
{
    return strlen(s) * 6.0F * scale - scale;
}

/* RGBA bytes, as Corner.color holds them */
constexpr uint32_t MENU_BAR = 0xff771c06;
constexpr uint32_t MENU_TAB = 0xff96391a;
constexpr uint32_t MENU_TAB_ON = 0xff30dfff;
constexpr uint32_t MENU_WHITE = 0xffffffff;
constexpr uint32_t MENU_GOLD = 0xff20d0f5;    /* f5 d0 20 */
constexpr uint32_t MENU_TRACK = 0xff483020;   /* 20 30 48 */
constexpr uint32_t MENU_GROUND = 0xff581803;
constexpr float MENU_BAR_H = 28.0F;
/* the Chao page's arrows, which a tap within takes */
constexpr float ARROW_Y0 = 34.0F, ARROW_Y1 = 60.0F, ARROW_W = 40.0F;

const char *const chao_type_names[] = {"CHILD", "NORMAL", "SWIM", "FLY", "RUN",
                                       "POWER", "CHAOS",  "EGG",  "NONE", "PARTNER"};

/* a bar of value out of most, w wide, at x, y */
void menu_bar(std::vector<Corner> &flat, float x, float y, float w, float h, int value, int most,
              uint32_t color)
{
    float fill = value <= 0 ? 0.0F : value >= most ? w : w * value / most;

    bottom_quad(flat, x, y, x + w, y + h, MENU_TRACK);
    if (fill > 0.0F) {
        bottom_quad(flat, x, y, x + fill, y + h, color);
    }
}

/* the Chao page: the picked Chao's name between arrows, its type, age and
 * HP, its four skills of 9999, then its hunger and sleep of 200 and its
 * strongest feeling */
void chao_page(std::vector<Corner> &flat, std::vector<Corner> &text, const sa1_garden_view &view)
{
    char line[48];

    if (view.count == 0) {
        const char *none = "NO CHAO HERE";

        bottom_text(text, (BOTTOM_W - text_width(none, 2)) / 2.0F, 110.0F, 2, MENU_WHITE, none);
        return;
    }
    int pick = garden_pick % view.count;
    const sa1_garden_chao &c = view.chao[pick < 0 ? 0 : pick];

    bottom_quad(flat, 6.0F, ARROW_Y0, 6.0F + ARROW_W, ARROW_Y1, MENU_TAB);
    bottom_quad(flat, BOTTOM_W - 6.0F - ARROW_W, ARROW_Y0, BOTTOM_W - 6.0F, ARROW_Y1, MENU_TAB);
    bottom_text(text, 6.0F + (ARROW_W - 10.0F) / 2.0F, 40.0F, 2, MENU_WHITE, "<");
    bottom_text(text, BOTTOM_W - 6.0F - ARROW_W + (ARROW_W - 10.0F) / 2.0F, 40.0F, 2, MENU_WHITE,
                ">");
    const char *name = c.name[0] ? c.name : "(NO NAME)";

    bottom_text(text, (BOTTOM_W - text_width(name, 2)) / 2.0F, 40.0F, 2, MENU_WHITE, name);
    snprintf(line, sizeof line, "%d/%d", pick + 1, view.count);
    bottom_text(text, (BOTTOM_W - text_width(line, 1)) / 2.0F, 58.0F, 1, MENU_GOLD, line);
    snprintf(line, sizeof line, "%s  AGE %ld  HP %u/%u",
             c.type < sizeof chao_type_names / sizeof *chao_type_names ? chao_type_names[c.type]
                                                                        : "?",
             (long)c.age, c.hp, c.hp_max);
    bottom_text(text, (BOTTOM_W - text_width(line, 1)) / 2.0F, 72.0F, 1, MENU_WHITE, line);

    static const char *const skill_names[4] = {"SWIM", "FLY", "RUN", "POWER"};
    static const uint32_t skill_colors[4] = {0xffffa040, 0xffff70b0, 0xff60d060, 0xff4060ff};

    for (int i = 0; i < 4; i++) {
        float y = 90.0F + i * 22.0F;

        bottom_text(text, 12.0F, y, 2, MENU_GOLD, skill_names[i]);
        menu_bar(flat, 80.0F, y + 1.0F, 160.0F, 12.0F, c.skills[i], 9999, skill_colors[i]);
        snprintf(line, sizeof line, "%u", c.skills[i]);
        bottom_text(text, BOTTOM_W - 12.0F - text_width(line, 2), y, 2, MENU_WHITE, line);
    }
    static const char *const need_names[2] = {"HUNGER", "SLEEPY"};

    for (int i = 0; i < 2; i++) {
        float y = 182.0F + i * 16.0F;

        bottom_text(text, 12.0F, y, 1, MENU_GOLD, need_names[i]);
        menu_bar(flat, 80.0F, y, 160.0F, 7.0F, c.needs[i], 200,
                 c.needs[i] > 150 ? 0xff3050ff : 0xff40c0c0);
    }
    static const char *const feeling_names[4] = {"HAPPY", "ANGRY", "SAD", "SCARED"};
    int strongest = -1;

    for (int i = 0; i < 4; i++) {
        if (c.feelings[i] > 50 && (strongest < 0 || c.feelings[i] > c.feelings[strongest])) {
            strongest = i;
        }
    }
    snprintf(line, sizeof line, "FEELS %s", strongest < 0 ? "CALM" : feeling_names[strongest]);
    bottom_text(text, 12.0F, 220.0F, 1, MENU_WHITE, line);
}

/* the VMU's mini-game on the VMU GAME tab: the card's game (Chao Adventure,
 * as the gardens' VMS station writes it with its Chao) running on vmu.c's
 * machine. the game's thread runs it in sa_input_sample, where the 3DS's
 * buttons go to it while it plays, and hands its screen over as the VMU's
 * pictures. what the game writes goes back to the card as the tab closes */
enum { VMU_GAME_OFF, VMU_GAME_PLAYING, VMU_GAME_MISSING, VMU_GAME_ENDED, VMU_GAME_RETRY, VMU_GAME_CHANGED };
struct vmu vmu_machine;
uint8_t *vmu_flash;
volatile int vmu_game_state = VMU_GAME_OFF;
bool vmu_game_dirty;
uint64_t vmu_game_tick;
uint8_t vmu_game_screens[2][VMU_BYTES];
volatile int vmu_game_latest = -1;

const uint8_t *vmu_picture()
{
    int latest = vmu_latest;

    __sync_synchronize();
    return latest < 0 ? nullptr : vmu_pictures[latest];
}

/* Keep a failed write in the flash buffer. Retry at tab boundaries
 * and shutdown, never once per frame or after reloading over it. */
int vmu_game_flush()
{
    if (vmu_game_state == VMU_GAME_PLAYING) {
        vmu_game_dirty |= vmu_written(&vmu_machine) != 0;
    }
    if (!vmu_game_dirty) {
        return 1;
    }
    int result = native_card_game_store(vmu_flash);

    if (result == 0) {
        fprintf(stderr, "engine: the VMU game's save is still pending\n");
    } else {
        if (result < 0) {
            fprintf(stderr, "engine: VMU game changed, keeping the newer card data\n");
        }
        vmu_game_dirty = false;
    }
    return result;
}

void vmu_game_stop(int state)
{
    int result = vmu_game_flush();

    if (state == VMU_GAME_ENDED && result <= 0) {
        state = result ? VMU_GAME_CHANGED : VMU_GAME_RETRY;
    }
    vmu_game_state = state;
}

/* a frame of the VMU game where its tab shows in a garden, from keys: it
 * returns whether the game took the buttons */
bool vmu_game_frame(u32 keys, const circlePosition &circle, bool shown)
{
    if (!shown) {
        if (vmu_game_state != VMU_GAME_OFF) {
            vmu_game_stop(VMU_GAME_OFF);
        }
        return false;
    }
    if (vmu_game_state == VMU_GAME_OFF) {
        uint32_t bytes;

        if (vmu_flash == nullptr && (vmu_flash = static_cast<uint8_t *>(malloc(VMU_FLASH))) == nullptr) {
            vmu_game_state = VMU_GAME_MISSING;
            return false;
        }
        int result = vmu_game_flush();
        if (result <= 0) {
            vmu_game_state = result ? VMU_GAME_CHANGED : VMU_GAME_RETRY;
            return false;
        }
        bytes = native_card_game(vmu_flash);
        if (bytes == 0) {
            vmu_game_state = VMU_GAME_MISSING;
            return false;
        }
        vmu_reset(&vmu_machine, vmu_flash, bytes);
        vmu_game_tick = svcGetSystemTick();
        vmu_game_state = VMU_GAME_PLAYING;
    }
    if (vmu_game_state != VMU_GAME_PLAYING) {
        return false;
    }
    uint8_t held = 0;
    bool up = (keys & KEY_DUP) || circle.dy > 60, down = (keys & KEY_DDOWN) || circle.dy < -60;
    bool left = (keys & KEY_DLEFT) || circle.dx < -60, right = (keys & KEY_DRIGHT) || circle.dx > 60;

    held |= up ? VMU_UP : 0;
    held |= down ? VMU_DOWN : 0;
    held |= left ? VMU_LEFT : 0;
    held |= right ? VMU_RIGHT : 0;
    held |= keys & KEY_A ? VMU_A : 0;
    held |= keys & KEY_B ? VMU_B : 0;
    held |= keys & KEY_SELECT ? VMU_MODE : 0;
    vmu_buttons(&vmu_machine, held);
    uint64_t now = svcGetSystemTick();
    double seconds = (double)(now - vmu_game_tick) / SYSCLOCK_ARM11;

    vmu_game_tick = now;
    vmu_run(&vmu_machine, seconds > 0.1 ? 0.1 : seconds);
    vmu_game_dirty |= vmu_written(&vmu_machine) != 0;
    int next = vmu_game_latest == 0 ? 1 : 0;

    vmu_screen(&vmu_machine, vmu_game_screens[next]);
    __sync_synchronize();
    vmu_game_latest = next;
    if (vmu_machine.quit) {
        vmu_game_stop(VMU_GAME_ENDED);
    }
    return true;
}

void vmu_panel(std::vector<Corner> &flat, std::vector<Corner> &text, float dot, float top,
               const uint8_t *picture)
{
    bool digital = vmu_digital.load();
    const char *label = digital ? "DIGITAL   TAP SCREEN FOR LCD" : "LCD   TAP SCREEN FOR DIGITAL";

    vmu_rects(flat, dot, top, picture, digital);
    bottom_text(text, (BOTTOM_W - text_width(label, 1)) / 2.0F, 222, 1, MENU_WHITE, label);
}

void vmu_game_page(std::vector<Corner> &flat, std::vector<Corner> &text)
{
    int state = vmu_game_state;

    __sync_synchronize();
    if (state == VMU_GAME_PLAYING) {
        int latest = vmu_game_latest;

        __sync_synchronize();
        static const char *hint = "D-PAD, A, B   SELECT: MODE";

        vmu_panel(flat, text, 4.0F, MENU_BAR_H + 30.0F, latest < 0 ? nullptr : vmu_game_screens[latest]);
        bottom_text(text, (BOTTOM_W - text_width(hint, 1)) / 2.0F, 208.0F, 1, VMU_SHELL, hint);
        return;
    }
    if (state == VMU_GAME_RETRY || state == VMU_GAME_CHANGED) {
        const char *message = state == VMU_GAME_RETRY ? "SAVE FAILED. REOPEN TAB TO RETRY."
                                                      : "GAME CHANGED. KEPT NEWER SAVE.";
        bottom_text(text, (BOTTOM_W - text_width(message, 1)) / 2.0F, 115.0F, 1, MENU_WHITE, message);
        return;
    }
    static const char *const missing[] = {"CHAO ADVENTURE", "", "NO VMU GAME ON THE CARD.",
                                          "PUT A CHAO IN THE VMS", "STATION TO SEND IT TO", "THE VMU, THEN COME BACK."};
    static const char *const ended[] = {"CHAO ADVENTURE", "", "THE VMU GAME ENDED.",
                                        "OPEN THIS TAB AGAIN", "TO PLAY ON."};
    static const char *const loading[] = {"CHAO ADVENTURE", "", "STARTING..."};
    const char *const *lines = state == VMU_GAME_MISSING ? missing : state == VMU_GAME_ENDED ? ended : loading;
    size_t count = state == VMU_GAME_MISSING ? sizeof missing / sizeof *missing
                 : state == VMU_GAME_ENDED ? sizeof ended / sizeof *ended : sizeof loading / sizeof *loading;

    for (size_t i = 0; i < count; i++) {
        int scale = i == 0 ? 2 : 1;

        bottom_text(text, (BOTTOM_W - text_width(lines[i], scale)) / 2.0F, 60.0F + i * 18.0F, scale,
                    i == 0 ? MENU_GOLD : MENU_WHITE, lines[i]);
    }
}

/* the bottom screen in a garden: a bar of three tabs, and under it the VMU,
 * the Chao page or the adventure's. Elsewhere show the touch controls. */
// Wallet is separate from the Dreamcast card. Alternate slots so a failed
// write cannot destroy the last successful balance.
static std::atomic<int> balance{0}, selected{-1}, feedback{0};
static int request = -1;
static bool shopOpen;
static std::atomic<bool> nearby{false};
static unsigned serial;
static const char *const wallets[] = {"sdmc:/sa3ds/rings0.dat", "sdmc:/sa3ds/rings1.dat"};
struct Wallet { unsigned version, rings, check; };
static void market_load()
{
    for (int i=0; i<2; ++i) {
        if (FILE *file = fopen(wallets[i], "rb")) {
            Wallet w;
            if (fread(&w,sizeof w,1,file)==1 && w.rings<=999999 && w.version>serial &&
                (w.version&1)==unsigned(i) && w.check==(0x52494e47U ^ w.version ^ w.rings)) {
                serial=w.version;
                balance.store(w.rings);
            }
            fclose(file);
        }
    }
}
static bool deposit(int change)
{
    int next = balance.load()+change;
    if (next<0 || next>999999) return false;
    Wallet w = {serial+1, unsigned(next), 0};
    w.check=0x52494e47U ^ w.version ^ w.rings;
    FILE *file=fopen(wallets[w.version&1],"wb");
    if (!file) return false;
    bool ok=fwrite(&w,sizeof w,1,file)==1 && fflush(file)==0;
    if (ok) fsync(fileno(file));
    if (fclose(file)!=0 || !ok) return false;
    serial=w.version;
    balance.store(next);
    return true;
}
extern "C" void market_credit(int rings)
{
    if (rings>0 && !deposit(rings)) fprintf(stderr,"Market: could not bank rings\n");
}
static std::atomic<bool> buying{false};
static std::atomic<int> cursor{0};
static int speech;
extern "C" void market_result(int code)
{
    feedback.store(code);
    speech=code;
}
static const int prices[] = {10, 20, 100, -5, -100};
extern "C" int market_pay(int item)
{
    if (item<0 || item>4) return 0;
    if (balance.load()<prices[item]) { market_result(2); return 0; }
    if (!deposit(-prices[item])) { market_result(5); return 0; }
    market_result(item==3 ? 6 : 1);
    return 1;
}
static void market_reset()
{
    cursor=0;
    buying=false;
    selected=-1;
    feedback=0;
    request=-1;
}
static bool canSell;
extern "C" int market_poll(int nearShop, int hasFruit)
{
    canSell = hasFruit;
    nearby.store(nearShop!=0);
    bool open=nearShop && garden_tab==TAB_SHOP;
    int result = open && shopOpen ? request : -1;
    if (!open || !shopOpen) {
        market_reset();
        speech=open ? 7 : 0;
    }
    request=-1;
    shopOpen=open;
    return result;
}
extern "C" int market_speech()
{
    int code=speech;
    speech=0;
    return code;
}
static void market_choose(int row)
{
    if (!nearby || row<0 || row>2 || selected>=0) return;
    cursor=row;
    feedback=0;
    if (buying) {
        selected=row;
        speech=8+row;
    } else if (row==0) {
        buying=true;
        speech=11;
    } else if (row==1) {
        if (!canSell) { market_result(4); return; }
        selected=3;
        speech=12;
    } else {
        garden_tab=TAB_VMU;
        speech=13;
    }
}
static void market_back()
{
    if (selected>=0) { selected=-1; speech=14; }
    else if (buying) { market_reset(); speech=15; }
    else { garden_tab=TAB_VMU; speech=13; }
}
static void market_confirm()
{
    if (nearby && selected>=0) {
        request=selected;
        selected=-1;
    }
}
static void shop_tap(int x,int y)
{
    if (!nearby) return;
    if (selected>=0) {
        if (y>=192 && y<=234 && x>=12 && x<308) {
            if (x<160) market_back(); else market_confirm();
        }
    } else if (x>=12 && x<308 && y>=66 && y<186)
        market_choose((y-66)/40);
    else if (y>=192 && y<=234) market_back();
}
static void shop_page(std::vector<Corner> &flat, std::vector<Corner> &text)
{
    const char *const items[]={"GARDEN FRUIT","SPECIAL FRUIT","CHAO EGG","HELD FRUIT"};
    const char *const menu[]={"BUY ITEM(S)","SELL ITEM(S)","LEAVE STORE"};
    const char *const replies[]={"WHAT CAN I DO FOR YOU?","THANKS!","YOU NEED MORE RINGS.",
        "YOU HAVE TOO MANY ITEMS IN THE GARDEN.","YOU DON'T HAVE ANYTHING TO SELL.",
        "CHECK SD CARD OR WALLET LIMIT","THANKS!"};
    char buf[48];
    int pick=selected.load();
    bottom_text(text,14,40,2,MENU_WHITE,"BLACK MARKET");
    snprintf(buf,sizeof buf,"%d RINGS",balance.load());
    bottom_text(text,306-text_width(buf,1),45,1,MENU_GOLD,buf);
    if(pick>=0) {
        bottom_quad(flat,12,75,308,174,0xff96391a);
        bottom_text(text,28,90,2,MENU_WHITE,items[pick]);
        snprintf(buf,sizeof buf,pick==3?"I WILL BUY IT FOR %d RINGS.":"IT WILL COST %d RINGS.",
                 pick==3?-prices[pick]:prices[pick]);
        bottom_text(text,28,122,1,MENU_GOLD,buf);
        bottom_text(text,28,146,1,MENU_WHITE,pick==3?"DO YOU WANT TO SELL THAT ITEM?":"DO YOU WANT TO BUY IT?");
        bottom_quad(flat,12,192,156,234,0xff923c22);
        bottom_quad(flat,164,192,308,234,MENU_GOLD);
        bottom_text(text,31,206,2,MENU_WHITE,"B CANCEL");
        bottom_text(text,202,206,2,0xff461502,pick==3?"A SELL":"A BUY");
        return;
    }
    for(int i=0;i<3;i++) {
        int y=66+i*40;
        bottom_quad(flat,12,y,308,y+36,i==cursor ? MENU_GOLD : 0xff96391a);
        uint32_t c=i==cursor ? 0xff461502 : MENU_WHITE;
        bottom_text(text,24,y+11,2,c,buying ? items[i] : menu[i]);
        if (buying) {
            snprintf(buf,sizeof buf,"%d",prices[i]);
            bottom_text(text,296-text_width(buf,2),y+11,2,c,buf);
        }
    }
    unsigned fb = (unsigned)feedback.load();
    const char *msg=!nearby ? "VISIT THE CHAO BY THE ENTRANCE" :
        buying && !fb ? "THERE ARE A LOT OF GOOD ITEMS!" :
        fb < (sizeof replies / sizeof replies[0]) ? replies[fb] : "";
    bottom_text(text,(320-text_width(msg,1))/2,195,1,MENU_WHITE,msg);
    bottom_text(text,70,218,1,MENU_GOLD,"D-PAD MOVE   A SELECT   B BACK");
}
std::atomic<bool> settings_open{false};
std::atomic<uint32_t> settings_rev{0};
std::atomic<uint64_t> settings_saved_until{0};

bool is_managed_setting_line(const char *line)
{
    static const char *const keys[] = {
        "fps ", "hud ", "hudscale ", "touchcamera ", "camsensitivity ",
        "caminvertx ", "caminverty ", "voices ", "text "};
    for (const char *k : keys) {
        if (strncmp(line, k, strlen(k)) == 0) {
            return true;
        }
    }
    return false;
}

bool settings_save()
{
    static const char *const path = "sdmc:/sa3ds/settings.txt";
    static const char *const tmp = "sdmc:/sa3ds/settings.txt.tmp";
    std::vector<std::string> preserved;

    mkdir("sdmc:/sa3ds", 0777);
    if (FILE *in = fopen(path, "r")) {
        char line[256];
        while (fgets(line, sizeof line, in)) {
            if (!is_managed_setting_line(line)) {
                preserved.emplace_back(line);
            }
        }
        fclose(in);
    }
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        return false;
    }
    for (const std::string &s : preserved) {
        fputs(s.c_str(), out);
        if (!s.empty() && s.back() != '\n') {
            fputc('\n', out);
        }
    }
    fprintf(out, "fps %d\n", sa3ds_fps == 60 ? 60 : 30);
    fprintf(out, "hud %s\n", sa3ds_hud_bottom ? "bottom" : "top");
    fprintf(out, "hudscale %d\n", sa3ds_hud_scale);
    fprintf(out, "touchcamera %d\n", orbit.enabled ? 1 : 0);
    fprintf(out, "camsensitivity %d\n", orbit.sensitivity);
    fprintf(out, "caminvertx %d\n", orbit.sx < 0 ? 1 : 0);
    fprintf(out, "caminverty %d\n", orbit.sy < 0 ? 1 : 0);
    fprintf(out, "voices %s\n", native_voices_english ? "english" : "japanese");
    fprintf(out, "text %s\n", native_text_english ? "english" : "japanese");
    bool ok = !ferror(out) && fflush(out) == 0 && fsync(fileno(out)) == 0;
    if (fclose(out) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(tmp);
        return false;
    }
    return sa3ds_save::install(path, tmp);
}

void settings_menu(std::vector<Corner> &flat, std::vector<Corner> &text)
{
    constexpr uint32_t navy = 0xff690f02, row_a = 0xff822006, row_b = 0xff942a08;
    constexpr uint32_t pill_off = 0xff5a1a05, pill_on = 0xffd07818, save_ok = 0xff309830;
    constexpr uint32_t cyan = 0xffffcf61;

    bottom_quad(flat, 0, 0, 320, 240, navy);
    bottom_quad(flat, 0, 0, 320, 24, 0xff4c0901);
    bottom_quad(flat, 0, 24, 320, 26, MENU_GOLD);
    const char *title = "SA3DS SETTINGS";
    bottom_text(text, (320 - text_width(title, 2)) / 2.0F, 5, 2, MENU_WHITE, title);

    char hud_scale_buf[16], cam_spd_buf[16];
    snprintf(hud_scale_buf, sizeof hud_scale_buf, "< %d%% >", sa3ds_hud_scale);
    snprintf(cam_spd_buf, sizeof cam_spd_buf, "< %d%% >", orbit.sensitivity);
    const char *inv_str = (orbit.sx < 0 && orbit.sy < 0) ? "X + Y"
                        : (orbit.sx < 0)                 ? "X ONLY"
                        : (orbit.sy < 0)                 ? "Y ONLY"
                                                         : "OFF";
    struct Row {
        const char *label;
        const char *value;
        bool active;
    };
    const Row rows[8] = {
        {"FPS LIMIT", sa3ds_fps == 60 ? "60 AUTO" : "30 LOCK", sa3ds_fps == 60},
        {"HUD POSITION", sa3ds_hud_bottom ? "BOTTOM" : "TOP", sa3ds_hud_bottom != 0},
        {"HUD SCALE", hud_scale_buf, false},
        {"TOUCH CAMERA", orbit.enabled ? "ON" : "OFF", orbit.enabled},
        {"CAM SPEED", cam_spd_buf, false},
        {"CAM INVERT", inv_str, orbit.sx < 0 || orbit.sy < 0},
        {"VOICES", native_voices_english ? "ENGLISH" : "JAPANESE", native_voices_english != 0},
        {"TEXT", native_text_english ? "ENGLISH" : "JAPANESE", native_text_english != 0},
    };
    for (int i = 0; i < 8; i++) {
        float y0 = 28.0F + i * 22.0F;
        float y1 = y0 + 20.0F;
        bottom_quad(flat, 8, y0, 312, y1, (i & 1) ? row_b : row_a);
        bottom_text(text, 16, y0 + 6, 1, MENU_WHITE, rows[i].label);
        bottom_quad(flat, 186, y0 + 2, 306, y1 - 2, rows[i].active ? pill_on : pill_off);
        float vw = text_width(rows[i].value, 1);
        bottom_text(text, 246.0F - vw * 0.5F, y0 + 6, 1,
                    rows[i].active ? MENU_WHITE : cyan, rows[i].value);
    }

    const bool saved_now = settings_saved_until.load(std::memory_order_relaxed) > osGetTime();
    bottom_quad(flat, 0, 206, 320, 208, MENU_GOLD);
    bottom_quad(flat, 12, 212, 154, 234, saved_now ? save_ok : pill_on);
    const char *save_lbl = saved_now ? "SAVED!" : "SAVE SETTINGS";
    bottom_text(text, 83.0F - text_width(save_lbl, 1) * 0.5F, 219, 1, MENU_WHITE, save_lbl);

    bottom_quad(flat, 166, 212, 308, 234, pill_off);
    const char *close_lbl = "CLOSE (SELECT)";
    bottom_text(text, 237.0F - text_width(close_lbl, 1) * 0.5F, 219, 1, MENU_GOLD, close_lbl);
}

void settings_tap(int x, int y)
{
    if (y >= 210 && y <= 238) {
        if (x >= 10 && x <= 156) {
            if (settings_save()) {
                settings_saved_until.store(osGetTime() + 1500ULL, std::memory_order_relaxed);
            }
            settings_rev.fetch_add(1, std::memory_order_relaxed);
            sa3ds_bottom_dirty = 1;
        } else if (x >= 164 && x <= 310) {
            settings_open.store(false, std::memory_order_relaxed);
            settings_rev.fetch_add(1, std::memory_order_relaxed);
            sa3ds_bottom_dirty = 1;
        }
        return;
    }
    if (y < 28 || y >= 28 + 8 * 22 || x < 8 || x > 312) {
        return;
    }
    int row = (y - 28) / 22;
    bool left_half = (x >= 186 && x < 246);
    switch (row) {
    case 0:
        sa3ds_fps = (sa3ds_fps == 60) ? 30 : 60;
        break;
    case 1:
        sa3ds_hud_bottom = sa3ds_hud_bottom ? 0 : 1;
        break;
    case 2:
        if (left_half) {
            sa3ds_hud_scale = sa3ds_hud_scale > 60 ? sa3ds_hud_scale - 10 : 100;
        } else {
            sa3ds_hud_scale = sa3ds_hud_scale < 100 ? sa3ds_hud_scale + 10 : 60;
        }
        break;
    case 3:
        orbit.enabled = !orbit.enabled;
        break;
    case 4:
        if (left_half) {
            orbit.sensitivity = orbit.sensitivity > 25 ? orbit.sensitivity - 25 : 200;
        } else {
            orbit.sensitivity = orbit.sensitivity < 200 ? orbit.sensitivity + 25 : 25;
        }
        break;
    case 5: {
        int mask = (orbit.sx < 0 ? 1 : 0) | (orbit.sy < 0 ? 2 : 0);
        mask = (mask + 1) & 3;
        orbit.sx = (mask & 1) ? -1 : 1;
        orbit.sy = (mask & 2) ? -1 : 1;
        break;
    }
    case 6:
        native_voices_english = native_voices_english ? 0 : 1;
        break;
    case 7:
        native_text_english = native_text_english ? 0 : 1;
        break;
    default:
        return;
    }
    settings_rev.fetch_add(1, std::memory_order_relaxed);
    sa3ds_bottom_dirty = 1;
}

void bottom_menu(std::vector<Corner> &flat, std::vector<Corner> &text)
{
    const sa1_garden_view *view = garden_now();

    if (view == nullptr) {
        // A quiet surface for swiping. No VMU or garden buttons in stages.
        constexpr uint32_t navy = 0xff690f02, blue = 0xffa43408;
        constexpr uint32_t cyan = 0xffffcf61;
        bottom_quad(flat, 0, 0, 320, 240, navy);
        auto draw_settings_pill = [&]() {
            bottom_text(text, 8, 223, 1, cyan, "SELECT: SETTINGS");
            bottom_quad(flat, 238, 217, 314, 235, MENU_GOLD);
            bottom_quad(flat, 239, 218, 313, 234, blue);
            bottom_text(text, 276.0F - text_width("SETTINGS", 1) * 0.5F, 222, 1, MENU_WHITE,
                        "SETTINGS");
        };
        if (!orbit.enabled) {
            draw_settings_pill();
            return;
        }
        auto label = [&](const char *str, int y, int scale, uint32_t color) {
            bottom_text(text, (320-text_width(str, scale))/2.0F, y, scale, color, str);
        };
        // Swept blue bands and a gold underline echo the title menu.
        for (int i=0; i<16; ++i)
            bottom_quad(flat,0,i*15,320,i*15+15,0xffdc530e - i*0x00070200);
        for (int i=0; i<6; ++i) {
            int x=5*i;
            bottom_quad(flat,48+x,8+i*5,282-x,13+i*5,navy);
        }
        bottom_quad(flat,96,36,224,38,MENU_GOLD);
        bottom_text(text,125,17,2,navy,"CAMERA");
        label("CAMERA", 15, 2, MENU_WHITE);
        bottom_quad(flat,14,49,306,170,MENU_WHITE);
        bottom_quad(flat,16,51,304,168,blue);
        for (int i=0; i<4; ++i) {
            bottom_quad(flat,20,55+i*3,42-i*5,57+i*3,cyan);
            bottom_quad(flat,278+i*5,162-i*3,300,164-i*3,cyan);
        }
        for (int side : {-1, 1}) {
            for (int i = 0; i < 6; ++i) {
                int x = 159 + side * (58 - 2*i);
                int y = 107 + side * (46 - 2*i);
                for (int d : {-1, 1}) {
                    bottom_quad(flat, x, 107+d*2*i, x+2, 109+d*2*i, cyan);
                    bottom_quad(flat, 159+d*2*i, y, 161+d*2*i, y+2, cyan);
                }
            }
        }
        bottom_text(text,132,103,2,navy,"SWIPE");
        label("SWIPE", 101, 2, MENU_WHITE);
        bottom_quad(flat,0,181,320,240,navy);
        bottom_quad(flat,0,181,320,183,MENU_GOLD);
        label("L + SWIPE UP / DOWN   ZOOM", 188, 1, MENU_GOLD);
        label("DOUBLE TAP   RECENTER", 203, 1, MENU_WHITE);
        draw_settings_pill();
        return;
    }
    static const char *const tab_names[TABS] = {"VMU", "CHAO", "GAME", "SHOP"};
    int tab = garden_tab;
    float width = (float)BOTTOM_W / TABS;

    bottom_quad(flat, 0.0F, 0.0F, BOTTOM_W, BOTTOM_H, MENU_GROUND);
    bottom_quad(flat, 0.0F, 0.0F, BOTTOM_W, MENU_BAR_H, MENU_BAR);
    for (int i = 0; i < TABS; i++) {
        float x0 = i * width + 2.0F, x1 = (i + 1) * width - 2.0F;

        bottom_quad(flat, x0, 2.0F, x1, MENU_BAR_H - 2.0F, i == tab ? MENU_TAB_ON : MENU_TAB);
        bottom_text(text, (x0 + x1 - text_width(tab_names[i], 2)) / 2.0F, 7.0F, 2,
                    i == tab ? VMU_INK : VMU_SHELL, tab_names[i]);
    }
    if (tab == TAB_VMU) {
        vmu_panel(flat, text, 4.0F, MENU_BAR_H + 36.0F, vmu_picture());
    } else if (tab == TAB_CHAO) {
        chao_page(flat, text, *view);
    } else if (tab == TAB_SHOP) {
        shop_page(flat, text);
    } else {
        vmu_game_page(flat, text);
    }
}

/* a tap on the bottom screen, at its pixels from the top left: in a garden,
 * on a tab, or on the Chao page's arrows */
void bottom_tap(int x, int y)
{
    const sa1_garden_view *view = garden_now();

    if (!view || sa3ds_hud_bottom || !native_vmu_show_on()) {
        return;
    }
    if (garden_tab == TAB_VMU ||
        (garden_tab == TAB_ADVENTURE && vmu_game_state == VMU_GAME_PLAYING)) {
        int half = VMU_W * 2 + 16;
        int first = garden_tab == TAB_VMU ? 48 : 42;

        if (x >= BOTTOM_W / 2 - half && x < BOTTOM_W / 2 + half && y >= first && y < 236) {
            toggle_vmu_display();
            return;
        }
    }
    if (y < MENU_BAR_H) {
        int tab = x * TABS / BOTTOM_W;
        selected.store(-1);
        request = -1;

        garden_tab = tab < 0 ? 0 : tab >= TABS ? TABS - 1 : tab;
        return;
    }
    if (garden_tab == TAB_SHOP) { shop_tap(x,y); return; }
    if (garden_tab == TAB_CHAO && view->count > 0 && y >= ARROW_Y0 - 6.0F &&
        y <= ARROW_Y1 + 6.0F) {
        int count = view->count;

        if (x < 6 + ARROW_W + 10) {
            garden_pick = (garden_pick % count + count - 1) % count;
        } else if (x > BOTTOM_W - 6 - ARROW_W - 10) {
            garden_pick = (garden_pick % count + 1) % count;
        }
    }
}

void draw_backdrop(Backend &b, uint32_t first)
{
    set_place(b, false);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, b.eye_uniform, 0.0F, STEREO_CONVERGENCE, 0.0F, 0.0F);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    combine(0, false);
    C3D_DrawArrays(GPU_TRIANGLES, (int)first, 6);
}

/* draw the scene's batches on the top screen, for each eye */
/* the picture last sent to the GPU, which sa3ds_dump_hang writes out where
 * the GPU never finished it: its batches, and the rows and camera its world
 * corners went through, which world_place replaces as the next picture
 * begins. the corners stay in b.corners until the next is placed */
struct HangBatch {
    uint32_t words[5];
    uint8_t bytes[8];
    uint16_t side[2];
};
std::vector<Placed> top, under;
std::vector<HangBatch> hang_top, hang_under;
std::atomic<bool> hang_ready{false};
Backend *sent_by;
uint32_t sent_corners;
float sent_place[16], sent_camera[3], sent_slider;

void render(Backend &b)
{
    const std::vector<pc::Vertex> &vertices = b.scene.vertices();
    const std::vector<pc::Batch> &batches = b.scene.batches();
    pc::PictureUniform u;
    uint32_t back = b.scene.clear_color();
    uint32_t clear = ((back >> 16) & 0xff) << 24 | ((back >> 8) & 0xff) << 16 |
                     (back & 0xff) << 8 | 0xff;

    b.scene.uniform(u);
    world_place(b, u.view);
    resident_row_gen++;
    uint64_t begin_at = sa3ds_profile_tick();
    /* Finish any batched VRAM texture DMA copies before beginning the GPU frame. */
    vram_stage_flush(b);
    /* no wait for a vblank: the runner paces the game's frames itself */
    sa3ds_draw_step = 2;
    if (!C3D_FrameBegin(0)) {
        return;
    }
    write_palette_texture(b);
    sa3ds_draw_step = 3;
    sa3ds_ticks_begin += sa3ds_profile_tick() - begin_at;
    uint64_t part_at = sa3ds_profile_tick();
    /* the GPU has drawn the last picture, so what it read may go */
    flush_dying_textures(b, false);
    /* each corner, placed once for both eyes. in play, the HUD's counters
     * go to the bottom screen instead */
    uint32_t sent = 0;
    bool play = in_play();

    top.clear();
    under.clear();
    /* a clip space point at the near plane, for a screen corner guard drops */
    static const float screen_safe[3] = {0.0F, 0.0F, -NEAR};

    if (b.world_bad) {
        unsent_views++;
    }
    /* A proved world corner is short of 7 * 2^20 (scene.cpp). Subtracting
     * a camera within +/-2^23 stays short of 15 * 2^20, inside the 2^24
     * that sendable takes. */
    bool bounded_camera = fabsf(b.camera[0]) <= 0x1p23F &&
                          fabsf(b.camera[1]) <= 0x1p23F &&
                          fabsf(b.camera[2]) <= 0x1p23F;
    /* the batches in the order they go. a run of opaque world batches goes
     * grouped by state, its texture first, keeping the draws' order among
     * equals: depth decides what an opaque world triangle covers, whatever
     * the order, and grouped batches' corners lie together, so those of one
     * state go as one draw. the screen's, the blends and resident batches
     * stay where they stand, and end a run. settings.txt's "batchsort 1"
     * turns it on; by default the batches keep the scene's order */
    static std::vector<const pc::Batch *> order;
    static std::vector<const pc::Batch *> tail;
    /* Group all depth-writing non-decal opaque world batches ahead of
     * opaque decals/non-depth-write/screen batches so decals sprinkled through
     * a stage (Twinkle Park, Mystic Ruins, Station Square) no longer fragment
     * the opaque pass and thrash lit/placed shaders and combiners. */
    auto sortable = [](const pc::Batch &batch) {
        return (batch.state.flags & (pc::BATCH_SCREEN | pc::BATCH_DECAL)) == 0 &&
               (batch.state.flags & pc::BATCH_OPAQUE) != 0 && !batch.state.blend &&
               batch.state.depth_write;
    };
    auto sort_opaque = [](std::vector<const pc::Batch *> &vec) {
        if (vec.size() > 1) {
            std::sort(vec.begin(), vec.end(),
                      [](const pc::Batch *x, const pc::Batch *y) {
                          uint32_t rx = x->state.flags & pc::BATCH_RESIDENT;
                          uint32_t ry = y->state.flags & pc::BATCH_RESIDENT;

                          if (rx != ry) {
                              return rx > ry;
                          }
                          /* Group by combiner/shader-mode/cull/texture BEFORE
                           * world matrix (reserved) so draw_batches()'s burst
                           * loop stays unbroken (switching world uniforms
                           * inline in 24 words without re-binding textures or
                           * thrashing PICA200's texture cache). */
                          uint32_t cx = x->state.flags &
                                        (pc::BATCH_CUTOUT | pc::BATCH_WHITE | pc::BATCH_ENV);
                          uint32_t cy = y->state.flags &
                                        (pc::BATCH_CUTOUT | pc::BATCH_WHITE | pc::BATCH_ENV);

                          if (cx != cy) {
                              return cx < cy;
                          }
                          if (x->state.cull != y->state.cull) {
                              return x->state.cull < y->state.cull;
                          }
                          if (x->state.texture != y->state.texture) {
                              return x->state.texture < y->state.texture;
                          }
                          if (x->state.sample != y->state.sample) {
                              return x->state.sample < y->state.sample;
                          }
                          if (rx != 0 && x->state.reserved != y->state.reserved) {
                              return x->state.reserved < y->state.reserved;
                          }
                          return x->state.flags < y->state.flags;
                      });
        }
    };

    order.clear();
    tail.clear();
    const bool do_batch_sort = batches.size() > 1;
    if (do_batch_sort) {
        order.reserve(batches.size());
        for (const pc::Batch &batch : batches) {
            if (sortable(batch)) {
                order.push_back(&batch);
            } else {
                tail.push_back(&batch);
            }
        }
        sort_opaque(order);
        order.insert(order.end(), tail.begin(), tail.end());
    }
    b.geometry_dropped_batches = 0;
    const size_t batch_total = do_batch_sort ? order.size() : batches.size();
    for (size_t bi = 0; bi < batch_total; bi++) {
        const pc::Batch &batch = do_batch_sort ? *order[bi] : batches[bi];
        bool screen = (batch.state.flags & pc::BATCH_SCREEN) != 0;

        if (batch.state.flags & pc::BATCH_RESIDENT) {
            top.push_back(Placed{&batch, batch.first, batch.count / 3 * 3});
            continue;
        }
        if (sent + batch.count > most_corners) {
            /* The entire suffix is skipped, including any resident or HUD batches. */
            b.geometry_dropped_batches = static_cast<uint32_t>(batch_total - bi);
            geometry_overflow_batches.fetch_add(b.geometry_dropped_batches, std::memory_order_relaxed);
            geometry_overflow_pictures.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (screen && play && sa3ds_hud_bottom && (batch.state.flags & pc::BATCH_SPRITE_2D)) {
            /* the HUD's, to the bottom screen: each triangle keeps the
             * corner of the picture its middle lies nearest */
            for (uint32_t i = 0; i + 2 < batch.count; i += 3) {
                const pc::Vertex *tri = &vertices[batch.first + i];
                float x = (tri[0].at[0] + tri[1].at[0] + tri[2].at[0]) / 3.0F;
                float y = (tri[0].at[1] + tri[1].at[1] + tri[2].at[1]) / 3.0F;

                for (uint32_t k = 0; k < 3; k++) {
                    place_bottom(tri[k], x > 320.0F, y > 240.0F, b.corners[sent + i + k]);
                }
            }
            guard(&b.corners[sent], batch.count / 3 * 3, screen_safe);
            under.push_back(Placed{&batch, sent, batch.count / 3 * 3});
        } else {
            if (screen && play && (batch.state.flags & pc::BATCH_SPRITE_2D)) {
                /* the HUD on the top screen: each triangle drawn toward its
                 * anchor, which its middle's third of the picture gives */
                const float scale = sa3ds_hud_scale / 100.0F;
                uint32_t whole = batch.count / 3 * 3;

                for (uint32_t i = 0; i < whole; i += 3) {
                    const pc::Vertex *tri = &vertices[batch.first + i];
                    float x = (tri[0].at[0] + tri[1].at[0] + tri[2].at[0]) / 3.0F;
                    float y = (tri[0].at[1] + tri[1].at[1] + tri[2].at[1]) / 3.0F;
                    float ax = x < 640.0F / 3.0F ? 0.0F : x > 1280.0F / 3.0F ? 640.0F : 320.0F;
                    float ay = y < 480.0F / 3.0F ? 0.0F : y > 960.0F / 3.0F ? 480.0F : 240.0F;

                    for (uint32_t k = 0; k < 3; k++) {
                        pc::Vertex v = tri[k];

                        v.at[0] = ax + (v.at[0] - ax) * scale;
                        v.at[1] = ay + (v.at[1] - ay) * scale;
                        place(v, true, u.view, b.lens, b.camera, b.corners[sent + i + k]);
                    }
                }
                for (uint32_t i = whole; i < batch.count; i++) {
                    place(vertices[batch.first + i], true, u.view, b.lens, b.camera,
                          b.corners[sent + i]);
                }
            } else if (screen) {
                for (uint32_t i = 0; i < batch.count; i++) {
                    place(vertices[batch.first + i], true, u.view, b.lens, b.camera,
                          b.corners[sent + i]);
                }
            } else {
                /* place's world corner, the camera in registers: a store
                 * through out might otherwise name it */
                const float cx = b.camera[0], cy = b.camera[1], cz = b.camera[2];
                const pc::Vertex *__restrict from = &vertices[batch.first];
                Corner *__restrict to = &b.corners[sent];

                for (uint32_t i = 0; i < batch.count; i++) {
                    to[i].at[0] = from[i].at[0] - cx;
                    to[i].at[1] = from[i].at[1] - cy;
                    to[i].at[2] = from[i].at[2] - cz;
                    to[i].at[3] = 1.0F;
                    to[i].uv[0] = from[i].uv[0];
                    to[i].uv[1] = from[i].uv[1];
                    to[i].color = from[i].base;
                }
            }
            bool positions_bounded = !screen && bounded_camera &&
                                     (batch.state.flags & pc::BATCH_BOUNDED_WORLD);
            bool uv_bounded = (batch.state.flags & pc::BATCH_BOUNDED_UV) != 0;

            if (!positions_bounded || !uv_bounded) {
                guard(&b.corners[sent], batch.count, screen ? screen_safe : b.ahead,
                      positions_bounded, uv_bounded);
            }
            /* a batch of the last one's state whose corners follow its own
             * joins its draw (including consecutive same-state 2D sprites) */
            if (!top.empty() && top.back().first + top.back().count == sent &&
                batch.count % 3 == 0 &&
                !(top.back().batch->state.flags & pc::BATCH_RESIDENT) &&
                same_state_words(top.back().batch->state, batch.state)) {
                top.back().count += batch.count;
                merged_batches++;
            } else {
                top.push_back(Placed{&batch, sent, batch.count / 3 * 3});
            }
        }
        sent += batch.count;
    }
    /* Direct zero-copy blend placement: read sorted blend_list() triangles
     * straight into b.corners in one pass without intermediate vertices_ copy. */
    static std::vector<pc::Batch> blend_batches;
    const auto &blends = b.scene.blend_list();
    const auto &bverts = b.scene.blend_verts();
    const auto &bfverts = b.scene.blend_frame_verts();
    const auto &bstates = b.scene.blend_states();
    const auto &bkeys = b.scene.blend_keys();

    blend_batches.clear();
    if (b.geometry_dropped_batches == 0 && !bkeys.empty()) {
        blend_batches.reserve(bkeys.size());
        const float cx = b.camera[0], cy = b.camera[1], cz = b.camera[2];
        const float hud_scale = sa3ds_hud_scale / 100.0F;
        const pc::BlendTriangle *bl = blends.data();
        const pc::BlendVerts *bv = bverts.data();
        const pc::BlendVerts *bfv = bfverts.data();
        const pc::State *bs = bstates.data();
        const uint64_t *bk = bkeys.data();
        const size_t bn = bkeys.size();
        uint16_t top_bstate = UINT16_MAX, under_bstate = UINT16_MAX;
        uint16_t cached_sidx = UINT16_MAX;
        uint32_t cached_flags = 0;
        constexpr uint32_t BOUNDED_BOTH = pc::BATCH_BOUNDED_WORLD | pc::BATCH_BOUNDED_UV;
        constexpr uint32_t FRAME_BIT = pc::Scene::BLEND_POOL_FRAME_BIT;

        for (size_t bi = 0; bi < bn; bi++) {
            if (bi + 2 < bn) {
                const uint32_t np = bl[static_cast<uint32_t>(bk[bi + 2]) & 0x7fffffffU].pool_idx;
                __builtin_prefetch((np & FRAME_BIT) ? &bfv[np & 0x7fffffffU] : &bv[np], 0, 0);
            }
            const pc::BlendTriangle &t = bl[static_cast<uint32_t>(bk[bi]) & 0x7fffffffU];
            const uint32_t tri_cnt = t.count & 0x7fffU;
            const uint32_t vert_cnt = tri_cnt * 3U;
            const pc::BlendVerts *tbase =
                (t.pool_idx & FRAME_BIT) ? &bfv[t.pool_idx & 0x7fffffffU] : &bv[t.pool_idx];
            const uint16_t sidx = t.state_idx;

            if (sidx != cached_sidx) {
                cached_sidx = sidx;
                cached_flags = bs[sidx].flags;
            }
            if (sent + vert_cnt > most_corners) {
                uint32_t skipped = static_cast<uint32_t>(bn - bi);

                b.geometry_dropped_batches = skipped;
                geometry_overflow_batches.fetch_add(skipped, std::memory_order_relaxed);
                geometry_overflow_pictures.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            Corner *__restrict to = &b.corners[sent];

            if ((cached_flags & pc::BATCH_SCREEN) == 0) {
                const float one = 1.0F;

                for (uint32_t ti = 0; ti < tri_cnt; ti++) {
                    const pc::Vertex *tc = tbase[ti].corners;
                    Corner *__restrict dst = to + ti * 3U;
                    const pc::Vertex &v0 = tc[0], &v1 = tc[1], &v2 = tc[2];

                    dst[0].at[0] = v0.at[0] - cx;
                    dst[0].at[1] = v0.at[1] - cy;
                    dst[0].at[2] = v0.at[2] - cz;
                    dst[0].at[3] = one;
                    dst[0].uv[0] = v0.uv[0];
                    dst[0].uv[1] = v0.uv[1];
                    dst[0].color = v0.base;
                    dst[1].at[0] = v1.at[0] - cx;
                    dst[1].at[1] = v1.at[1] - cy;
                    dst[1].at[2] = v1.at[2] - cz;
                    dst[1].at[3] = one;
                    dst[1].uv[0] = v1.uv[0];
                    dst[1].uv[1] = v1.uv[1];
                    dst[1].color = v1.base;
                    dst[2].at[0] = v2.at[0] - cx;
                    dst[2].at[1] = v2.at[1] - cy;
                    dst[2].at[2] = v2.at[2] - cz;
                    dst[2].at[3] = one;
                    dst[2].uv[0] = v2.uv[0];
                    dst[2].uv[1] = v2.uv[1];
                    dst[2].color = v2.base;
                }
                if (!bounded_camera || (cached_flags & BOUNDED_BOTH) != BOUNDED_BOTH) {
                    bool positions_bounded = bounded_camera && (cached_flags & pc::BATCH_BOUNDED_WORLD);
                    bool uv_bounded = (cached_flags & pc::BATCH_BOUNDED_UV) != 0;

                    guard(to, vert_cnt, b.ahead, positions_bounded, uv_bounded);
                }
                if (sidx == top_bstate) {
                    top.back().count += vert_cnt;
                } else {
                    const pc::State &st = bs[sidx];

                    if (!top.empty() && top.back().first + top.back().count == sent &&
                        !(top.back().batch->state.flags & pc::BATCH_RESIDENT) &&
                        same_state_words(top.back().batch->state, st)) {
                        top.back().count += vert_cnt;
                    } else {
                        pc::Batch nb;

                        nb.state = st;
                        nb.first = sent;
                        nb.count = vert_cnt;
                        blend_batches.push_back(nb);
                        top.push_back(Placed{&blend_batches.back(), sent, vert_cnt});
                    }
                    top_bstate = sidx;
                }
                sent += vert_cnt;
                continue;
            }
            const pc::State &st = bs[sidx];
            bool to_under = play && sa3ds_hud_bottom &&
                            (cached_flags & pc::BATCH_SPRITE_2D);

            if (to_under) {
                for (uint32_t ti = 0; ti < tri_cnt; ti++) {
                    const pc::Vertex *tc = tbase[ti].corners;
                    Corner *__restrict dst = to + ti * 3U;
                    float x = (tc[0].at[0] + tc[1].at[0] + tc[2].at[0]) / 3.0F;
                    float y = (tc[0].at[1] + tc[1].at[1] + tc[2].at[1]) / 3.0F;

                    for (int k = 0; k < 3; k++) {
                        place_bottom(tc[k], x > 320.0F, y > 240.0F, dst[k]);
                    }
                }
                guard(to, vert_cnt, screen_safe);
            } else {
                if (play && (cached_flags & pc::BATCH_SPRITE_2D)) {
                    for (uint32_t ti = 0; ti < tri_cnt; ti++) {
                        const pc::Vertex *tc = tbase[ti].corners;
                        Corner *__restrict dst = to + ti * 3U;
                        float x = (tc[0].at[0] + tc[1].at[0] + tc[2].at[0]) / 3.0F;
                        float y = (tc[0].at[1] + tc[1].at[1] + tc[2].at[1]) / 3.0F;
                        float ax = x < 640.0F / 3.0F ? 0.0F : x > 1280.0F / 3.0F ? 640.0F : 320.0F;
                        float ay = y < 480.0F / 3.0F ? 0.0F : y > 960.0F / 3.0F ? 480.0F : 240.0F;

                        for (int k = 0; k < 3; k++) {
                            pc::Vertex v = tc[k];

                            v.at[0] = ax + (v.at[0] - ax) * hud_scale;
                            v.at[1] = ay + (v.at[1] - ay) * hud_scale;
                            place(v, true, u.view, b.lens, b.camera, dst[k]);
                        }
                    }
                } else {
                    for (uint32_t ti = 0; ti < tri_cnt; ti++) {
                        const pc::Vertex *tc = tbase[ti].corners;
                        Corner *__restrict dst = to + ti * 3U;

                        for (int k = 0; k < 3; k++) {
                            place(tc[k], true, u.view, b.lens, b.camera, dst[k]);
                        }
                    }
                }
                bool uv_bounded = (cached_flags & pc::BATCH_BOUNDED_UV) != 0;
                guard(to, vert_cnt, screen_safe, false, uv_bounded);
            }
            auto &list = to_under ? under : top;
            uint16_t &last_idx = to_under ? under_bstate : top_bstate;

            if (!list.empty() && list.back().first + list.back().count == sent &&
                !(list.back().batch->state.flags & pc::BATCH_RESIDENT) &&
                (sidx == last_idx || same_state_words(list.back().batch->state, st))) {
                list.back().count += vert_cnt;
                last_idx = sidx;
            } else {
                pc::Batch nb;

                nb.state = st;
                nb.first = sent;
                nb.count = vert_cnt;
                blend_batches.push_back(nb);
                list.push_back(Placed{&blend_batches.back(), sent, vert_cnt});
                last_idx = sidx;
            }
            sent += vert_cnt;
        }
    }
    /* Static bottom-screen dirty-skip (MKWii 3DS / MK7 style): during gameplay
     * outside Chao Garden (with HUD on top screen), the CAMERA / SWIPE backdrop
     * never changes. Once 3 frames have populated both LCD double buffers, skip
     * rebuilding vertices, clearing b.bottom, drawing it, and transferring it
     * until state changes, HOME/sleep resumes, or a periodic 60-frame refresh. */
    static uint32_t bottom_static_frames = 0;
    static bool last_bottom_orbit = false;
    static bool last_bottom_vmu = false;
    static bool last_bottom_settings = false;
    static uint32_t last_bottom_settings_rev = 0;
    const bool vmu_on = native_vmu_show_on() != 0;
    const bool s_open = settings_open.load(std::memory_order_relaxed);
    const uint32_t s_rev = settings_rev.load(std::memory_order_relaxed);
    const bool s_saved = settings_saved_until.load(std::memory_order_relaxed) > osGetTime();
    const bool bottom_static_eligible =
        (s_open && !s_saved) ||
        (!s_open && under.empty() && !sa3ds_hud_bottom && garden_now() == nullptr);
    if (!bottom_static_eligible || sa3ds_bottom_dirty ||
        orbit.enabled != last_bottom_orbit || vmu_on != last_bottom_vmu ||
        s_open != last_bottom_settings || s_rev != last_bottom_settings_rev) {
        bottom_static_frames = 0;
        sa3ds_bottom_dirty = 0;
        last_bottom_orbit = orbit.enabled;
        last_bottom_vmu = vmu_on;
        last_bottom_settings = s_open;
        last_bottom_settings_rev = s_rev;
    }
    const bool draw_bottom = !bottom_static_eligible || bottom_static_frames < 3U ||
                             (bottom_static_frames % 60U) == 0U;
    if (bottom_static_eligible) {
        bottom_static_frames++;
    }

    uint32_t drop = sent;
    uint32_t vmu_from = sent, text_from = sent;
    static std::vector<Corner> menu_flat, menu_text;

    if (draw_bottom) {
        sent = backdrop(b, sent);
        vmu_from = sent;
        text_from = sent;
        menu_flat.clear();
        menu_text.clear();
        if (s_open || (!sa3ds_hud_bottom && vmu_on)) {
            if (s_open) {
                settings_menu(menu_flat, menu_text);
            } else {
                bottom_menu(menu_flat, menu_text);
            }
            if (!font_made) {
                menu_text.clear();
            }
            if (sent + menu_flat.size() + menu_text.size() <= most_corners) {
                if (!menu_flat.empty()) {
                    memcpy(&b.corners[sent], menu_flat.data(), menu_flat.size() * sizeof(Corner));
                    sent += menu_flat.size();
                }
                text_from = sent;
                if (!menu_text.empty()) {
                    memcpy(&b.corners[sent], menu_text.data(), menu_text.size() * sizeof(Corner));
                    sent += menu_text.size();
                }
            } else {
                text_from = sent;
            }
        }
    }
    sa3ds_ticks_parts[1] += sa3ds_profile_tick() - part_at;
    part_at = sa3ds_profile_tick();
    GSPGPU_FlushDataCache(b.corners, sent * sizeof(Corner));
    sa3ds_ticks_parts[2] += sa3ds_profile_tick() - part_at;
    part_at = sa3ds_profile_tick();

    /* the 3D slider: at 0 (or within Old 3DS mechanical deadzone) render one
     * eye only, preventing slider noise from halving FPS on physical hardware */
    float slider = osGet3DSliderState();
    if ((!sa3ds_has_core2 && slider <= 0.26F) || slider < 0.05F) {
        slider = 0.0F;
    }
    int eyes = slider > 0.0F ? 2 : 1;

    for (int eye = 0; eye < eyes; eye++) {
        C3D_RenderTarget *target = eye == 0 ? b.target : b.right;
        /* the left eye's picture moves the far left of the screen's depth,
         * and the right's the far right */
        float separation = (eye == 0 ? -1.0F : 1.0F) * slider * STEREO_SEPARATION;

        C3D_RenderTargetClear(target, C3D_CLEAR_ALL, clear, 0);
        C3D_FrameDrawOn(target);
        C3D_BindProgram(&b.program);
        C3D_SetAttrInfo(&b.attributes);
        C3D_SetBufInfo(&b.buffers);
        C3D_DepthMap(true, -1.0F, 0.0F);
        C3D_CullFace(GPU_CULL_NONE);
        sa3ds_draw_step = 4;
        draw_batches(b, top, eyes == 2 ? separation : 0.0F, true);
    }
    /* the bottom screen: its backdrop, and over it the HUD in play */
    if (draw_bottom) {
        C3D_RenderTargetClear(b.bottom, C3D_CLEAR_ALL, 0x000000ff, 0);
        C3D_FrameDrawOn(b.bottom);
        C3D_CullFace(GPU_CULL_NONE);
        if (vmu_from > drop) {
            draw_backdrop(b, drop);
        }
        if (text_from > vmu_from) {
            /* the backdrop's state draws the menu's flat rectangles too */
            C3D_DrawArrays(GPU_TRIANGLES, (int)vmu_from, (int)(text_from - vmu_from));
        }
        if (sent > text_from) {
            /* its letters: the font's alpha over what lies under them */
            C3D_TexBind(0, &font_tex);
            combine(0, true);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
            C3D_DrawArrays(GPU_TRIANGLES, (int)text_from, (int)(sent - text_from));
        }
        sa3ds_draw_step = 5;
        if (!s_open) {
            draw_batches(b, under, 0.0F, false);
        }
    }
    sa3ds_draw_step = 6;
    cmdbuf_peak = std::max(cmdbuf_peak, C3D_GetCmdBufUsage());
    sa3ds_ticks_parts[3] += sa3ds_profile_tick() - part_at;
    part_at = sa3ds_profile_tick();
    hang_ready.store(false, std::memory_order_release);
    hang_top.clear();
    hang_under.clear();
    auto snapshot_hang = [&](const std::vector<Placed> &src, std::vector<HangBatch> &dst) {
        dst.reserve(src.size());
        for (const Placed &p : src) {
            const pc::State &s = p.batch->state;
            HangBatch hb{{p.first, p.count, s.flags, s.texture, s.sample},
                         {s.blend, s.src, s.dst, s.depth, s.depth_write, s.cull, 0xff, 0},
                         {0, 0}};
            if (s.texture != 0 && s.texture <= b.textures.size()) {
                const C3D_Tex &t = b.textures[s.texture - 1].tex;

                hb.bytes[6] = (uint8_t)t.fmt;
                hb.side[0] = t.width;
                hb.side[1] = t.height;
            }
            dst.push_back(hb);
        }
    };
    snapshot_hang(top, hang_top);
    snapshot_hang(under, hang_under);
    sent_by = &b;
    sent_corners = sent;
    memcpy(sent_place, b.world_place, sizeof sent_place);
    memcpy(sent_camera, b.camera, sizeof sent_camera);
    sent_slider = slider;
    hang_ready.store(true, std::memory_order_release);
    C3D_TexBind(0, nullptr);
    C3D_FrameEnd(0);
    sa3ds_ticks_parts[4] += sa3ds_profile_tick() - part_at;
    sa3ds_draw_step = 7;
}

} // namespace

uint32_t sa::backend_memory(const sa_engine_desc &desc)
{
    (void)desc;
    return sizeof(Backend *);
}

extern "C" void sa3ds_log_abort_note(const char *tag, uint32_t lr);

static void sa3ds_oom_handler()
{
    sa3ds_log_abort_note("sa3ds: OOM operator new failed",
                         (uint32_t)(uintptr_t)__builtin_return_address(0));
    svcExitProcess();
}

sa_result sa::backend_create(sa_engine &engine)
{
    std::set_new_handler(sa3ds_oom_handler);
    Backend *b = new (std::nothrow) Backend;

    *static_cast<Backend **>(engine.backend) = b;
    if (b == nullptr) {
        return SA_ERR_FULL;
    }
    b->started = svcGetSystemTick();
    b->vram_stage = linearAlloc(VRAM_STAGE_BYTES);
    b->resources.resize(engine.desc.resources);
    b->textures.reserve(engine.desc.resources);
    b->texture_alphas.reserve(engine.desc.resources);
    b->scene.open(SA_PC_BLEND_TRIANGLE);
    /* most of a picture's points stand as the last picture's did, the
     * stage's own above all: the scene gives those its corners again */
    b->scene.reuse(true);
    most_corners = sa3ds_has_core2 ? MOST_CORNERS_NEW : MOST_CORNERS_OLD;
    if (sa3ds_resident) {
        resident_corners = sa3ds_has_core2 ? RESIDENT_CORNERS_NEW : RESIDENT_CORNERS_OLD;
        most_corners = sa3ds_has_core2 ? MOST_CORNERS_NEW : MOST_CORNERS_OLD_RESIDENT;
    }
    if (!C3D_Init(sa3ds_has_core2 ? CMDBUF_BYTES : CMDBUF_BYTES_OLD)) {
        return SA_ERR_UNSUPPORTED;
    }
    b->gpu = true;
    /* the eyes' targets, supersampled where VRAM holds both at their size,
     * and else at the screen's own */
    if (sa3ds_antialias) {
        b->target = C3D_RenderTargetCreate(SCREEN_H * AA_SCALE, SCREEN_W, GPU_RB_RGBA8,
                                           GPU_RB_DEPTH24_STENCIL8);
        b->right = C3D_RenderTargetCreate(SCREEN_H * AA_SCALE, SCREEN_W, GPU_RB_RGBA8,
                                          GPU_RB_DEPTH24_STENCIL8);
        if (b->target == nullptr || b->right == nullptr) {
            if (b->target != nullptr) {
                C3D_RenderTargetDelete(b->target);
            }
            if (b->right != nullptr) {
                C3D_RenderTargetDelete(b->right);
            }
            b->target = b->right = nullptr;
        }
    }
    uint32_t top_flags = b->target != nullptr ? AA_DISPLAY_FLAGS : DISPLAY_FLAGS;

    if (b->target == nullptr) {
        b->target = C3D_RenderTargetCreate(SCREEN_H, SCREEN_W, GPU_RB_RGBA8,
                                           GPU_RB_DEPTH24_STENCIL8);
        b->right = C3D_RenderTargetCreate(SCREEN_H, SCREEN_W, GPU_RB_RGBA8,
                                          GPU_RB_DEPTH24_STENCIL8);
    }
    if (b->target == nullptr || b->right == nullptr) {
        return SA_ERR_FULL;
    }
    fprintf(stderr, "engine: the top screen %s\n",
            top_flags == AA_DISPLAY_FLAGS ? "supersampled 2x1" : "without antialiasing");
    C3D_RenderTargetSetOutput(b->target, GFX_TOP, GFX_LEFT, top_flags);
    C3D_RenderTargetSetOutput(b->right, GFX_TOP, GFX_RIGHT, top_flags);
    gfxSet3D(true);
    b->bottom = C3D_RenderTargetCreate(BOTTOM_H, BOTTOM_W, GPU_RB_RGBA8,
                                       GPU_RB_DEPTH24_STENCIL8);
    if (b->bottom == nullptr) {
        return SA_ERR_FULL;
    }
    C3D_RenderTargetSetOutput(b->bottom, GFX_BOTTOM, GFX_LEFT, DISPLAY_FLAGS);
    /* the garden menu's letters (bottom_text) */
    market_load();
    if (FILE *file = fopen("sdmc:/sa3ds/settings.txt", "r")) {
        char line[128];
        int n;
        while (fgets(line, sizeof line, file)) {
            if (sscanf(line, "touchcamera %d", &n) == 1) orbit.enabled = n != 0;
            if (sscanf(line, "camsensitivity %d", &n) == 1)
                orbit.sensitivity = n < 25 ? 25 : n > 200 ? 200 : n;
            if (sscanf(line, "caminvertx %d", &n) == 1) orbit.sx = n ? -1 : 1;
            if (sscanf(line, "caminverty %d", &n) == 1) orbit.sy = n ? -1 : 1;
            if (sscanf(line, "settingsopen %d", &n) == 1) settings_open.store(n != 0);
        }
        fclose(file);
    }
    if (FILE *file = fopen(VMU_PREF, "rb")) {
        vmu_digital.store(fgetc(file) == 'd');
        fclose(file);
    }
    make_font();
    b->shader_dvlb = DVLB_ParseFile((u32 *)draw_v_shbin, draw_v_shbin_size);
    if (b->shader_dvlb == nullptr) {
        return SA_ERR_FULL;
    }
    shaderProgramInit(&b->program);
    shaderProgramSetVsh(&b->program, &b->shader_dvlb->DVLE[0]);
    b->eye_uniform = shaderInstanceGetUniformLocation(b->program.vertexShader, "eye");
    b->place_uniform = shaderInstanceGetUniformLocation(b->program.vertexShader, "place");
    AttrInfo_Init(&b->attributes);
    AttrInfo_AddLoader(&b->attributes, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&b->attributes, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(&b->attributes, 2, GPU_UNSIGNED_BYTE, 4);
    /* settings.txt's "corners N", a test's: fewer frame corners, as the
     * geometry-overflow check's positive control asks */
    if (sa3ds_corner_limit > 0 && (uint32_t)sa3ds_corner_limit < most_corners) {
        most_corners = (uint32_t)sa3ds_corner_limit;
    }
    b->corners = static_cast<Corner *>(linearAlloc(most_corners * sizeof(Corner)));
    if (b->corners == nullptr) {
        return SA_ERR_FULL;
    }
    if (resident_corners != 0) {
        /* Keep CPU-written resident corners in linear memory on both Old 3DS
         * and New 3DS CIA builds: sa3ds.rsf maps VRAM read-only (:r), so
         * direct CPU writes to VRAM data-abort on physical consoles. */
        b->lit = static_cast<pc::LitCorner *>(linearAlloc(resident_corners * sizeof(pc::LitCorner)));
        lit_in_vram = false;
        b->lit_dvlb = DVLB_ParseFile((u32 *)lit_v_shbin, lit_v_shbin_size);
        if (b->lit == nullptr || b->lit_dvlb == nullptr) {
            resident_corners = 0;
        } else if (C3D_TexInit(&b->palette_tex, 256, 8, GPU_RGBA8)) {
            C3D_TexSetFilter(&b->palette_tex, GPU_NEAREST, GPU_NEAREST);
            C3D_TexSetWrap(&b->palette_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            memset(b->palette_tex.data, 0, 256 * 8 * 4);
            C3D_TexFlush(&b->palette_tex);
            b->palette_made = true;
        } else {
            resident_corners = 0;
        }
    }
    if (resident_corners != 0) {
        shaderProgramInit(&b->lit_program);
        shaderProgramSetVsh(&b->lit_program, &b->lit_dvlb->DVLE[0]);
        b->lit_eye = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "eye");
        b->lit_place = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "place");
        b->lit_light = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "light");
        b->lit_env = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "envrow");
        b->lit_sel = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "sel");
        b->lit_matclr = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "matclr");
        b->lit_ramp = shaderInstanceGetUniformLocation(b->lit_program.vertexShader, "ramp");
        AttrInfo_Init(&b->lit_attributes);
        AttrInfo_AddLoader(&b->lit_attributes, 0, GPU_FLOAT, 3);
        AttrInfo_AddLoader(&b->lit_attributes, 1, GPU_FLOAT, 2);
        AttrInfo_AddLoader(&b->lit_attributes, 2, GPU_SHORT, 3);
        BufInfo_Init(&b->lit_buffers);
        BufInfo_Add(&b->lit_buffers, b->lit, sizeof(pc::LitCorner), 3, 0x210);
        b->resident.context = b->lit;
        b->resident.size = resident_corners;
        b->resident.upload = resident_upload;
        b->scene.resident(&b->resident);
        fprintf(stderr, "engine: %lu resident corners in %s, %lu a frame, %lu bytes of VRAM left\n",
                (unsigned long)resident_corners, lit_in_vram ? "VRAM" : "linear memory",
                (unsigned long)most_corners, (unsigned long)vramSpaceFree());
    }
    BufInfo_Init(&b->buffers);
    BufInfo_Add(&b->buffers, b->corners, sizeof(Corner), 3, 0x210);
    open_sound(*b);
    return SA_OK;
}

void sa::backend_destroy(sa_engine &engine)
{
    sa_3ds_close(&engine);
}

uint64_t sa_clock_ns(sa_engine *engine)
{
    (void)engine;
    return svcGetSystemTick() * 1000000000ULL / SYSCLOCK_ARM11;
}

sa_result sa_clock_wait(sa_engine *engine, uint64_t time_ns)
{
    uint64_t now = sa_clock_ns(engine);

    while (now < time_ns) {
        svcSleepThread((s64)(time_ns - now));
        now = sa_clock_ns(engine);
    }
    return SA_OK;
}

/* the 3DS's buttons as the Dreamcast pad's: A, B, X and Y where they lie,
 * START, the D-pad, and L and R as the triggers. the circle pad is the
 * stick, and the D-pad drives it too, as the PC's keys do. ZL and ZR, a New
 * 3DS's, are the triggers as well */
sa_result sa_input_sample(sa_engine *engine, uint32_t port, sa_pad *pad)
{
    enum {
        PAD_B = 1 << 1,
        PAD_A = 1 << 2,
        PAD_START = 1 << 3,
        PAD_UP = 1 << 4,
        PAD_DOWN = 1 << 5,
        PAD_LEFT = 1 << 6,
        PAD_RIGHT = 1 << 7,
        PAD_Y = 1 << 9,
        PAD_X = 1 << 10,
        PAD_TR = 1 << 16,
        PAD_TL = 1 << 17
    };
    circlePosition circle;
    u32 keys;
    uint32_t held = 0;

    if (engine == nullptr || pad == nullptr) {
        return SA_ERR_INVALID;
    }
    if (port != 0) {
        return SA_EMPTY;
    }
    Backend &b = backend(*engine);

    hidScanInput();
    keys = hidKeysHeld();
    u32 down = hidKeysDown();
    touchPosition touch = {};
    if (keys & KEY_TOUCH) hidTouchRead(&touch);
    uint64_t now = osGetTime();
    if (down & KEY_SELECT) {
        settings_open.store(!settings_open.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        settings_rev.fetch_add(1, std::memory_order_relaxed);
        sa3ds_bottom_dirty = 1;
    }
    const bool s_open_now = settings_open.load(std::memory_order_relaxed);
    cancelOrbit = false;
    if (s_open_now) {
        orbit.clear();
        if (down & KEY_TOUCH) {
            settings_tap(touch.px, touch.py);
        }
    } else if (!garden_now() && !sa3ds_hud_bottom && (down & KEY_TOUCH) &&
               touch.px >= 234 && touch.py >= 214) {
        orbit.clear();
        settings_open.store(true, std::memory_order_relaxed);
        settings_rev.fetch_add(1, std::memory_order_relaxed);
        sa3ds_bottom_dirty = 1;
    } else if (garden_now() || !orbit.active || now - orbit.lastFrame > 500) {
        orbit.clear();
        if (garden_now() && (down & KEY_TOUCH)) bottom_tap(touch.px, touch.py);
    } else {
        if (orbit.enabled) {
            orbit.sample(now, keys & KEY_TOUCH, touch.px, touch.py, keys & (KEY_L | KEY_ZL));
        } else {
            orbit.down = orbit.drag = orbit.pending = orbit.pair = orbit.zooming = false;
            orbit.consumeL = false;
        }
        /* New 3DS C-Stick (and Old 3DS Circle Pad Pro via IRRST) orbit & zoom */
        circlePosition cstick = {};
        hidCstickRead(&cstick);
        constexpr int CSTICK_DEADZONE = 14;
        int cx = cstick.dx > CSTICK_DEADZONE    ? cstick.dx - CSTICK_DEADZONE
                 : cstick.dx < -CSTICK_DEADZONE ? cstick.dx + CSTICK_DEADZONE
                                                : 0;
        int cy = cstick.dy > CSTICK_DEADZONE    ? cstick.dy - CSTICK_DEADZONE
                 : cstick.dy < -CSTICK_DEADZONE ? cstick.dy + CSTICK_DEADZONE
                                                : 0;
        if (cx != 0 || cy != 0) {
            if ((keys & (KEY_L | KEY_ZL)) && abs(cy) > abs(cx)) {
                orbit.zoom += (-cy * 8) / 128;
                orbit.consumeL = true;
            } else {
                orbit.dx += (cx * 8) / 128;
                orbit.dy += (-cy * 6) / 128;
            }
        }
        if (orbit.consumeL) keys &= ~(KEY_L | KEY_ZL);
        cancelOrbit = keys & (KEY_L | KEY_ZL | KEY_R | KEY_ZR);
    }
    static u32 shopConsumed;
    shopConsumed &= keys;
    if (garden_now() && garden_tab==TAB_SHOP && nearby && !sa3ds_hud_bottom) {
        shopConsumed |= keys & (KEY_DUP | KEY_DDOWN | KEY_A | KEY_B);
        u32 pressed=hidKeysDown();
        if (pressed & KEY_B) market_back();
        else if (pressed & KEY_A) {
            if (selected>=0) market_confirm(); else market_choose(cursor);
        } else if (selected<0 && (pressed & (KEY_DUP | KEY_DDOWN)))
            cursor=(cursor+((pressed & KEY_DUP) ? 2 : 1))%3;
    }
    keys &= ~shopConsumed;
    hidCircleRead(&circle);
    /* the VMU game takes the buttons while its tab shows in a garden, and
     * the game the pad's neutral */
    if (vmu_game_frame(keys, circle, !sa3ds_hud_bottom && garden_now() != nullptr &&
                                         garden_tab == TAB_ADVENTURE)) {
        keys = 0;
        circle.dx = circle.dy = 0;
    }
    held |= keys & KEY_A ? PAD_A : 0;
    held |= keys & KEY_B ? PAD_B : 0;
    held |= keys & KEY_X ? PAD_X : 0;
    held |= keys & KEY_Y ? PAD_Y : 0;
    held |= keys & KEY_START ? PAD_START : 0;
    held |= keys & KEY_DUP ? PAD_UP : 0;
    held |= keys & KEY_DDOWN ? PAD_DOWN : 0;
    held |= keys & KEY_DLEFT ? PAD_LEFT : 0;
    held |= keys & KEY_DRIGHT ? PAD_RIGHT : 0;
    held |= keys & (KEY_L | KEY_ZL) ? PAD_TL : 0;
    held |= keys & (KEY_R | KEY_ZR) ? PAD_TR : 0;
    memset(pad, 0, sizeof *pad);
    pad->head.kind = SA_REC_PAD;
    pad->head.size = sizeof *pad;
    pad->present = 1;
    /* the circle pad reads about -156 to 156, y up, and the Dreamcast's
     * stick -128 to 127, y down */
    int x = circle.dx * 128 / 150;
    int y = -circle.dy * 128 / 150;

    pad->x1 = (int16_t)(x < -128 ? -128 : x > 127 ? 127 : x);
    pad->y1 = (int16_t)(y < -128 ? -128 : y > 127 ? 127 : y);
    if (held & (PAD_LEFT | PAD_RIGHT)) {
        pad->x1 = held & PAD_LEFT ? -128 : 127;
    }
    if (held & (PAD_UP | PAD_DOWN)) {
        pad->y1 = held & PAD_UP ? -128 : 127;
    }
    pad->l = held & PAD_TL ? 255 : 0;
    pad->r = held & PAD_TR ? 255 : 0;
    pad->on = held;
    pad->press = held & ~b.pad_held;
    pad->release = b.pad_held & ~held;
    b.pad_held = held;
    return SA_OK;
}

/* the 3DS has no rumble */
sa_result sa_input_rumble(sa_engine *engine, uint32_t port, uint16_t low,
                          uint16_t high, uint32_t ms, uint32_t fade_ms)
{
    (void)low;
    (void)high;
    (void)ms;
    (void)fade_ms;
    (void)port;
    return engine == nullptr ? SA_ERR_INVALID : SA_EMPTY;
}

/* storage: a save is the file its name gives, on the SD card, as the PC's
 * is. a request ends in its call, which posts its SA_EVENT_STORAGE before it
 * returns, so the call's result is the request's: a read of a missing file
 * gives SA_ERR_MISSING, and one larger than its buffer SA_ERR_FULL. a write
 * goes to a file beside the save, renamed into place, so a write cut short
 * leaves the save as it was */
namespace {

sa_result finished(sa_engine &engine, int32_t bytes, sa_handle *request)
{
    sa_result result = SA_OK;

    LightLock_Lock(&sa3ds_engine_lock);
    if (sa::event_reserve(engine) != SA_OK) {
        result = SA_ERR_FULL;
    } else if ((*request = engine.resources.take(SA_KIND_REQUEST)) == SA_NULL) {
        engine.event_reserved--;
        result = SA_ERR_FULL;
    } else {
        post(engine, SA_EVENT_STORAGE, *request, bytes);
        engine.resources.give(*request);
    }
    LightLock_Unlock(&sa3ds_engine_lock);
    return result;
}

} // namespace

sa_result sa_storage_read(sa_engine *engine, const char *name, void *buffer,
                          uint32_t bytes, sa_handle *request)
{
    FILE *file;
    long size;

    if (engine == nullptr || name == nullptr || request == nullptr ||
        (buffer == nullptr && bytes != 0)) {
        return SA_ERR_INVALID;
    }
    if (!sa3ds_save::recover(name)) {
        return SA_ERR_IO;
    }
    if (!(file = fopen(name, "rb"))) {
        return errno == ENOENT ? SA_ERR_MISSING : SA_ERR_IO;
    }
    if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return SA_ERR_IO;
    }
    if ((unsigned long)size > bytes) {
        fclose(file);
        return SA_ERR_FULL;
    }
    size_t got = fread(buffer, 1, (size_t)size, file);
    fclose(file);
    if (got != (size_t)size) {
        return SA_ERR_IO;
    }
    return finished(*engine, (int32_t)got, request);
}

sa_result sa_storage_write(sa_engine *engine, const char *name,
                           const void *data, uint32_t bytes, sa_handle *request)
{
    std::string fresh;
    FILE *file;

    if (engine == nullptr || name == nullptr || request == nullptr ||
        (data == nullptr && bytes != 0)) {
        return SA_ERR_INVALID;
    }
    fresh = std::string(name) + ".new";
    if (!(file = fopen(fresh.c_str(), "wb"))) {
        return SA_ERR_IO;
    }
    size_t put = fwrite(data, 1, bytes, file);
    bool ok = put == bytes && fflush(file) == 0;
    if (ok) {
        fsync(fileno(file));
    }
    ok = fclose(file) == 0 && ok;

    if (!ok) {
        remove(fresh.c_str());
        return SA_ERR_IO;
    }
    if (!sa3ds_save::install(name, fresh.c_str())) {
        return SA_ERR_IO;
    }
    return finished(*engine, (int32_t)put, request);
}

/* sound: the game's queues and the adapter run as on the PC, and the PC's
 * engine renders what they ask for, played through the DSP */
sa_result sa_audio_submit(sa_engine *engine, const sa_audio_command *commands,
                          uint32_t count)
{
    if (engine == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    return b.sound_made ? b.sound.submit(commands, count) : SA_ERR_UNSUPPORTED;
}

sa_result sa_audio_load(sa_engine *engine, const sa_audio_bank *bank)
{
    if (engine == nullptr || bank == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    return b.sound_made ? b.sound.load(*bank) : SA_ERR_UNSUPPORTED;
}

sa_result sa_audio_stream(sa_engine *engine, uint32_t stream, const void *data,
                          uint32_t bytes)
{
    if (engine == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    return b.sound_made ? b.sound.stream(stream, data, bytes) : SA_ERR_UNSUPPORTED;
}

extern "C" void sa_3ds_audio_stream_file(sa_engine *engine, uint32_t stream,
                                         FILE *file, uint32_t base, uint32_t bytes)
{
    Backend &b = backend(*engine);

    if (!b.sound_made) {
        fclose(file);
        return;
    }
    b.sound.stream_file(stream, file, base, bytes);
}

namespace {

} // namespace

/* the loudest sample the sound has given since the log last read it */
extern "C" {
volatile uint32_t sa_3ds_audio_peak;
extern uint64_t sa3ds_ticks_render;
uint64_t sa3ds_ticks_begin;
/* the GPU's command buffer's most use, of 1, and the batches it dropped,
 * since the log last read them (main.c) */
/* the batches' counts since the last read, and none after */
void sa3ds_batch_counts(uint64_t out[5])
{
    memcpy(out, batch_counts, sizeof batch_counts);
    memset(batch_counts, 0, sizeof batch_counts);
}

/* the scene's points placed anew and taken again since the last call */
/* the most a picture's arena held, for SA_3DS_ARENA (main.c reports it) */
extern "C" uint32_t sa3ds_arena_most;
uint32_t sa3ds_arena_most;
uint64_t reuse_worked, reuse_reused;
uint64_t resident_drawn, resident_uploaded, resident_refused, resident_span;

/* only screenshot diagnostics call this: never wait for a drawing thread,
 * or read its scene while it is still building a picture */
int sa_3ds_snapshot(sa_engine *engine, sa_3ds_snapshot_info *out)
{
    if (engine == nullptr || out == nullptr ||
        LightLock_TryLock(&sa3ds_engine_lock) != 0) {
        return 0;
    }
    Backend &b = backend(*engine);

    if (b.picture != nullptr || b.pictures == 0) {
        LightLock_Unlock(&sa3ds_engine_lock);
        return 0;
    }
    const sa_picture &picture = b.scene.picture();
    out->tick = picture.tick;
    out->step = picture.step;
    out->pictures = b.pictures;
    out->vertices = static_cast<uint32_t>(b.scene.vertices().size());
    out->batches = static_cast<uint32_t>(b.scene.batches().size());
    out->geometry_dropped_batches = b.geometry_dropped_batches;
    memcpy(out->view, b.scene.world_to_view(), sizeof out->view);
    memcpy(out->project, picture.view.focal, 2 * sizeof(float));
    memcpy(out->project + 2, picture.view.center, 2 * sizeof(float));
    uint32_t hash = 2166136261U;

    for (const pc::Vertex &v : b.scene.vertices()) {
        uint32_t words[sizeof v / sizeof(uint32_t)];
        static_assert(sizeof v % sizeof(uint32_t) == 0, "vertex words");

        memcpy(words, &v, sizeof v);
        for (uint32_t word : words) {
            hash = (hash ^ word) * 16777619U;
        }
    }
    out->vertices_hash = hash;
    LightLock_Unlock(&sa3ds_engine_lock);
    return 1;
}

uint32_t sa3ds_underruns(void)
{
    uint32_t now = audio_underruns, since = now - audio_underruns_logged;

    audio_underruns_logged = now;
    return since;
}

extern "C" void sa3ds_resident_sizes(sa_engine *engine, uint32_t out[2])
{
    static uint32_t cached[2];

    out[0] = cached[0];
    out[1] = cached[1];
    if (engine == nullptr || *static_cast<Backend **>(engine->backend) == nullptr) {
        return;
    }
    if (LightLock_TryLock(&sa3ds_engine_lock) != 0) {
        return;
    }
    backend(*engine).scene.resident_sizes(cached[0], cached[1]);
    LightLock_Unlock(&sa3ds_engine_lock);
    out[0] = cached[0];
    out[1] = cached[1];
}

extern "C" void sa3ds_resident_counts(uint64_t out[4])
{
    out[0] = resident_drawn;
    out[1] = resident_uploaded;
    out[2] = resident_refused;
    out[3] = resident_span;
    resident_drawn = resident_uploaded = resident_refused = resident_span = 0;
}

void sa3ds_reuse(uint64_t *worked, uint64_t *reused)
{
    *worked = reuse_worked;
    *reused = reuse_reused;
    reuse_worked = reuse_reused = 0;
}

/* the picture the GPU never finished, to path: "SAHANG1\0", then u32s of
 * the corners, the top screen's batches and the bottom's, the GPU's status
 * word, then floats: the rows (16), the camera (3), the slider. each batch:
 * u32 first, count, flags, texture, sample, then bytes blend, src, dst,
 * depth, depth_write, cull, the texture's format, a pad, then u16 width and
 * height. then the corners as they went: x y z w u v, and a u32 color */
void sa3ds_dump_hang(const char *path)
{
    if (!hang_ready.load(std::memory_order_acquire) || sent_by == nullptr) {
        return;
    }
    FILE *out = fopen(path, "wb");

    if (out == nullptr) {
        return;
    }
    Backend &b = *sent_by;
    u32 status = 0;

    GSPGPU_ReadHWRegs(0x400034, &status, 4);
    uint32_t head[4] = {sent_corners, (uint32_t)hang_top.size(), (uint32_t)hang_under.size(), status};

    fwrite("SAHANG1", 1, 8, out);
    fwrite(head, 4, 4, out);
    fwrite(sent_place, 4, 16, out);
    fwrite(sent_camera, 4, 3, out);
    fwrite(&sent_slider, 4, 1, out);
    for (const std::vector<HangBatch> *list : {&hang_top, &hang_under}) {
        for (const HangBatch &hb : *list) {
            fwrite(hb.words, 4, 5, out);
            fwrite(hb.bytes, 1, 8, out);
            fwrite(hb.side, 2, 2, out);
        }
    }
    fwrite(b.corners, sizeof(Corner), std::min(sent_corners, most_corners), out);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
}

void sa3ds_unsent(uint32_t *triangles, uint32_t *views, uint32_t *uv_out, uint32_t *moved)
{
    *triangles = unsent_triangles;
    *views = unsent_views;
    *uv_out = uv_unsent;
    *moved = uv_moved;
    unsent_triangles = unsent_views = uv_unsent = uv_moved = 0;
}

void sa3ds_geometry_overflow(uint32_t *pictures, uint32_t *batches, uint32_t *limit)
{
    *pictures = geometry_overflow_pictures.exchange(0, std::memory_order_relaxed);
    *batches = geometry_overflow_batches.exchange(0, std::memory_order_relaxed);
    *limit = most_corners;
}

float sa3ds_cmdbuf_peak(uint32_t *dropped)
{
    float peak = cmdbuf_peak;

    *dropped = dropped_batches;
    cmdbuf_peak = 0.0F;
    dropped_batches = 0;
    return peak;
}
}

namespace {

void audio_ready(void *data)
{
    LightEvent_Signal(&static_cast<Backend *>(data)->audio_due);
}

/* the sound's thread: each buffer the DSP has played takes the next frames
 * the engine renders. it runs under round-to-nearest in the VFP's RunFast
 * mode, as the engine's calls do */
/* the mixing's guard: each buffer's mixing time against the time it plays.
 * a mix that takes over EFFECTS_FULL of it, averaged over some 8 buffers,
 * can't keep up, and the sound would break up: the DSP's effects, the most
 * of the mixing's cost by far, go, and the voices and the music play on. they
 * come back after EFFECTS_RETRY seconds to try again. each retry that fails
 * at once waits six times as long, to EFFECTS_LONGEST, a failed retry costing
 * a moment of the sound's breaking up */
constexpr float EFFECTS_FULL = 0.9F;
constexpr uint64_t EFFECTS_RETRY = 10;
constexpr uint64_t EFFECTS_LONGEST = 600;
uint32_t effects_bypasses;
/* the mixing's rate on an Old 3DS that mixes on the game's core: the DSP's
 * own, 268111856 / 8192 Hz */
constexpr double AUDIO_RATE_OLD = 32728.49609375;
/* the effects stay off for good: an Old 3DS mixing on the game's core, where
 * they'd take the game's time. the system core's mixing, which can't keep
 * up with them, left them off there as well */
bool effects_held;

void guard_mixing(Backend &b, uint64_t mixing_ticks)
{
    static float load;
    static uint64_t back_at, tried_at, wait = EFFECTS_RETRY;
    static bool retried;
    const float buffer_ticks = (float)AUDIO_FRAMES * SYSCLOCK_ARM11 / (float)b.sound.rate();
    uint64_t now = svcGetSystemTick();

    if (mixing_ticks > static_cast<uint64_t>(4.0F * buffer_ticks)) {
        mixing_ticks = static_cast<uint64_t>(4.0F * buffer_ticks);
    }
    load += ((float)mixing_ticks / buffer_ticks - load) / 8.0F;
    if (!b.sound.effects_bypassed()) {
        if (load > EFFECTS_FULL) {
            /* where they failed soon after a retry, they wait longer */
            bool soon = retried && now - tried_at < 5ULL * SYSCLOCK_ARM11;

            wait = soon ? std::min(wait * 6, EFFECTS_LONGEST) : EFFECTS_RETRY;
            b.sound.bypass_effects(true);
            back_at = now + wait * SYSCLOCK_ARM11;
            effects_bypasses++;
            retried = false;
            fprintf(stderr, "engine: the sound's effects off, its mixing at %d%% of its time\n",
                    (int)(load * 100.0F));
        }
    } else if (now >= back_at && !effects_held) {
        b.sound.bypass_effects(false);
        tried_at = now;
        retried = true;
        load = 0.0F;
    }
}

static void set_stream_mix(int ch, uint32_t channels, bool mono, float gain)
{
    (void)channels;
    (void)mono;
    float mix[12] = {};

    /* NDSP mix[0..3] are [Front Left, Front Right, Back Left, Back Right],
     * not a 2x2 L/R matrix. Setting mix[0]=mix[1]=gain outputs both speakers
     * cleanly under NDSP_OUTPUT_STEREO; mono folding happens in stream_pull. */
    mix[0] = gain;
    mix[1] = gain;
    ndspChnSetMix(ch, mix);
}

constexpr uint32_t HW_PCM_BLOCK_SHIFT = 12; /* 4 KB blocks */
constexpr uint32_t HW_PCM_BLOCK_BYTES = 1U << HW_PCM_BLOCK_SHIFT;
constexpr uint32_t HW_PCM_BLOCKS = 128; /* 512 KB dedicated linear pool */
constexpr uint32_t HW_PCM_POOL_BYTES = HW_PCM_BLOCKS * HW_PCM_BLOCK_BYTES;

static uint8_t *hw_pcm_base = nullptr;
static uint8_t hw_pcm_used[HW_PCM_BLOCKS] = {};
static uint8_t hw_pcm_span[HW_PCM_BLOCKS] = {};

static void *hw_pcm_pool_alloc(size_t bytes)
{
    if (hw_pcm_base == nullptr || bytes == 0) {
        return nullptr;
    }
    uint32_t need = static_cast<uint32_t>((bytes + HW_PCM_BLOCK_BYTES - 1U) >> HW_PCM_BLOCK_SHIFT);

    if (need == 0 || need > HW_PCM_BLOCKS) {
        return nullptr;
    }
    uint32_t run = 0;

    for (uint32_t i = 0; i < HW_PCM_BLOCKS; i++) {
        if (!hw_pcm_used[i]) {
            if (++run == need) {
                uint32_t start = i + 1U - need;

                for (uint32_t j = start; j <= i; j++) {
                    hw_pcm_used[j] = 1;
                }
                hw_pcm_span[start] = static_cast<uint8_t>(need);
                return hw_pcm_base + (start << HW_PCM_BLOCK_SHIFT);
            }
        } else {
            run = 0;
        }
    }
    return nullptr;
}

static void hw_pcm_pool_free(void *ptr)
{
    if (ptr == nullptr || hw_pcm_base == nullptr) {
        return;
    }
    const auto *p = static_cast<const uint8_t *>(ptr);

    if (p < hw_pcm_base || p >= hw_pcm_base + HW_PCM_POOL_BYTES) {
        return;
    }
    uint32_t start = static_cast<uint32_t>(p - hw_pcm_base) >> HW_PCM_BLOCK_SHIFT;
    uint32_t span = hw_pcm_span[start];

    hw_pcm_span[start] = 0;
    for (uint32_t j = 0; j < span && start + j < HW_PCM_BLOCKS; j++) {
        hw_pcm_used[start + j] = 0;
    }
}

static void ndsp_flush_pcm(const void *ptr, size_t bytes)
{
    DSP_FlushDataCache(const_cast<void *>(ptr), bytes);
}

static void service_hw_voices(Backend &b)
{
    if (!b.hw_voices) {
        return;
    }
    pc::Sound::VoiceHwInfo snaps[pc::Sound::HW_VOICES];

    b.sound.hw_voice_snapshot(snaps);
    for (uint32_t i = 0; i < pc::Sound::HW_VOICES; i++) {
        const int ch = static_cast<int>(3U + i);
        const pc::Sound::VoiceHwInfo &s = snaps[i];

        if (!s.active || s.pcm == nullptr || s.loop_end <= s.start_pos) {
            if (b.hw_voice_active[i]) {
                ndspChnWaveBufClear(ch);
                b.hw_voice_active[i] = false;
                b.hw_voice_age[i] = 0;
                b.hw_voice_pcm[i] = nullptr;
            }
            continue;
        }
        if (!b.hw_voice_active[i] || b.hw_voice_age[i] != s.age ||
            b.hw_voice_pcm[i] != s.pcm) {
            if (b.hw_voice_active[i]) {
                ndspChnWaveBufClear(ch);
            }
            ndspChnReset(ch);
            ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
            ndspChnSetFormat(ch, NDSP_FORMAT_MONO_PCM16);
            ndspChnSetRate(ch, s.rate);
            float mix[12] = {};

            mix[0] = s.left;
            mix[1] = s.right;
            ndspChnSetMix(ch, mix);
            if (s.filtered &&
                ndspChnIirBiquadSetParamsCustomFilter(ch, 1.0F, -s.fb1, s.fb2,
                                                      s.fg, 0.0F, 0.0F)) {
                ndspChnIirBiquadSetEnable(ch, true);
                b.hw_voice_filtered[i] = true;
                b.hw_voice_filter_at[i] = s.filter_at;
            } else {
                ndspChnIirBiquadSetEnable(ch, false);
                b.hw_voice_filtered[i] = false;
                b.hw_voice_filter_at[i] = -1;
            }
            memset(b.hw_voice_waves[i], 0, sizeof b.hw_voice_waves[i]);
            if (s.loops && s.loop_end > s.loop_start) {
                if (s.start_pos < s.loop_start) {
                    b.hw_voice_waves[i][0].data_pcm16 = const_cast<int16_t *>(s.pcm + s.start_pos);
                    b.hw_voice_waves[i][0].nsamples = s.loop_start - s.start_pos;
                    b.hw_voice_waves[i][0].looping = false;
                    b.hw_voice_waves[i][0].status = NDSP_WBUF_FREE;
                    ndspChnWaveBufAdd(ch, &b.hw_voice_waves[i][0]);
                } else if (s.start_pos > s.loop_start) {
                    b.hw_voice_waves[i][0].data_pcm16 = const_cast<int16_t *>(s.pcm + s.start_pos);
                    b.hw_voice_waves[i][0].nsamples = s.loop_end - s.start_pos;
                    b.hw_voice_waves[i][0].looping = false;
                    b.hw_voice_waves[i][0].status = NDSP_WBUF_FREE;
                    ndspChnWaveBufAdd(ch, &b.hw_voice_waves[i][0]);
                }
                b.hw_voice_waves[i][1].data_pcm16 = const_cast<int16_t *>(s.pcm + s.loop_start);
                b.hw_voice_waves[i][1].nsamples = s.loop_end - s.loop_start;
                b.hw_voice_waves[i][1].looping = true;
                b.hw_voice_waves[i][1].status = NDSP_WBUF_FREE;
                ndspChnWaveBufAdd(ch, &b.hw_voice_waves[i][1]);
            } else {
                b.hw_voice_waves[i][0].data_pcm16 = const_cast<int16_t *>(s.pcm + s.start_pos);
                b.hw_voice_waves[i][0].nsamples = s.loop_end - s.start_pos;
                b.hw_voice_waves[i][0].looping = false;
                b.hw_voice_waves[i][0].status = NDSP_WBUF_FREE;
                ndspChnWaveBufAdd(ch, &b.hw_voice_waves[i][0]);
            }
            b.hw_voice_active[i] = true;
            b.hw_voice_age[i] = s.age;
            b.hw_voice_pcm[i] = s.pcm;
            b.hw_voice_rate[i] = s.rate;
            b.hw_voice_left[i] = s.left;
            b.hw_voice_right[i] = s.right;
        } else {
            if (fabsf(s.rate - b.hw_voice_rate[i]) > 0.5F) {
                ndspChnSetRate(ch, s.rate);
                b.hw_voice_rate[i] = s.rate;
            }
            if (fabsf(s.left - b.hw_voice_left[i]) > 0.0005F ||
                fabsf(s.right - b.hw_voice_right[i]) > 0.0005F) {
                float mix[12] = {};

                mix[0] = s.left;
                mix[1] = s.right;
                ndspChnSetMix(ch, mix);
                b.hw_voice_left[i] = s.left;
                b.hw_voice_right[i] = s.right;
            }
            if (s.filtered) {
                if (!b.hw_voice_filtered[i] || s.filter_at != b.hw_voice_filter_at[i]) {
                    if (ndspChnIirBiquadSetParamsCustomFilter(ch, 1.0F, -s.fb1, s.fb2,
                                                              s.fg, 0.0F, 0.0F)) {
                        ndspChnIirBiquadSetEnable(ch, true);
                        b.hw_voice_filtered[i] = true;
                        b.hw_voice_filter_at[i] = s.filter_at;
                    }
                }
            } else if (b.hw_voice_filtered[i]) {
                ndspChnIirBiquadSetEnable(ch, false);
                b.hw_voice_filtered[i] = false;
                b.hw_voice_filter_at[i] = -1;
            }
        }
    }
    b.sound.drain_deferred_pcm_frees();
}

static void refill_sfx_channel(Backend &b)
{
    for (ndspWaveBuf &wave : b.waves) {
        if (wave.status != NDSP_WBUF_FREE && wave.status != NDSP_WBUF_DONE) {
            continue;
        }
        uint64_t mixing = svcGetSystemTick();

        b.sound.render(wave.data_pcm16, AUDIO_FRAMES);
        service_hw_voices(b);
        mixing = svcGetSystemTick() - mixing;
        sa3ds_ticks_audio += mixing;
        guard_mixing(b, mixing);
        int peak = static_cast<int>(sa_3ds_audio_peak);
        const int16_t *samples = wave.data_pcm16;

        for (uint32_t i = 0; i < AUDIO_FRAMES * 2; i++) {
            int s = samples[i];
            int v = s < 0 ? -s : s;

            if (v > peak) {
                peak = v;
            }
        }
        sa_3ds_audio_peak = static_cast<uint32_t>(peak);
        DSP_FlushDataCache(wave.data_pcm16, AUDIO_FRAMES * 4);
        ndspChnWaveBufAdd(0, &wave);
    }
}

static bool service_hw_streams(Backend &b)
{
    if (!b.hw_streams) {
        return false;
    }
    bool more_free = false;

    for (uint32_t i = 0; i < STREAM_HW_COUNT; i++) {
        const int ch = static_cast<int>(1U + i);
        const pc::Sound::StreamHwInfo info = b.sound.stream_hw_info(i);

        if (!info.playing || info.rate == 0 || info.channels == 0 || info.channels > 2) {
            if (b.stream_active[i]) {
                if (info.ending && info.serial == b.stream_serial[i]) {
                    /* Natural EOF: let already-queued NDSP lookahead buffers
                     * finish playing instead of wiping up to 557 ms of voice/jingle. */
                    bool draining = false;

                    for (const ndspWaveBuf &w : b.stream_waves[i]) {
                        if (w.status == NDSP_WBUF_QUEUED || w.status == NDSP_WBUF_PLAYING) {
                            draining = true;
                            break;
                        }
                    }
                    if (draining) {
                        continue;
                    }
                    b.stream_active[i] = false;
                    continue;
                }
                ndspChnWaveBufClear(ch);
                for (ndspWaveBuf &w : b.stream_waves[i]) {
                    w.status = NDSP_WBUF_FREE;
                }
                b.stream_active[i] = false;
            }
            continue;
        }
        const bool restart = !b.stream_active[i] ||
                             info.serial != b.stream_serial[i] ||
                             info.rate != b.stream_rate[i] ||
                             info.channels != b.stream_channels[i];

        if (restart) {
            ndspChnWaveBufClear(ch);
            ndspChnReset(ch);
            ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
            ndspChnSetRate(ch, static_cast<float>(info.rate));
            ndspChnSetFormat(ch, info.channels == 2 ? NDSP_FORMAT_STEREO_PCM16
                                                    : NDSP_FORMAT_MONO_PCM16);
            set_stream_mix(ch, info.channels, info.mono, info.gain);
            for (ndspWaveBuf &w : b.stream_waves[i]) {
                w.status = NDSP_WBUF_FREE;
            }
            b.stream_serial[i] = info.serial;
            b.stream_rate[i] = info.rate;
            b.stream_channels[i] = info.channels;
            b.stream_gain[i] = info.gain;
            b.stream_mono[i] = info.mono;
            b.stream_active[i] = true;
        } else if (info.gain != b.stream_gain[i] || info.mono != b.stream_mono[i]) {
            set_stream_mix(ch, info.channels, info.mono, info.gain);
            b.stream_gain[i] = info.gain;
            b.stream_mono[i] = info.mono;
        }
        /* Refill at most one buffer per stream before giving channel 0 a
         * chance to top up, so SD/romfs reads on streams never starve SFX. */
        uint32_t filled = 0;

        for (ndspWaveBuf &wave : b.stream_waves[i]) {
            if (wave.status != NDSP_WBUF_FREE && wave.status != NDSP_WBUF_DONE) {
                continue;
            }
            if (filled >= 1U) {
                more_free = true;
                break;
            }
            uint32_t got = b.sound.stream_pull(i, wave.data_pcm16, STREAM_HW_FRAMES);

            if (got == 0) {
                break;
            }
            wave.nsamples = got;
            DSP_FlushDataCache(wave.data_pcm16, got * info.channels * sizeof(int16_t));
            ndspChnWaveBufAdd(ch, &wave);
            filled++;
        }
    }
    return more_free;
}

void audio_main(void *data)
{
    Backend &b = *static_cast<Backend *>(data);

    fpscr_write((fpscr_read() & ~(FPSCR_ROUNDING | FPSCR_TRAPS)) | FPSCR_NEAREST |
                FPSCR_RUNFAST);
    bool started = false;

    while (!b.audio_quit.load(std::memory_order_acquire)) {
        sa3ds_audio_busy = 1;
        uint32_t played = 0;

        for (const ndspWaveBuf &wave : b.waves) {
            played += wave.status == NDSP_WBUF_FREE || wave.status == NDSP_WBUF_DONE;
        }
        if (started && played == AUDIO_BUFFERS) {
            audio_underruns++;
        }
        started = true;
        refill_sfx_channel(b);
        while (!b.audio_quit.load(std::memory_order_acquire) && service_hw_streams(b)) {
            refill_sfx_channel(b);
        }
        refill_sfx_channel(b);
        sa3ds_audio_busy = 0;
        LightEvent_Wait(&b.audio_due);
    }
}

/* the DSP and the thread, where the console gives them: ndsp needs the DSP's
 * firmware, which a console keeps at sdmc:/3ds/dspfirm.cdc once dumped.
 * without it the game plays silent */
void open_sound(Backend &b)
{
    if (!b.sound.create()) {
        fprintf(stderr, "engine: no memory for the sound\n");
        return;
    }
    if (R_FAILED(ndspInit())) {
        fprintf(stderr, "engine: no DSP for the sound: sdmc:/3ds/dspfirm.cdc "
                        "holds the DSP's firmware once a dumper writes it\n");
        b.sound.destroy();
        return;
    }
    b.wave_data = static_cast<int16_t *>(
        linearAlloc(AUDIO_BUFFERS * AUDIO_FRAMES * 2 * sizeof(int16_t)));
    if (b.wave_data == nullptr) {
        ndspExit();
        b.sound.destroy();
        return;
    }
    memset(b.wave_data, 0, AUDIO_BUFFERS * AUDIO_FRAMES * 4);
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    /* an Old 3DS that mixes on the game's core, its drawing on the system
     * core, mixes at the DSP's own rate, about three quarters of the AICA's:
     * a quarter of the mixing goes, which took half the game's core where
     * the music plays nine voices and more (Twinkle Park, Final Egg). what a
     * 3DS's speakers play lies below it */
    if (sa3ds_drawing_thread != 0 && !sa3ds_has_core2) {
        b.sound.set_rate(AUDIO_RATE_OLD);
    }
    ndspChnSetRate(0, (float)b.sound.rate());
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    memset(b.waves, 0, sizeof b.waves);
    for (uint32_t i = 0; i < AUDIO_BUFFERS; i++) {
        b.waves[i].data_pcm16 = b.wave_data + i * AUDIO_FRAMES * 2;
        b.waves[i].nsamples = AUDIO_FRAMES;
        b.waves[i].status = NDSP_WBUF_FREE;
    }
    LightEvent_Init(&b.audio_due, RESET_ONESHOT);
    b.stream_wave_data = static_cast<int16_t *>(
        linearAlloc(STREAM_HW_COUNT * AUDIO_BUFFERS * STREAM_HW_FRAMES * 2 * sizeof(int16_t)));
    if (b.stream_wave_data != nullptr) {
        memset(b.stream_wave_data, 0,
               STREAM_HW_COUNT * AUDIO_BUFFERS * STREAM_HW_FRAMES * 4);
        for (uint32_t s = 0; s < STREAM_HW_COUNT; s++) {
            for (uint32_t i = 0; i < AUDIO_BUFFERS; i++) {
                b.stream_waves[s][i].data_pcm16 =
                    b.stream_wave_data + (s * AUDIO_BUFFERS + i) * STREAM_HW_FRAMES * 2;
                b.stream_waves[s][i].nsamples = STREAM_HW_FRAMES;
                b.stream_waves[s][i].status = NDSP_WBUF_FREE;
            }
            b.stream_active[s] = false;
        }
        b.hw_streams = true;
        b.sound.set_streams_external(true);
        fprintf(stderr, "engine: ADX streams offloaded to hardware NDSP channels 1..2\n");
    }
    b.hw_pcm_pool = static_cast<uint8_t *>(linearAlloc(HW_PCM_POOL_BYTES));
    if (b.hw_pcm_pool != nullptr) {
        hw_pcm_base = b.hw_pcm_pool;
        memset(hw_pcm_used, 0, sizeof hw_pcm_used);
        memset(hw_pcm_span, 0, sizeof hw_pcm_span);
        b.sound.set_pcm_allocator(hw_pcm_pool_alloc, hw_pcm_pool_free, ndsp_flush_pcm);
        b.hw_voices = true;
        b.sound.set_voices_external(true);
        fprintf(stderr, "engine: AICA voices offloaded to hardware NDSP channels 3..23 (512 KB linear pool)\n");
    }
    ndspSetCallback(audio_ready, &b);
    b.sound_made = true;
    /* the New 3DS's third core, which the game's thread leaves free, where
     * the game's thread draws. where the drawing's thread takes that core,
     * the system core, at the most of its time an application may have: on
     * the third core the sound, above the drawing's thread and mixing nearly
     * all the time, left the drawing a record a second, and Station Square's
     * load never ended. else the game's own core */
    s32 priority = 0x30;
    bool system_first = sa3ds_drawing_thread != 0 && sa3ds_has_core2;
    /* an Old 3DS whose drawing takes the system core mixes on the game's,
     * above the game's thread */
    bool game_first = sa3ds_drawing_thread != 0 && !sa3ds_has_core2;

    int core = -1;

    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    b.audio = nullptr;
    if (game_first) {
        b.sound.bypass_effects(true);
        effects_held = true;

        if ((b.audio = threadCreate(audio_main, &b, 32 * 1024, priority - 1, 0, false)) != nullptr) {
            core = 0;
        }
    }
    if (b.audio == nullptr && system_first && R_SUCCEEDED(APT_SetAppCpuTimeLimit(80)) &&
        (b.audio = threadCreate(audio_main, &b, 32 * 1024, priority - 1, 1, false)) != nullptr) {
        core = 1;
    }
    if (b.audio == nullptr && sa3ds_has_core2 &&
        (b.audio = threadCreate(audio_main, &b, 32 * 1024, priority - 1, 2, false)) != nullptr) {
        core = 2;
    }
    if (b.audio == nullptr && !game_first && R_SUCCEEDED(APT_SetAppCpuTimeLimit(30)) &&
        (b.audio = threadCreate(audio_main, &b, 32 * 1024, priority - 1, 1, false)) != nullptr) {
        core = 1;
    }
    if (b.audio == nullptr &&
        (b.audio = threadCreate(audio_main, &b, 32 * 1024, priority - 1, -2, false)) != nullptr) {
        core = 0;
    }
    fprintf(stderr, "engine: the sound's mixing on core %d\n", core);
    if (b.audio == nullptr) {
        fprintf(stderr, "engine: no thread for the sound\n");
        ndspSetCallback(nullptr, nullptr);
        ndspExit();
        if (b.stream_wave_data != nullptr) {
            linearFree(b.stream_wave_data);
            b.stream_wave_data = nullptr;
        }
        b.hw_streams = false;
        b.sound.set_streams_external(false);
        b.hw_voices = false;
        b.sound.set_voices_external(false);
        b.sound.set_pcm_allocator(nullptr, nullptr, nullptr);
        hw_pcm_base = nullptr;
        if (b.hw_pcm_pool != nullptr) {
            linearFree(b.hw_pcm_pool);
            b.hw_pcm_pool = nullptr;
        }
        linearFree(b.wave_data);
        b.wave_data = nullptr;
        b.sound.destroy();
        b.sound_made = false;
    }
}

void close_sound(Backend &b)
{
    if (!b.sound_made) {
        return;
    }
    b.audio_quit.store(true, std::memory_order_release);
    LightEvent_Signal(&b.audio_due);
    threadJoin(b.audio, U64_MAX);
    threadFree(b.audio);
    ndspChnWaveBufClear(0);
    if (b.hw_streams) {
        for (uint32_t i = 0; i < STREAM_HW_COUNT; i++) {
            ndspChnWaveBufClear(static_cast<int>(1U + i));
        }
    }
    if (b.hw_voices) {
        for (uint32_t i = 0; i < pc::Sound::HW_VOICES; i++) {
            ndspChnWaveBufClear(static_cast<int>(3U + i));
            b.hw_voice_active[i] = false;
        }
        b.hw_voices = false;
        b.sound.set_voices_external(false);
    }
    ndspSetCallback(nullptr, nullptr);
    ndspExit();
    b.sound.drain_deferred_pcm_frees();
    if (b.stream_wave_data != nullptr) {
        linearFree(b.stream_wave_data);
        b.stream_wave_data = nullptr;
    }
    b.hw_streams = false;
    linearFree(b.wave_data);
    b.sound.destroy();
    b.sound.set_pcm_allocator(nullptr, nullptr, nullptr);
    hw_pcm_base = nullptr;
    if (b.hw_pcm_pool != nullptr) {
        linearFree(b.hw_pcm_pool);
        b.hw_pcm_pool = nullptr;
    }
    b.sound_made = false;
}

} // namespace

sa_result sa_resource_create(sa_engine *engine, const sa_resource_desc *desc,
                             sa_handle *resource)
{
    if (engine == nullptr || desc == nullptr || resource == nullptr ||
        (desc->data == nullptr && desc->bytes != 0)) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    Resource made;
    pc::Image image;
    const uint8_t *gpu = nullptr;

    switch (desc->format) {
    case SA_FORMAT_MESH:
        if (desc->kind != SA_KIND_MESH ||
            !pc::mesh_view(desc->data, desc->bytes, made.mesh)) {
            return SA_ERR_INVALID;
        }
        /* a number of its own for the scene's reuse, which no later mesh
         * takes, though it take this one's place and handle */
        made.mesh.serial = ++mesh_serial;
        break;
    case SA_FORMAT_PIXELS: {
        sa_pixels size;

        if (desc->kind != SA_KIND_TEXTURE || desc->bytes < sizeof size) {
            return SA_ERR_INVALID;
        }
        memcpy(&size, desc->data, sizeof size);
        if (size.width == 0 || size.height == 0 || size.width > 4096 ||
            size.height > 4096 ||
            desc->bytes < sizeof size + (size.width * size.height * 4)) {
            return SA_ERR_INVALID;
        }
        const auto *rows = static_cast<const uint8_t *>(desc->data) + sizeof size;

        image.width = size.width;
        image.height = size.height;
        image.rgba.assign(rows, rows + (size.width * size.height * 4));
        break;
    }
    case SA_FORMAT_PVR:
        if (desc->kind != SA_KIND_TEXTURE ||
            !pvr_file(desc->data, desc->bytes, image)) {
            return SA_ERR_INVALID;
        }
        break;
    case SA_FORMAT_GPU: {
        sa_gpu_texels head;

        if (desc->kind != SA_KIND_TEXTURE || desc->bytes < sizeof head) {
            return SA_ERR_INVALID;
        }
        memcpy(&head, desc->data, sizeof head);
        if ((head.format != TEXELS_RGBA5551 && head.format != TEXELS_RGB565 &&
             head.format != TEXELS_RGBA4 && head.format != TEXELS_ETC1 &&
             head.format != TEXELS_ETC1A4) ||
            head.width < 8 || head.height < 8 || head.width > 1024 || head.height > 1024 ||
            (head.width & (head.width - 1)) || (head.height & (head.height - 1)) ||
            desc->bytes < sizeof head + texels_bytes(head.width, head.height, head.format)) {
            return SA_ERR_INVALID;
        }
        gpu = static_cast<const uint8_t *>(desc->data);
        break;
    }
    case SA_FORMAT_MATERIALS:
        if (desc->kind != SA_KIND_MATERIAL ||
            desc->bytes % sizeof(sa_material) != 0 ||
            desc->bytes / sizeof(sa_material) > MOST_MATERIALS) {
            return SA_ERR_INVALID;
        }
        made.materials = static_cast<const sa_material *>(desc->data);
        made.material_count = desc->bytes / sizeof(sa_material);
        break;
    default:
        return SA_ERR_INVALID;
    }
    /* the release's retirement takes the event reserved here */
    sa_result result = sa::event_reserve(*engine);

    if (result != SA_OK) {
        return result;
    }
    sa_handle handle = engine->resources.take(desc->kind);

    if (handle == SA_NULL) {
        engine->event_reserved--;
        return SA_ERR_FULL;
    }
    sa_gpu_texels head{};

    if (gpu != nullptr) {
        memcpy(&head, gpu, sizeof head);
    }
    if (desc->kind == SA_KIND_TEXTURE) {
        if (!(gpu != nullptr ? copy_texture(b, head, gpu + sizeof head, made.texture)
                             : make_texture(b, image, made.texture))) {
            fprintf(stderr, "engine: no room for a %lux%lu texture\n",
                    (unsigned long)(gpu ? head.width : image.width),
                    (unsigned long)(gpu ? head.height : image.height));
            engine->resources.give(handle);
            engine->event_reserved--;
            return SA_ERR_FULL;
        }
        b.texture_gen++;
    }
    b.resources[engine->resources.find(handle)] = std::move(made);
    *resource = handle;
    return SA_OK;
}

/* a resource's bytes are read during the calls that name it, into the
 * scene's corners, so it retires as it is released. a texture's own copy
 * goes once the GPU has drawn the last picture that may read it */
sa_result sa_resource_release(sa_engine *engine, sa_handle resource)
{
    if (engine == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    uint32_t kind = SA_HANDLE_KIND(resource);
    int32_t slot = engine->resources.find(resource);

    if (slot < 0 || (kind != SA_KIND_MESH && kind != SA_KIND_TEXTURE &&
                     kind != SA_KIND_MATERIAL)) {
        return SA_ERR_HANDLE;
    }
    if (b.resources[slot].texture != 0) {
        b.dying_textures.push_back(b.resources[slot].texture);
        b.texture_gen++;
    }
    b.resources[slot] = Resource{};
    engine->resources.give(resource);
    post(*engine, SA_EVENT_RETIRED, resource, 0);
    return SA_OK;
}

/* every resource has retired as it was released, and the GPU draws no
 * picture past its own end */
sa_result sa_pc_retire(sa_engine *engine)
{
    return engine == nullptr ? SA_ERR_INVALID : SA_OK;
}

sa_result sa_present_begin(sa_engine *engine, const sa_picture *picture)
{
    if (engine == nullptr || picture == nullptr ||
        backend(*engine).picture != nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    sa::Arena &arena = engine->pictures[0];
    sa_result result = sa::event_reserve(*engine);

    if (result != SA_OK) {
        return result;
    }
    arena.reset();
    b.shade_count = 0;
    b.last_shade = nullptr;
    b.last_shade_id = UINT32_MAX;
    b.light_count = 0;
    b.picture = &arena;
    b.views[0] = 0;
    for (uint32_t i = 1; i <= SA_VIEWS; i++) {
        b.views[i] = NO_VIEW;
    }
    b.homed = false;
    b.lens = picture->view;
    b.scene.begin(*picture);
    return SA_OK;
}

sa_result sa_present_fog(sa_engine *engine, const sa_fog *fog)
{
    if (engine == nullptr || fog == nullptr || backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    backend(*engine).scene.fog(*fog);
    return SA_OK;
}

sa_result sa_present_palettes(sa_engine *engine, const sa_palettes *palettes)
{
    if (engine == nullptr || palettes == nullptr ||
        backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    /* each picture opens with its palettes, the last picture's as a rule:
     * the same words keep their key and their texture, with no hash or
     * compare of the texture's rows again, and the scene reads them from
     * last, which changes only here, as a picture's draws are placed in
     * their calls */
    static uint32_t last[sizeof palettes->words / 4];
    static uint64_t last_key;
    static bool kept;

    if (kept && words_equal(last, palettes->words, sizeof last / 4)) {
        b.scene.palettes(last, last_key);
        return SA_OK;
    }
    void *copy = b.picture->take(sizeof palettes->words, 4);

    if (copy == nullptr) {
        return SA_ERR_FULL;
    }
    memcpy(copy, palettes->words, sizeof palettes->words);
    b.scene.palettes(static_cast<const uint32_t *>(copy));
    if (resident_corners != 0) {
        palette_texture(b, palettes->words);
    }
    memcpy(last, palettes->words, sizeof last);
    last_key = b.scene.palettes_key();
    kept = resident_corners == 0 || b.palette_made;
    return SA_OK;
}

sa_result sa_present_copy(sa_engine *engine, const void *data, uint32_t bytes,
                          uint32_t *payload)
{
    if (engine == nullptr || payload == nullptr ||
        (data == nullptr && bytes != 0) || backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    void *copy = b.picture->take(bytes, 4);

    if (copy == nullptr) {
        return SA_ERR_FULL;
    }
    memcpy(copy, data, bytes);
    *payload = static_cast<uint32_t>(static_cast<uint8_t *>(copy) -
                                     static_cast<uint8_t *>(b.picture->at(0)));
    return SA_OK;
}

sa_result sa_present_shade(sa_engine *engine, const sa_shade *shade)
{
    if (engine == nullptr || shade == nullptr || backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    /* the oldest shade gives way where the store is full: a later one with
     * the same id takes its place anyway */
    if (b.shade_count == sizeof b.shades / sizeof b.shades[0]) {
        memmove(b.shades, b.shades + 1, sizeof b.shades - sizeof b.shades[0]);
        b.shade_count--;
    }
    b.shades[b.shade_count++] = *shade;
    b.last_shade_id = shade->shade;
    b.last_shade = &b.shades[b.shade_count - 1];
    return SA_OK;
}

sa_result sa_present_lights(sa_engine *engine, const sa_lights *lights)
{
    if (engine == nullptr || lights == nullptr || backend(*engine).picture == nullptr ||
        lights->count > SA_LIGHTS) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    void *copy = b.picture->take(sizeof *lights, 4);

    if (copy == nullptr) {
        return SA_ERR_FULL;
    }
    memcpy(copy, lights, sizeof *lights);
    if (b.light_count == sizeof b.lights / sizeof b.lights[0]) {
        memmove(b.lights, b.lights + 1, sizeof b.lights - sizeof b.lights[0]);
        b.light_count--;
    }
    b.lights[b.light_count++] = static_cast<const sa_lights *>(copy);
    return SA_OK;
}

sa_result sa_present_view(sa_engine *engine, const sa_picture_view *view)
{
    if (engine == nullptr || view == nullptr || backend(*engine).picture == nullptr ||
        view->view == 0 || view->view > SA_VIEWS) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    if (b.views[view->view] != NO_VIEW) {
        return SA_ERR_INVALID;
    }
    b.views[view->view] = b.scene.view(view->value);
    return SA_OK;
}

sa_result sa_present_draw(sa_engine *engine, const sa_draw *draws, uint32_t count)
{
    if (engine == nullptr || (draws == nullptr && count != 0) ||
        backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    static uint32_t textures[MOST_MATERIALS];

    for (uint32_t i = 0; i < count; i++) {
        const sa_draw &d = draws[i];
        pc::MeshView mesh;

        if (d.flags & SA_DRAW_OUT) {
            continue;
        }
        if (d.mesh != SA_NULL) {
            Resource *r = live(*engine, d.mesh, SA_KIND_MESH);

            if (r == nullptr) {
                b.refused++;
                continue;
            }
            mesh = r->mesh;
        } else {
            uint32_t used = b.picture->used();

            if (d.payload >= used || d.payload % 4 != 0 ||
                !pc::mesh_view(b.picture->at(d.payload), used - d.payload, mesh)) {
                b.refused++;
                continue;
            }
        }
        Resource *m = live(*engine, d.materials, SA_KIND_MATERIAL);
        const sa_shade *shade = shade_of(b, d.shade);
        bool named = d.view <= SA_VIEWS && b.views[d.view] != NO_VIEW;

        if (m == nullptr || shade == nullptr || !named ||
            m->material_count < mesh.materials ||
            (shade->mode == SA_SHADE_PALETTE && !b.scene.has_palettes())) {
            b.refused++;
            continue;
        }
        const sa_lights *lights = nullptr;

        if (shade->mode == SA_SHADE_LIGHTS &&
            (lights = lights_of(b, d.shade)) == nullptr) {
            b.refused++;
            continue;
        }
        const uint32_t *tex_ptr = textures;
        bool ok = true;

        if (m->resolved_gen == b.texture_gen) {
            ok = m->resolved_ok;
            tex_ptr = m->resolved_textures.data();
        } else {
            uint32_t n = std::min(m->material_count, MOST_MATERIALS);

            m->resolved_textures.resize(n);
            for (uint32_t k = 0; k < n; k++) {
                ok = ok && texture_of(*engine, m->materials[k].texture, m->resolved_textures[k]);
            }
            m->resolved_ok = ok;
            m->resolved_gen = b.texture_gen;
            tex_ptr = m->resolved_textures.data();
        }
        if (!ok || !b.scene.room(mesh.triangles)) {
            b.refused++;
            continue;
        }
        uint32_t view = take_view(b, d.view);

        uint64_t drawn = sa3ds_profile_tick();

        b.scene.draw(d, mesh, m->materials, tex_ptr, *shade, lights, view);
        sa3ds_ticks_meshes += sa3ds_profile_tick() - drawn;
    }
    return SA_OK;
}

sa_result sa_present_sprite(sa_engine *engine, const sa_sprite *sprites, uint32_t count)
{
    if (engine == nullptr || (sprites == nullptr && count != 0) ||
        backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    for (uint32_t i = 0; i < count; i++) {
        const sa_sprite &s = sprites[i];
        uint32_t texture;
        bool screen = (s.flags & SA_SPRITE_SCREEN) != 0;
        bool named = s.view <= SA_VIEWS && b.views[s.view] != NO_VIEW;

        if (!texture_of(*engine, s.texture, texture) || !named || !b.scene.room(2)) {
            b.refused++;
            continue;
        }
        b.scene.sprite(s, texture, screen ? 0 : take_view(b, s.view));
    }
    return SA_OK;
}

sa_result sa_present_triangles(sa_engine *engine, const sa_triangles *triangles,
                               const sa_point *points)
{
    if (engine == nullptr || triangles == nullptr || points == nullptr ||
        backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);
    const sa_triangles &t = *triangles;
    uint32_t texture;
    bool screen = (t.flags & SA_TRIANGLES_SCREEN) != 0;
    bool named = t.view <= SA_VIEWS && b.views[t.view] != NO_VIEW;

    if (!texture_of(*engine, t.texture, texture) || !named ||
        !b.scene.room(t.form == SA_TRIANGLES_LINES ? 2U * t.count : t.count)) {
        b.refused++;
        return SA_OK;
    }
    b.scene.triangles(t, points, texture, screen ? 0 : take_view(b, t.view));
    return SA_OK;
}

sa_result sa_present_end(sa_engine *engine)
{
    if (engine == nullptr || backend(*engine).picture == nullptr) {
        return SA_ERR_INVALID;
    }
    Backend &b = backend(*engine);

    uint64_t began = svcGetSystemTick();

    sa3ds_draw_step = 1;
    uint64_t ended = sa3ds_profile_tick();

    {
        uint64_t worked, reused;

        b.scene.reuse_counts(worked, reused);
        {
            uint64_t draws, uploaded, refused, span;

            b.scene.resident_counts(draws, uploaded, refused, span);
            resident_span = std::max(resident_span, span);
            resident_drawn += draws;
            resident_uploaded += uploaded;
            resident_refused += refused;
        }
        reuse_worked += worked;
        reuse_reused += reused;
    }
    b.scene.finish_sort_only();
    sa3ds_ticks_parts[0] += sa3ds_profile_tick() - ended;
    render(b);
    sa3ds_draw_step = 0;
    sa3ds_ticks_render += svcGetSystemTick() - began;
    if (b.picture->used() > sa3ds_arena_most) {
        sa3ds_arena_most = b.picture->used();
    }
    b.picture = nullptr;
    b.pictures++;
    post(*engine, SA_EVENT_PRESENTED, SA_NULL, 0);
    return SA_OK;
}

sa_result sa_present_ended(sa_engine *engine, uint32_t instance)
{
    (void)instance;
    return engine == nullptr ? SA_ERR_INVALID : SA_OK;
}

/* whether the next frame may split into two pictures. a split adds a
 * picture's drawing to the frame and nothing to the game's logic, so where a
 * frame's work and a second drawing don't fit in its two vsyncs, 60 would
 * slow the game itself, its logic and its sound with it. the game asks once a
 * frame, and this measures the frame since: its busy time, all but the waits
 * for a vsync, and its drawing, the client's records through the GPU's
 * submission (front.c). at 30 it grants 60 where the busy time and
 * SIXTY_COST times the drawing come under SIXTY_ENTER of the frame: in
 * Emerald Coast a split frame's busy time grew by some twice the drawing a
 * whole frame took, the split's second picture costing more than its first.
 * at 60 it falls back where the busy time passes SIXTY_LEAVE. each is an
 * average over some 8 frames, and a change holds SIXTY_HOLD frames, a fall
 * back from 60 SIXTY_RETRY, so a passing spike moves neither and a frame
 * that can't hold 60 tries it seldom. a frame at 60 that runs past its two
 * vsyncs by SIXTY_LATE slows the game itself, and SIXTY_LATE_MOST of them
 * among SIXTY_HOLD frames fall back at once, whatever the averages say */
constexpr float SIXTY_ENTER = 0.85F;
constexpr float SIXTY_LEAVE = 0.95F;
constexpr float SIXTY_COST = 2.5F;
constexpr float SIXTY_LATE = 1.05F;
constexpr uint32_t SIXTY_LATE_MOST = 3;
constexpr uint32_t SIXTY_HOLD = 30;
constexpr uint32_t SIXTY_RETRY = 300;
constexpr uint32_t SIXTY_WARM = 8;

bool sixty()
{
    extern uint64_t sa3ds_ticks_give_ever, sa3ds_ticks_wait_ever;
    static uint64_t last_tick, last_give, last_wait;
    static float busy_avg, draw_avg;
    static bool split;
    static uint32_t held, measured, late, late_window;
    const float frame = 2.0F * SYSCLOCK_ARM11 / 59.94F;
    uint64_t now = svcGetSystemTick();
    uint64_t give = sa3ds_ticks_give_ever, wait = sa3ds_ticks_wait_ever;

    if (last_tick != 0) {
        float all = (float)(now - last_tick);
        float wait_dt = wait >= last_wait ? (float)(wait - last_wait) : 0.0F;
        float busy = std::max(0.0F, std::min(all, all - wait_dt));
        float draw = give >= last_give ? std::min(all, (float)(give - last_give)) : 0.0F;

        /* a load's frame, seconds long, says nothing of play's */
        if (all < 4.0F * frame) {
            busy_avg += (busy - busy_avg) / 8.0F;
            draw_avg += (draw - draw_avg) / 8.0F;
            measured++;
            if (split) {
                late += all > SIXTY_LATE * frame;
                if (++late_window >= SIXTY_HOLD) {
                    late = late_window = 0;
                }
            }
        }
    }
    last_tick = now;
    last_give = give;
    last_wait = wait;
    static uint32_t underruns_seen;
    uint32_t underruns = audio_underruns;
    bool starved = underruns != underruns_seen;

    underruns_seen = underruns;
    if (split && (late >= SIXTY_LATE_MOST || starved)) {
        split = false;
        held = SIXTY_RETRY;
        late = late_window = 0;
        fprintf(stderr, "engine: 30 fps, %s at 60\n",
                starved ? "the sound starved" : "frames late");
        return split;
    }
    if (held > 0 || measured < SIXTY_WARM) {
        held -= held > 0;
        return split;
    }
    /* on one thread a frame's drawing adds to its busy time. on the drawing's
     * thread the two run side by side, the game's thread waiting for the
     * drawing only where it lags, so a frame fits where the larger fits */
    bool wanted;

    if (sa3ds_drawing_thread) {
        wanted = split ? std::max(busy_avg, draw_avg) < SIXTY_LEAVE * frame
                       : std::max(busy_avg, SIXTY_COST * draw_avg) < SIXTY_ENTER * frame;
    } else {
        wanted = split ? busy_avg < SIXTY_LEAVE * frame
                       : busy_avg + SIXTY_COST * draw_avg < SIXTY_ENTER * frame;
    }

    if (wanted != split) {
        split = wanted;
        late = late_window = 0;
        held = split ? SIXTY_HOLD : SIXTY_RETRY;
        fprintf(stderr, "engine: %d fps, a frame busy %.1f ms and drawing %.1f\n", split ? 60 : 30,
                busy_avg * 1000.0F / SYSCLOCK_ARM11, draw_avg * 1000.0F / SYSCLOCK_ARM11);
    }
    return split;
}

sa_result sa_present_mode(sa_engine *engine, const sa_mode *asked, sa_mode *applied)
{
    if (engine == nullptr || asked == nullptr || applied == nullptr) {
        return SA_ERR_INVALID;
    }
    *applied = *asked;
    /* the game asks 60 in play, where its 30 frames a second each split into
     * two pictures, its logic still at 30. settings.txt's "fps 30" holds
     * every frame at one, and else sixty() grants 60 only where a frame fits */
    applied->rate = sa3ds_fps == 60 && asked->rate == 60 && sixty() ? 60 : 30;
    applied->held = asked->rate != applied->rate ? 'r' : 0;
    return SA_OK;
}

sa_result sa_present_window(sa_engine *engine, uint32_t aspect)
{
    (void)aspect;
    return engine == nullptr ? SA_ERR_INVALID : SA_OK;
}

/* a scene the game gives whole, as an act loads: the 3DS keeps none, so each
 * call answers SA_OK and keeps nothing */
sa_result sa_scene_begin(sa_engine *engine, const sa_scene *scene)
{
    return engine == nullptr || scene == nullptr ? SA_ERR_INVALID : SA_OK;
}

sa_result sa_scene_shade(sa_engine *engine, const sa_shade *shade)
{
    return engine == nullptr || shade == nullptr ? SA_ERR_INVALID : SA_OK;
}

sa_result sa_scene_part(sa_engine *engine, const sa_draw *parts, uint32_t count)
{
    return engine == nullptr || (parts == nullptr && count != 0) ? SA_ERR_INVALID
                                                                 : SA_OK;
}

sa_result sa_scene_end(sa_engine *engine)
{
    return engine == nullptr ? SA_ERR_INVALID : SA_OK;
}

sa_result sa_scene_ended(sa_engine *engine, uint32_t scene)
{
    (void)scene;
    return engine == nullptr ? SA_ERR_INVALID : SA_OK;
}

sa_result sa_scene_lighting(sa_engine *engine, const sa_lighting *lighting)
{
    return engine == nullptr || lighting == nullptr ? SA_ERR_INVALID : SA_OK;
}

int sa_3ds_sound(sa_engine *engine)
{
    return engine != nullptr && backend(*engine).sound_made;
}

int sa_3ds_wide(sa_engine *engine)
{
    (void)engine;
    return 1;
}

void sa_3ds_close(sa_engine *engine)
{
    if (engine == nullptr || *static_cast<Backend **>(engine->backend) == nullptr) {
        return;
    }
    Backend &b = backend(*engine);

    fprintf(stderr, "engine: %lu pictures, %lu draws refused\n",
            (unsigned long)b.pictures, (unsigned long)b.refused);
    vmu_game_stop(VMU_GAME_OFF);
    close_sound(b);
    vram_stage_flush(b);
    if (b.vram_stage != nullptr) {
        linearFree(b.vram_stage);
        b.vram_stage = nullptr;
    }
    if (b.gpu) {
        for (Texture &t : b.textures) {
            if (t.live) {
                C3D_TexDelete(&t.tex);
                t.live = false;
            }
        }
        C3D_Fini();
        b.gpu = false;
    }
}
