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
 * the picture is the game's 640 by 480, squeezed onto the top screen's 400
 * by 240. the game draws 16:9 there, which is near the screen's 5:3 */
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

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
/* the lock the drawing's thread holds, which a storage call from the game's
 * thread takes too (front.c) */
extern "C" LightLock sa3ds_engine_lock;
/* the game's mode, src/main.h's enum game_mode: 4 and 5 are play in a stage
 * or a field, and 9 a stage the menus picked */
extern "C" int game_mode;
/* settings.txt's "aa 0" draws the top screen without its supersampling, and
 * "fps 30" holds the game at one picture a frame (front.c) */
extern "C" int sa3ds_antialias, sa3ds_fps, sa3ds_resident, sa3ds_batch_sort, sa3ds_corner_limit;
uint64_t merged_batches;

/* State binding remains citro3d's; only the fixed array-draw packet is
 * copied as one block after the first ordinary draw of a framebuffer. */
extern "C" void C3Di_UpdateContext(void);
extern "C" int sa3ds_uniforms_unchanged;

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
/* 65536 of 28 bytes: 98304 left too little linear memory for the textures
 * Emerald Coast loads as its hotel comes into view */
constexpr uint32_t RESIDENT_CORNERS_OLD = 1U << 16;
/* the frame's own corners still carry every blend, sprite and draw the
 * resident area can't: with resident lighting on, Emerald Coast's busiest
 * picture held 22194 with its blend list, and 16384 cut Sonic's face and the
 * palms from the draw list's end */
constexpr uint32_t MOST_CORNERS_OLD_RESIDENT = 1U << 15;
uint32_t resident_corners = 0;
/* the resident area lies in VRAM, which needs no flush of the CPU's cache */
bool lit_in_vram = false;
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
/* the sound's buffers on the DSP, and the frames of two samples each holds:
 * four of 1024 frames keep some 90 ms ahead of the DSP */
constexpr uint32_t AUDIO_BUFFERS = 4;
constexpr uint32_t AUDIO_FRAMES = 1024;

/* a corner as the GPU takes it: clip space, uv, and RGBA bytes */
struct Corner {
    float at[4];
    float uv[2];
    uint32_t color;
};

struct Texture {
    C3D_Tex tex;
    bool live = false;
    sa3ds_texture_commands commands;
};

struct Resource {
    pc::MeshView mesh;
    const sa_material *materials = nullptr;
    uint32_t material_count = 0;
    uint32_t texture = 0; /* its index in textures, from 1 */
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
    C3D_Tex palette_tex;
    bool palette_made = false;
    /* palette_words newer than the texture's texels */
    bool palette_due = false;
    uint32_t palette_words[SA_PALETTES * SA_PALETTE_ENTRIES * 2] = {};
    std::vector<Resource> resources;
    /* textures by index - 1, and the indices free for reuse. a texture
     * released goes once the GPU's last picture is drawn */
    std::vector<Texture> textures;
    std::vector<uint32_t> free_textures;
    std::vector<uint32_t> dying_textures;
    pc::Scene scene;
    sa::Arena *picture = nullptr;
    sa_shade shades[256];
    uint32_t shade_count = 0;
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
    volatile bool audio_quit = false;
    LightEvent audio_due;
    ndspWaveBuf waves[AUDIO_BUFFERS];
    int16_t *wave_data = nullptr;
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

const sa_shade *shade_of(const Backend &b, uint32_t id)
{
    for (uint32_t i = b.shade_count; i > 0; i--) {
        if (b.shades[i - 1].shade == id) {
            return &b.shades[i - 1];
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

/* a texture's place among the backend's */
uint32_t keep_texture(Backend &b, const Texture &made)
{
    if (!b.free_textures.empty()) {
        uint32_t index = b.free_textures.back();

        b.free_textures.pop_back();
        b.textures[index - 1] = made;
        return index;
    }
    b.textures.push_back(made);
    return (uint32_t)b.textures.size();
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

    if (!C3D_TexInit(&made.tex, (u16)w, (u16)h, (GPU_TEXCOLOR)format)) {
        return false;
    }
    texels_make16(image.rgba.data(), image.width, image.height, format,
                  static_cast<uint16_t *>(made.tex.data), w, h, columns);
    C3D_TexFlush(&made.tex);
    made.live = true;
    made.commands = sa3ds_make_texture_commands(made.tex);
    index = keep_texture(b, made);
    return true;
}

/* texels the host made ready (SA_FORMAT_GPU), copied as they are */
bool copy_texture(Backend &b, const sa_gpu_texels &head, const uint8_t *texels, uint32_t &index)
{
    Texture made;

    sa3ds_texture_step = 3;
    if (!C3D_TexInit(&made.tex, head.width, head.height, (GPU_TEXCOLOR)head.format)) {
        return false;
    }
    sa3ds_texture_step = 4;
    memcpy(made.tex.data, texels, texels_bytes(head.width, head.height, head.format));
    sa3ds_texture_step = 5;
    C3D_TexFlush(&made.tex);
    sa3ds_texture_step = 2;
    made.live = true;
    made.commands = sa3ds_make_texture_commands(made.tex);
    index = keep_texture(b, made);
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
    /* a lit draw's point color is its palette's, the second texture's */
    const GPU_TEVSRC color = lit ? GPU_TEXTURE1 : GPU_PRIMARY_COLOR;

    C3D_TexEnvInit(env);
    if (!textured) {
        C3D_TexEnvSrc(env, C3D_Both, color, color,
                      color);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        return;
    }
    bool decal = (flags & pc::BATCH_DECAL) != 0;
    bool opaque = (flags & pc::BATCH_OPAQUE) != 0;

    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, color,
                  color);
    C3D_TexEnvFunc(env, C3D_RGB, decal ? GPU_REPLACE : GPU_MODULATE);
    if (opaque) {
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
bool resident_rows(const Backend &b, const float *w, const float *l, float *out)
{
    /* in floats: the PICA200 takes the rows in 24 bits, and the draw's point
     * goes less the camera's before any product, so a far point keeps its
     * place. the VFP's doubles took 1% of an Old 3DS frame here */
    const float t[3] = {w[3] - b.camera[0], w[7] - b.camera[1], w[11] - b.camera[2]};

    for (int i = 0; i < 4; i++) {
        const float *p = &b.world_place[i * 4];

        out[i * 4] = p[0] * w[0] + p[1] * w[4] + p[2] * w[8];
        out[i * 4 + 1] = p[0] * w[1] + p[1] * w[5] + p[2] * w[9];
        out[i * 4 + 2] = p[0] * w[2] + p[1] * w[6] + p[2] * w[10];
        out[i * 4 + 3] = p[0] * t[0] + p[1] * t[1] + p[2] * t[2] + p[3];
    }
    /* the normals come times LIT_NORMAL_SCALE, so the light goes divided by
     * it. the palette's row's middle, of the texture's 8. the PICA200's t
     * runs up from the texture's last row in memory, where palette_texture
     * writes palette 7 */
    out[16] = l[0] / pc::LIT_NORMAL_SCALE;
    out[17] = l[1] / pc::LIT_NORMAL_SCALE;
    out[18] = l[2] / pc::LIT_NORMAL_SCALE;
    out[19] = (7.5F - l[3]) * 0.125F;
    /* the env map's rows: the view's first two rows times the draw's turn,
     * which Scene::placed applies to a normal in two steps */
    const float *v = b.scene.world_to_view();

    for (int r = 0; r < 2; r++) {
        for (int k = 0; k < 3; k++) {
            out[20 + r * 4 + k] =
                (v[r * 4] * w[k] + v[r * 4 + 1] * w[4 + k] + v[r * 4 + 2] * w[8 + k]) /
                pc::LIT_NORMAL_SCALE;
        }
        out[20 + r * 4 + 3] = 0.0F;
    }
    for (int i = 0; i < 28; i += 4) {
        if (!sendable(out[i], out[i + 1], out[i + 2]) || !sendable(out[i + 3], 0.0F, 0.0F)) {
            return false;
        }
    }
    return true;
}

/* place's rows for a resident draw, as resident_rows made them: the
 * picture's world rows times its own matrix, its point less the camera's in
 * the CPU's full floats, as place subtracts it from a world corner. then its
 * light, l in the draw's own space and the palette's row. they go straight
 * into the command buffer, the four rows and the light in one write where the
 * shader keeps them together, as citro3d's C3D_UpdateUniforms writes a run of
 * dirty uniforms. citro3d's own copy takes the same values, left clean: a
 * later upload sends what the GPU holds, and no draw of a resident run scans
 * the uniforms for dirty ones
 * (github.com/devkitPro/citro3d/blob/v1.7.1/source/uniforms.c) */
void send_resident_uniforms(const Backend &b, const float *made)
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
    for (int r = 0; r < 2; r++) {
        env[r].x = made[20 + r * 4];
        env[r].y = made[21 + r * 4];
        env[r].z = made[22 + r * 4];
        env[r].w = made[23 + r * 4];
    }
    if (b.lit_light == b.lit_place + 4 && b.lit_env == b.lit_place + 5) {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_place);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(rows), 28);
    } else {
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_place);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(rows), 16);
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_light);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(light), 4);
        GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_env);
        GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(env), 8);
    }
}

/* which uv a resident batch's corners take, the mesh's or the env map's, as
 * the lit shader's sel picks it, written as send_resident_uniforms writes */
void send_resident_sel(const Backend &b, bool env)
{
    C3D_FVec *sel = &C3D_FVUnif[GPU_VERTEX_SHADER][b.lit_sel];

    sel->x = env ? 0.0F : 1.0F;
    sel->y = env ? 1.0F : 0.0F;
    sel->z = 0.0F;
    sel->w = 0.0F;
    GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000U | (u32)b.lit_sel);
    GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, reinterpret_cast<u32 *>(sel), 4);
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
    GPUCMD_AddRawCommands(packet, 22);
}

/* a single-sided face that turns away goes, as the PC's raster drops it: its
 * front winds counter-clockwise on the screen, y up. place's turn of the
 * picture onto the GPU's axes keeps a winding, as Mtx_PerspTilt's does.
 * without it, a translucent shape showed its inside through its outside.
 * the bottom screen's HUD, which place_bottom moves, culls nothing */
void draw_batches(Backend &b, const std::vector<Placed> &placed, float separation,
                  bool culls)
{
    /* the state the last batch set, so a batch sets only what differs: each
     * of citro3d's calls marks state the next draw sends the GPU again */
    float shown = NAN;
    int placed_world = -1;
    /* the resident draw in hand: its rows, and whether the GPU can take them */
    bool resident_bad = false;
    float resident_made[28];
    uint32_t bound = UINT32_MAX, sampled = UINT32_MAX, combined = UINT32_MAX;
    uint32_t blended = UINT32_MAX, tested = UINT32_MAX;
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
    int env_sent = -1; /* the sel last sent: 0 the mesh's uv, 1 the env map's */

    for (const Placed &p : placed) {
        const pc::Batch &batch = *p.batch;
        const pc::State &s = batch.state;
        bool lit = (s.flags & pc::BATCH_RESIDENT) != 0;

        if (lit != lit_bound) {
            /* each program keeps its own uniforms' places: the next batch
             * sets them all again */
            C3D_BindProgram(lit ? &b.lit_program : &b.program);
            C3D_SetAttrInfo(lit ? &b.lit_attributes : &b.attributes);
            C3D_SetBufInfo(lit ? &b.lit_buffers : &b.buffers);
            if (lit && b.palette_made) {
                C3D_TexBind(1, &b.palette_tex);
            }
            lit_bound = lit;
            env_sent = -1;
            placed_world = -1;
            shown = NAN;
            combined = UINT32_MAX;
            packet_ready = false;
        }
        float shift = s.flags & pc::BATCH_SCREEN ? 0.0F : separation;
        int world = (s.flags & pc::BATCH_SCREEN) ? 0 : 1;

        if (world && b.world_bad) {
            continue;
        }

        bool uniforms_changed = false;
        bool resident_due = false;
        if (s.flags & pc::BATCH_RESIDENT) {
            /* each resident draw's own rows; the next batch sets its own. a
             * draw whose rows the GPU can't take goes undrawn, as guard
             * collapses a placed triangle it can't take */
            if (placed_world != 2 + (int)s.reserved) {
                resident_due = true;
                placed_world = 2 + (int)s.reserved;
                resident_bad = !resident_rows(b, b.scene.resident_world(s.reserved),
                                              b.scene.resident_light(s.reserved), resident_made);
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
            C3D_Tex *tex = &b.textures[s.texture - 1].tex;
            GPU_TEXTURE_FILTER_PARAM filter =
                (s.sample & pc::SAMPLE_FILTER) == SA_FILTER_POINT ? GPU_NEAREST
                                                                  : GPU_LINEAR;

            C3D_TexSetFilter(tex, filter, filter);
            C3D_TexSetWrap(tex,
                           wrap(s.sample, pc::SAMPLE_CLAMP_U, pc::SAMPLE_FLIP_U),
                           wrap(s.sample, pc::SAMPLE_CLAMP_V, pc::SAMPLE_FLIP_V));
            C3D_TexBind(0, tex);
            batch_counts[1]++;
            bound = s.texture;
            sampled = s.sample;
        }
        uint32_t combine_key = (s.flags & (pc::BATCH_DECAL | pc::BATCH_OPAQUE)) |
                               (textured ? 1U << 31 : 0) | (lit ? 1U << 30 : 0);

        if (combine_key != combined) {
            batch_counts[2]++;
            combine(s.flags, textured, lit);
            combined = combine_key;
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
        if (C3D_GetCmdBufUsage() >= CMDBUF_FULL) {
            dropped_batches += (uint32_t)(&placed.back() - &p) + 1;
            return;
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
            send_resident_uniforms(b, resident_made);
            resident_due = false;
        }
        if (lit && env_sent != ((s.flags & pc::BATCH_ENV) != 0)) {
            env_sent = (s.flags & pc::BATCH_ENV) != 0;
            send_resident_sel(b, env_sent != 0);
        }
        draw_triangles(packet, packet_ready, p.first, p.count, uniforms_changed);
        sa3ds_bound_texture = nullptr;
        sa3ds_bound_texture_commands = nullptr;
        batch_counts[0]++;
    }
    /* the next caller draws placed corners under the plain shader */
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
std::vector<Placed> top, under;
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
    uint64_t begin_at = sa3ds_profile_tick();
    /* no wait for a vblank: the runner paces the game's frames itself */
    sa3ds_draw_step = 2;
    C3D_FrameBegin(0);
    write_palette_texture(b);
    sa3ds_draw_step = 3;
    sa3ds_ticks_begin += sa3ds_profile_tick() - begin_at;
    uint64_t part_at = sa3ds_profile_tick();
    /* the GPU has drawn the last picture, so what it read may go */
    for (uint32_t index : b.dying_textures) {
        C3D_TexDelete(&b.textures[index - 1].tex);
        b.textures[index - 1].live = false;
        b.free_textures.push_back(index);
    }
    b.dying_textures.clear();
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
    size_t run = 0;
    /* only batches that write depth, where depth decides what covers: one
     * that writes none, a decal and an offset surface lean on the draws'
     * order, and keep it */
    auto sortable = [](const pc::Batch &batch) {
        return (batch.state.flags & (pc::BATCH_SCREEN | pc::BATCH_DECAL | pc::BATCH_OFFSET)) == 0 &&
               (batch.state.flags & pc::BATCH_OPAQUE) != 0 && !batch.state.blend &&
               batch.state.depth_write;
    };
    auto end_run = [&]() {
        std::stable_sort(order.begin() + run, order.end(),
                         [](const pc::Batch *x, const pc::Batch *y) {
                             /* the resident draws together, under one shader */
                             uint32_t rx = x->state.flags & pc::BATCH_RESIDENT;
                             uint32_t ry = y->state.flags & pc::BATCH_RESIDENT;

                             if (rx != ry) {
                                 return rx > ry;
                             }
                             if (x->state.texture != y->state.texture) {
                                 return x->state.texture < y->state.texture;
                             }
                             return memcmp(&x->state, &y->state, sizeof x->state) < 0;
                         });
        run = order.size();
    };

    order.clear();
    for (const pc::Batch &batch : batches) {
        if (!sa3ds_batch_sort || !sortable(batch)) {
            end_run();
        }
        order.push_back(&batch);
        if (!sa3ds_batch_sort || !sortable(batch)) {
            run = order.size();
        }
    }
    end_run();
    b.geometry_dropped_batches = 0;
    for (auto at = order.cbegin(); at != order.cend(); ++at) {
        const pc::Batch &batch = **at;
        bool screen = (batch.state.flags & pc::BATCH_SCREEN) != 0;

        if (batch.state.flags & pc::BATCH_RESIDENT) {
            top.push_back(Placed{&batch, batch.first, batch.count / 3 * 3});
            continue;
        }
        if (sent + batch.count > most_corners) {
            /* The entire suffix is skipped, including any resident or HUD batches. */
            b.geometry_dropped_batches = static_cast<uint32_t>(order.cend() - at);
            geometry_overflow_batches.fetch_add(b.geometry_dropped_batches, std::memory_order_relaxed);
            geometry_overflow_pictures.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (screen && play && (batch.state.flags & pc::BATCH_SPRITE_2D)) {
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
            if (screen) {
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
             * joins its draw */
            if (!top.empty() && top.back().first + top.back().count == sent &&
                batch.count % 3 == 0 && !screen &&
                !(top.back().batch->state.flags & (pc::BATCH_RESIDENT | pc::BATCH_SCREEN)) &&
                memcmp(&top.back().batch->state, &batch.state, sizeof batch.state) == 0) {
                top.back().count += batch.count;
                merged_batches++;
            } else {
                top.push_back(Placed{&batch, sent, batch.count / 3 * 3});
            }
        }
        sent += batch.count;
    }
    uint32_t drop = sent;

    sent = backdrop(b, sent);
    sa3ds_ticks_parts[1] += sa3ds_profile_tick() - part_at;
    part_at = sa3ds_profile_tick();
    GSPGPU_FlushDataCache(b.corners, sent * sizeof(Corner));
    sa3ds_ticks_parts[2] += sa3ds_profile_tick() - part_at;
    part_at = sa3ds_profile_tick();

    /* the 3D slider: at 0 the left eye's picture alone, which the screen
     * shows to both */
    float slider = osGet3DSliderState();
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
    C3D_RenderTargetClear(b.bottom, C3D_CLEAR_ALL, 0x000000ff, 0);
    C3D_FrameDrawOn(b.bottom);
    C3D_CullFace(GPU_CULL_NONE);
    if (sent > drop) {
        draw_backdrop(b, drop);
    }
    sa3ds_draw_step = 5;
    draw_batches(b, under, 0.0F, false);
    sa3ds_draw_step = 6;
    cmdbuf_peak = std::max(cmdbuf_peak, C3D_GetCmdBufUsage());
    sa3ds_ticks_parts[3] += sa3ds_profile_tick() - part_at;
    part_at = sa3ds_profile_tick();
    sent_by = &b;
    sent_corners = sent;
    memcpy(sent_place, b.world_place, sizeof sent_place);
    memcpy(sent_camera, b.camera, sizeof sent_camera);
    sent_slider = slider;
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

sa_result sa::backend_create(sa_engine &engine)
{
    Backend *b = new (std::nothrow) Backend;

    *static_cast<Backend **>(engine.backend) = b;
    if (b == nullptr) {
        return SA_ERR_FULL;
    }
    b->started = svcGetSystemTick();
    b->resources.resize(engine.desc.resources);
    b->textures.reserve(engine.desc.resources);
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
    fprintf(stderr, "engine: the top screen %s\n",
            top_flags == AA_DISPLAY_FLAGS ? "supersampled 2x1" : "without antialiasing");
    C3D_RenderTargetSetOutput(b->target, GFX_TOP, GFX_LEFT, top_flags);
    C3D_RenderTargetSetOutput(b->right, GFX_TOP, GFX_RIGHT, top_flags);
    gfxSet3D(true);
    b->bottom = C3D_RenderTargetCreate(BOTTOM_H, BOTTOM_W, GPU_RB_RGBA8,
                                       GPU_RB_DEPTH24_STENCIL8);
    C3D_RenderTargetSetOutput(b->bottom, GFX_BOTTOM, GFX_LEFT, DISPLAY_FLAGS);
    b->shader_dvlb = DVLB_ParseFile((u32 *)draw_v_shbin, draw_v_shbin_size);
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
        /* in VRAM where it has room: the GPU reads a vertex buffer there as
         * well, and the textures, which an Old 3DS's linear memory runs short
         * of (Mystic Ruins), keep its 1.8 MB. the CPU writes VRAM uncached */
        /* an Old 3DS's VRAM takes a larger ring where it has the room,
         * which its frame's single-size targets leave: a picture of Twinkle
         * Park's spans some 36000 corners, past half of 65536, and each
         * entry past half the ring's age went up again each picture */
        b->lit = nullptr;
        if (!sa3ds_has_core2) {
            /* VRAM's banks take an allocation within one, and the targets
             * leave neither whole: the largest ring up to twice the size
             * that one holds, in steps of 4096 corners */
            for (uint32_t corners = 2 * resident_corners; corners > resident_corners;
                 corners -= 4096) {
                b->lit = static_cast<pc::LitCorner *>(vramAlloc(corners * sizeof(pc::LitCorner)));
                if (b->lit != nullptr) {
                    resident_corners = corners;
                    break;
                }
            }
        }
        if (b->lit == nullptr) {
            b->lit = static_cast<pc::LitCorner *>(vramAlloc(resident_corners * sizeof(pc::LitCorner)));
        }
        lit_in_vram = b->lit != nullptr;
        if (!lit_in_vram) {
            b->lit = static_cast<pc::LitCorner *>(linearAlloc(resident_corners * sizeof(pc::LitCorner)));
        }
        b->lit_dvlb = DVLB_ParseFile((u32 *)lit_v_shbin, lit_v_shbin_size);
        if (b->lit == nullptr || b->lit_dvlb == nullptr) {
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
    hidCircleRead(&circle);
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
    bool ok = fclose(file) == 0 && put == bytes;

    if (!ok) {
        remove(fresh.c_str());
        return SA_ERR_IO;
    }
    remove(name);
    if (rename(fresh.c_str(), name) != 0) {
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
    out[0] = out[1] = 0;
    if (engine != nullptr && *static_cast<Backend **>(engine->backend) != nullptr) {
        backend(*engine).scene.resident_sizes(out[0], out[1]);
    }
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
    if (sent_by == nullptr) {
        return;
    }
    FILE *out = fopen(path, "wb");

    if (out == nullptr) {
        return;
    }
    Backend &b = *sent_by;
    u32 status = 0;

    GSPGPU_ReadHWRegs(0x400034, &status, 4);
    uint32_t head[4] = {sent_corners, (uint32_t)top.size(), (uint32_t)under.size(), status};

    fwrite("SAHANG1", 1, 8, out);
    fwrite(head, 4, 4, out);
    fwrite(sent_place, 4, 16, out);
    fwrite(sent_camera, 4, 3, out);
    fwrite(&sent_slider, 4, 1, out);
    for (const std::vector<Placed> *list : {&top, &under}) {
        for (const Placed &p : *list) {
            const pc::State &s = p.batch->state;
            uint32_t words[5] = {p.first, p.count, s.flags, s.texture, s.sample};
            uint8_t bytes[8] = {s.blend, s.src, s.dst, s.depth, s.depth_write, s.cull, 0xff, 0};
            uint16_t side[2] = {0, 0};

            if (s.texture != 0 && s.texture <= b.textures.size()) {
                const C3D_Tex &t = b.textures[s.texture - 1].tex;

                bytes[6] = (uint8_t)t.fmt;
                side[0] = t.width;
                side[1] = t.height;
            }
            fwrite(words, 4, 5, out);
            fwrite(bytes, 1, 8, out);
            fwrite(side, 2, 2, out);
        }
    }
    fwrite(b.corners, sizeof(Corner), std::min(sent_corners, most_corners), out);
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

void audio_main(void *data)
{
    Backend &b = *static_cast<Backend *>(data);

    fpscr_write((fpscr_read() & ~(FPSCR_ROUNDING | FPSCR_TRAPS)) | FPSCR_NEAREST |
                FPSCR_RUNFAST);
    bool started = false;

    while (!b.audio_quit) {
        sa3ds_audio_busy = 1;
        uint32_t played = 0;

        for (const ndspWaveBuf &wave : b.waves) {
            played += wave.status == NDSP_WBUF_FREE || wave.status == NDSP_WBUF_DONE;
        }
        if (started && played == AUDIO_BUFFERS) {
            audio_underruns++;
        }
        started = true;
        for (ndspWaveBuf &wave : b.waves) {
            if (wave.status != NDSP_WBUF_FREE && wave.status != NDSP_WBUF_DONE) {
                continue;
            }
            uint64_t mixing = svcGetSystemTick();

            b.sound.render(wave.data_pcm16, AUDIO_FRAMES);
            mixing = svcGetSystemTick() - mixing;
            sa3ds_ticks_audio += mixing;
            guard_mixing(b, mixing);
            for (uint32_t i = 0; i < AUDIO_FRAMES * 2; i++) {
                int v = wave.data_pcm16[i] < 0 ? -wave.data_pcm16[i] : wave.data_pcm16[i];

                sa_3ds_audio_peak = v > (int)sa_3ds_audio_peak ? (uint32_t)v
                                                               : sa_3ds_audio_peak;
            }
            DSP_FlushDataCache(wave.data_pcm16, AUDIO_FRAMES * 4);
            ndspChnWaveBufAdd(0, &wave);
        }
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
        linearFree(b.wave_data);
        b.sound.destroy();
        b.sound_made = false;
    }
}

void close_sound(Backend &b)
{
    if (!b.sound_made) {
        return;
    }
    b.audio_quit = true;
    LightEvent_Signal(&b.audio_due);
    threadJoin(b.audio, U64_MAX);
    threadFree(b.audio);
    ndspChnWaveBufClear(0);
    ndspSetCallback(nullptr, nullptr);
    ndspExit();
    linearFree(b.wave_data);
    b.sound.destroy();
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
        if (head.width < 8 || head.height < 8 || head.width > 1024 || head.height > 1024 ||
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
    if (desc->kind == SA_KIND_TEXTURE &&
        !(gpu != nullptr ? copy_texture(b, head, gpu + sizeof head, made.texture)
                         : make_texture(b, image, made.texture))) {
        fprintf(stderr, "engine: no room for a %lux%lu texture\n",
                (unsigned long)(gpu ? head.width : image.width),
                (unsigned long)(gpu ? head.height : image.height));
        engine->resources.give(handle);
        engine->event_reserved--;
        return SA_ERR_FULL;
    }
    b.resources[engine->resources.find(handle)] = made;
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
        bool ok = true;

        for (uint32_t k = 0; k < m->material_count && k < MOST_MATERIALS; k++) {
            ok = ok && texture_of(*engine, m->materials[k].texture, textures[k]);
        }
        if (!ok || !b.scene.room(mesh.triangles)) {
            b.refused++;
            continue;
        }
        uint32_t view = take_view(b, d.view);

        uint64_t drawn = sa3ds_profile_tick();

        b.scene.draw(d, mesh, m->materials, textures, *shade, lights, view);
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
    b.scene.finish();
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
        float busy = all - (float)(wait - last_wait);
        float draw = (float)(give - last_give);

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
    close_sound(b);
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
