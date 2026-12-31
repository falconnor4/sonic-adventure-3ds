/* what a draw is, as sa_capture.h's records. each record takes Ninja's state
 * and the draw's own arguments as the call begins. so the game's own store
 * into Ninja's state between two draws counts as a call to its setter. a mesh
 * is its model's bytes at the call. a model changed later, or one whose uvs
 * lie on a stack, keeps the mesh of this call.
 *
 * the math here only says where a draw lies and what it looks like. no play
 * reads it. it runs under the rounding the game's own C runs under */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "collision/world.h"
#include "live.h"
#include "native.h"
#include "ninja/njkamui.h"
#include "play_math.h"
#include "sa1.h"
#ifdef SA_3DS
#include "load_stats.h"
#include "task_profile.h"

/* the capture's time on the game's thread, by kind, which the 3DS's log
 * reports (engine/3ds/main.c): models, the hashes among them, and sprites
 * and triangles */
uint64_t sa3ds_ticks_capture[4];
/* within the models': the state and the matrix, the part, the model's draw,
 * and shape_of */
uint64_t sa3ds_ticks_model_parts[12];
extern int sa3ds_profile;
#define CAPTURE_TICK() (sa3ds_profile ? sa3ds_profile_tick() : 0ULL)
#endif

/* what the records read of the game's task, in the host's layout */
struct task {
    struct task *next, *prev, *parent, *child;
    void *step, *draw, *destructor, *placement;
    void *work, *motion, *force, *extra;
};

extern int frame_step;
extern Bool draw_off;
extern int16_t stage_current;
extern uint32_t play_time;
extern struct nj_parameterkm _nj_parameterkm_;
extern NJS_MATRIX _nj_view_matrix_;
extern float _nj_far_clip_;

/* a material's flip flags, which ninja.h leaves unnamed */
#define FLIP_U 0x00040000U
#define FLIP_V 0x00020000U

/* the PVR registers a picture's fog reads, which Ninja's setters write */
#define FOG_COLOR 0xa05f80b0UL
#define FOG_DENSITY 0xa05f80b8UL
#define FOG_TABLE 0xa05f8200UL
#define REGISTER(address) (*(volatile uint32_t *)(NATIVE_DOMAIN + (address)))

/* the records of a picture and of what its draws first name, in order.
 * records_refused counts the records left out as larger than a record may be.
 * a mesh or list left out takes no name. each draw or scene part that needs it
 * counts it again */
static uint8_t *records;
static size_t records_used, records_room, records_most;
static uint32_t records_refused;
static FILE *capture;
static int recording;
/* A current-picture-only sink can omit draws it would discard anyway. */
static int visible_only;

void native_capture_visible_only(int on)
{
    visible_only = on != 0;
}

/* the bytes that follow an sa_cap_mesh in its record: a model as
 * SA_MESH_NINJA_INLINE lays it out. MESH_SETS is the most meshsets they hold,
 * past the model's 40 bytes at 24 each */
#define MESH_ROOM (SA_CAP_RECORD_MOST - sizeof(sa_cap_mesh))
#define MESH_SETS ((MESH_ROOM - 40) / 24)
static uint8_t mesh_bytes[MESH_ROOM];

/* the open picture's draws, and those it lost. picture_unowned numbers its
 * draws no task owns */
static uint32_t picture_draws, picture_lost, picture_unowned;
/* the open picture's number among those begun, and how many drawers' things
 * its draws have named, for nth_of */
static uint32_t picture_names, names_held;
static uint32_t names_most; /* the most one picture named */
static int picture_open;
/* where the open picture's record lies, and the views its draws were made
 * under, in the order met. a view's id is its place from 1. views_placed
 * counts the draws each places */
static size_t picture_at;
static sa_view views[SA_VIEWS];
static uint32_t views_placed[SA_VIEWS];
static uint32_t view_count;
static int draw_level;
static int palettes_id = -1;
static uint32_t
    palettes_words[SA_CAP_PALETTES_COUNT * SA_CAP_PALETTE_ENTRIES * 2 +
                   SA_CAP_UNLIT_OFFSETS];

static struct task *sa1_step_task;
void (*native_picture_sink)(const uint8_t *records, size_t bytes);
void (*native_picture_swap)(uint8_t **records, size_t *room, size_t bytes);

/* the game's statics the adapter reads, by the names the program keeps for
 * them (native.h). sa1_statics_find sets every one or none, so a static found
 * is never null. it returns NULL, or the first name it can't find */
enum {
    LIGHT_CONTROL,
    CAMERA_CONTROL,
    CAMERA_STEPS,
    EASY_CALC,
    EASY_TINT,
    SIMPLE_DIRECTION,
    SIMPLE_SCALE,
    SIMPLE_AMBIENT,
    ACT_LIGHTS,
    STATICS
};
static const char *const static_names[STATICS] = {
    [LIGHT_CONTROL] = "_nj_light_control_",
    [CAMERA_CONTROL] = "camera_control_record",
    [CAMERA_STEPS] = "camera_steps",
    [EASY_CALC] = "calc",
    [EASY_TINT] = "light_tint",
    [SIMPLE_DIRECTION] = "base_light_direction",
    [SIMPLE_SCALE] = "base_light_scale",
    [SIMPLE_AMBIENT] = "iamb",
    [ACT_LIGHTS] = "sources_file",
};
static char *statics[STATICS];

const char *sa1_statics_find(void)
{
    char *found[STATICS];

    for (int i = 0; i < STATICS; i++) {
        if (!(found[i] = native_symbol(static_names[i]))) {
            return static_names[i];
        }
    }
    memcpy(statics, found, sizeof statics);
    return NULL;
}

/* a record's bytes, and tail_bytes of tail after them, under a head that says
 * the size of both. a record past SA_CAP_RECORD_MOST is left out and counted.
 * its head would say less, and a reader would lose its place in every record
 * after it. each writer holds its record to that before it names anything */
static void emit(uint16_t kind, void *record, uint32_t bytes, const void *tail,
                 uint32_t tail_bytes)
{
    sa_record_head head = {kind, (uint16_t)(bytes + tail_bytes)};
    size_t need = records_used + bytes + tail_bytes;

    if ((uint64_t)bytes + tail_bytes > SA_CAP_RECORD_MOST) {
        records_refused++;
        return;
    }
    if (need > records_room) {
        size_t next = need > records_room * 2 ? need + (64U << 10) : records_room * 2;
        uint8_t *more;

        if (next < need) {
            next = need;
        }
        more = realloc(records, next);
        if (more == NULL && next > need) {
            next = need;
            more = realloc(records, next);
        }
        if (more == NULL) {
            records_refused++;
            return;
        }
        records = more;
        records_room = next;
    }
    records_most = need > records_most ? need : records_most;
    memcpy(record, &head, sizeof head);
    memcpy(records + records_used, record, bytes);
    if (tail_bytes) {
        memcpy(records + records_used + bytes, tail, tail_bytes);
    }
    records_used = need;
}

void native_capture_open(const char *path)
{
    sa_cap_head head = {.magic = SA_CAPTURE_MAGIC,
                        .version = SA_CAPTURE_VERSION,
                        .game = SA_GAME_SA1};

    if (!(capture = fopen(path, "wb"))) {
        fprintf(stderr, "sa1: can't write %s\n", path);
        exit(2);
    }
    emit(SA_CAP_HEAD, &head, sizeof head, NULL, 0);
}

/* a table of names, each by a 64-bit key. a name forgotten leaves its slot
 * GONE, which a search passes over. kind is what an SA_CAP_FREE of its names
 * gives: SA_KIND_MESH, _TEXTURE or _MATERIAL, SA_CAP_MATERIAL or SA_REC_SHADE.
 * taken counts the slots named or GONE, which table_name keeps under
 * TABLE_SLOTS / 2. live counts the names held now, and most the most held at
 * once. named is the key last named, as the table holds it */
#ifdef SA_3DS
/* the 3DS's: the stages' busiest table held 1388 names at once (Ice Cap's
 * meshes, Azahar) of the 4096 a tidy keeps it under, and five tables of
 * 65536 slots took 5.9 MB of an Old 3DS's 64 */
#define TABLE_SLOTS (1U << 14)
#else
#define TABLE_SLOTS (1U << 16)
#endif
#define TABLE_GONE UINT64_MAX
struct table {
    uint64_t keys[TABLE_SLOTS];
    /* One bit per live slot keeps aging from reading the empty slots. The
     * bits are visited in slot order, preserving the capture's free order. */
    uint32_t occupied[TABLE_SLOTS / 32];
    uint32_t ids[TABLE_SLOTS];
    uint32_t used[TABLE_SLOTS]; /* the picture that last named it */
    /* how many parts of the act's scene read it now: it stays while one does.
     * each part holds at most one name of a table. SCENE_PARTS keeps the held
     * names under a quarter of the slots */
    uint16_t holds[TABLE_SLOTS];
#ifdef SA_3DS
    /* 1 where a picture after its first named it again: table_age_once
     * forgets sooner the names only one picture took */
    uint8_t again[TABLE_SLOTS];
#endif
    uint64_t named;
    uint32_t next, taken, kind, live, most;
};

static uint32_t picture_number;
#ifdef SA_3DS
/* the names table_age_once forgot, and its calls */
static uint32_t once_forgotten, once_ages;
#endif

static uint32_t table_home(uint64_t key)
{
    return (uint32_t)(key ^ key >> 32) % TABLE_SLOTS;
}

/* a reader lets go of what the slot named */
static void table_forget(struct table *table, uint32_t slot)
{
    if (recording) {
        sa_cap_life life = {.kind = table->kind, .id = table->ids[slot]};

        emit(SA_CAP_FREE, &life, sizeof life, NULL, 0);
    }
    table->keys[slot] = TABLE_GONE;
    table->occupied[slot / 32] &= ~(1U << (slot % 32));
    table->live--;
}

/* empty the GONE slots, and put each name back from its home. where the live
 * names fill a quarter of the slots, all go but those the act's scene reads */
static void table_tidy(struct table *table)
{
    static uint64_t keys[TABLE_SLOTS];
    static uint32_t ids[TABLE_SLOTS], used[TABLE_SLOTS];
    static uint16_t holds[TABLE_SLOTS];
#ifdef SA_3DS
    static uint8_t again[TABLE_SLOTS];
#endif
    int full = table->live >= TABLE_SLOTS / 4;
    uint32_t live = 0;

    for (uint32_t i = 0; i < TABLE_SLOTS; i++) {
        if (table->keys[i] == 0 || table->keys[i] == TABLE_GONE) {
            continue;
        }
        if (full && table->holds[i] == 0) {
            table_forget(table, i);
            continue;
        }
        keys[live] = table->keys[i];
        ids[live] = table->ids[i];
        holds[live] = table->holds[i];
#ifdef SA_3DS
        again[live] = table->again[i];
#endif
        used[live++] = table->used[i];
    }
    memset(table->keys, 0, sizeof table->keys);
    memset(table->occupied, 0, sizeof table->occupied);
    memset(table->holds, 0, sizeof table->holds);
    for (uint32_t i = 0; i < live; i++) {
        uint32_t slot = table_home(keys[i]);

        while (table->keys[slot] != 0) {
            slot = (slot + 1) % TABLE_SLOTS;
        }
        table->keys[slot] = keys[i];
        table->occupied[slot / 32] |= 1U << (slot % 32);
        table->ids[slot] = ids[i];
        table->holds[slot] = holds[i];
#ifdef SA_3DS
        table->again[slot] = again[i];
#endif
        table->used[slot] = used[i];
    }
    table->taken = live;
}

/* the slot that holds key, or the empty one that ends its search */
static uint32_t table_find(const struct table *table, uint64_t key)
{
    uint32_t slot = table_home(key);

    while (table->keys[slot] != 0 && table->keys[slot] != key) {
        slot = (slot + 1) % TABLE_SLOTS;
    }
    return slot;
}

/* put key's id in *id: a new one where the table lacks key. it returns 1 for a
 * new id, and 0 otherwise. ids go on rising, so a reader never meets an id
 * twice with two meanings */
static int table_name(struct table *table, uint64_t key, uint32_t *id)
{
    uint32_t slot;

    /* 0 and GONE mark slots, so a key takes neither */
    key = key == 0 || key == TABLE_GONE ? 1 : key;
    slot = table_home(key);
    /* Fast path: existing handle still at its home slot (no probe loop). */
    if (table->keys[slot] == key) {
        table->named = key;
        *id = table->ids[slot];
#ifdef SA_3DS
        if (table->used[slot] != picture_number) {
            table->used[slot] = picture_number;
            table->again[slot] = 1;
        }
#else
        table->used[slot] = picture_number;
#endif
        return 0;
    }
    slot = table_find(table, key);
    table->named = key;

    if (table->keys[slot] == key) {
        *id = table->ids[slot];
#ifdef SA_3DS
        table->again[slot] |= table->used[slot] != picture_number;
#endif
        table->used[slot] = picture_number;
        return 0;
    }
    if (table->taken + 1 >= TABLE_SLOTS / 2) {
        table_tidy(table);
        slot = table_find(table, key);
    }
    table->keys[slot] = key;
    table->occupied[slot / 32] |= 1U << (slot % 32);
    table->ids[slot] = *id = table->next++;
    table->used[slot] = picture_number;
#ifdef SA_3DS
    table->again[slot] = 0;
#endif
    table->taken++;
    if (++table->live > table->most) {
        table->most = table->live;
    }
    return 1;
}

/* forget what no picture has named for keep pictures, but what a part of
 * the act's scene reads */
static void table_age(struct table *table, uint32_t keep)
{
    for (uint32_t word = 0; word < TABLE_SLOTS / 32; word++) {
        uint32_t bits = table->occupied[word];

        while (bits) {
            uint32_t i = word * 32 + (uint32_t)__builtin_ctz(bits);

            bits &= bits - 1;
            if (table->holds[i] == 0 &&
                picture_number - table->used[i] > keep) {
                table_forget(table, i);
            }
        }
    }
}

#ifdef SA_3DS
/* forget what only one picture named, keep pictures after it, but what a
 * part of the act's scene reads. an event's shaped models (their points
 * moved each picture) give a new mesh each picture: kept for table_age's
 * MESH_KEEP, the Egg Carrier's event (the attract's first demo) held some
 * 5 MB of them, which ran an Old 3DS's heap out. a name forgotten here that
 * a later picture wants is named and given again, as any new one is, so the
 * pictures are the same, though one that comes back (an animation that
 * loops) costs its making again */
static void table_age_once(struct table *table, uint32_t keep)
{
    once_ages++;
    for (uint32_t word = 0; word < TABLE_SLOTS / 32; word++) {
        uint32_t bits = table->occupied[word];

        while (bits) {
            uint32_t i = word * 32 + (uint32_t)__builtin_ctz(bits);

            bits &= bits - 1;
            if (table->holds[i] == 0 && !table->again[i] &&
                picture_number - table->used[i] > keep) {
                once_forgotten++;
                table_forget(table, i);
            }
        }
    }
}
#endif

/* a part of the act's scene reads key's name from now, so no age or tidy
 * forgets it. it returns key, or 0 where the table holds no such name */
static uint64_t table_hold(struct table *table, uint64_t key)
{
    uint32_t slot = table_find(table, key);

    if (key == 0 || table->keys[slot] != key) {
        return 0;
    }
    table->holds[slot]++;
    return key;
}

/* a part of the act's scene reads key's name no longer. key is
 * table_hold's */
static void table_release(struct table *table, uint64_t key)
{
    if (key != 0) {
        table->holds[table_find(table, key)]--;
    }
}

/* hash moves off small numbers first, since seeds, ids and counts are small.
 * On 32-bit ARM11, two independent 32-bit multiply lanes run ~3x faster than
 * 64x64 multiplies while producing a full 64-bit collision-resistant key. */
static inline uint64_t mix(uint64_t hash, const void *data, size_t bytes)
{
    const uint8_t *at = data;
#ifdef SA_3DS
    uint32_t h0 = (uint32_t)hash ^ 0x9ae16a3bU;
    uint32_t h1 = (uint32_t)(hash >> 32) ^ 0x2f90404fU;

    while (bytes >= 8) {
        uint32_t w0, w1;

        memcpy(&w0, at, 4);
        memcpy(&w1, at + 4, 4);
        h0 = (h0 ^ w0) * 0x9e3779b1U;
        h1 = (h1 ^ w1) * 0x85ebca77U;
        h0 ^= h0 >> 15;
        h1 ^= h1 >> 15;
        at += 8;
        bytes -= 8;
    }
    if (bytes >= 4) {
        uint32_t w0;

        memcpy(&w0, at, 4);
        h0 = (h0 ^ w0) * 0x9e3779b1U;
        at += 4;
        bytes -= 4;
    }
    while (bytes-- > 0) {
        h1 = (h1 ^ *at++) * 0x85ebca77U;
    }
    h0 = (h0 ^ (h1 >> 13)) * 0xc2b2ae3dU;
    h1 = (h1 ^ (h0 >> 13)) * 0x27d4eb2fU;
    h0 ^= h0 >> 16;
    h1 ^= h1 >> 16;
    return (uint64_t)h1 << 32 | h0;
#else
    hash ^= 0x9ae16a3b2f90404fULL;

    while (bytes >= 8) {
        uint64_t word;

        memcpy(&word, at, 8);
        hash = (hash ^ word) * 0x9e3779b97f4a7c15ULL;
        hash ^= hash >> 29;
        at += 8;
        bytes -= 8;
    }
    /* a word's step, where the ARM11 multiplies 64 bits in several
     * instructions: a model's points leave four bytes where their count is
     * odd */
    if (bytes >= 4) {
        uint32_t word;

        memcpy(&word, at, 4);
        hash = (hash ^ word) * 0x9e3779b97f4a7c15ULL;
        at += 4;
        bytes -= 4;
    }
    while (bytes-- > 0) {
        hash = (hash ^ *at++) * 0x9e3779b97f4a7c15ULL;
    }
    return hash ^ hash >> 29;
#endif
}

/* the bytes one meshset's polygons take: index words, and uv corners */
struct set_size {
    uint32_t halves, corners;
};

static void set_size(const NJS_MESHSET *set, struct set_size *size)
{
    uint32_t kind = set->type_matId >> MESHSET_TYPE_SHIFT;
    uint32_t polygons = set->nbMesh;

    size->halves = size->corners = 0;
    if (kind <= 1) {
        size->corners = size->halves = polygons * (kind == 0 ? 3 : 4);
        return;
    }
    const uint16_t *at = (const uint16_t *)set->meshes;

    for (uint32_t i = 0; i < polygons; i++) {
        uint32_t count = *at & STRIP_COUNT;

        size->halves += 1 + count;
        size->corners += count;
        at += 1 + count;
    }
}

static uint64_t model_hash(const NJS_MODEL *model, struct set_size *sizes)
{
    uint32_t points = (uint32_t)model->nbPoint;
    uint64_t hash = 0x51a1a1a1a1a1a1a1ULL;

    hash = mix(hash, &model->center, 16);
    hash = mix(hash, &model->nbMat, sizeof model->nbMat);
    hash = mix(hash, model->points, 12 * points);
    if (model->normals) {
        hash = mix(hash, model->normals, 12 * points);
    }
    for (uint32_t i = 0; i < model->nbMeshset; i++) {
        const NJS_MESHSET *set = &model->meshsets[i];

        set_size(set, &sizes[i]);
        hash = mix(hash, set, 4);
        hash = mix(hash, set->meshes, 2 * sizes[i].halves);
        if (set->vertuv) {
            hash = mix(hash, set->vertuv, 4 * sizes[i].corners);
        }
    }
    return hash;
}

static inline void put32(uint8_t *at, uint32_t word)
{
    memcpy(at, &word, 4);
}

/* the count of bytes model takes as an SA_MESH_NINJA_INLINE mesh. a non-null
 * out has room for them, and takes them laid out, each pointer counted from
 * SA_CAP_INLINE_BASE */
static uint64_t model_bytes(const NJS_MODEL *model,
                            const struct set_size *sizes, uint8_t *out)
{
    uint64_t points = (uint32_t)model->nbPoint;
    uint32_t sets = model->nbMeshset;
    uint64_t size = 40;
    uint64_t at_points = size;
    uint64_t at_normals = 0;
    uint64_t at_sets;

    size += 12 * points;
    if (model->normals) {
        at_normals = size;
        size += 12 * points;
    }
    at_sets = size;
    size += 24 * (uint64_t)sets;
    uint64_t at_data = size;
    for (uint32_t i = 0; i < sets; i++) {
        size += (2 * (uint64_t)sizes[i].halves + 3) & ~(uint64_t)3;
        if (model->meshsets[i].vertuv) {
            size += 4 * (uint64_t)sizes[i].corners;
        }
    }
    if (!out) {
        return size;
    }
    /* Zero only header, meshset headers, and 2-byte strip padding instead of
     * writing the entire payload twice. */
    memset(out, 0, 40);
    put32(out, SA_CAP_INLINE_BASE + (uint32_t)at_points);
    put32(out + 4, at_normals ? SA_CAP_INLINE_BASE + (uint32_t)at_normals : 0);
    put32(out + 8, (uint32_t)points);
    put32(out + 12, SA_CAP_INLINE_BASE + (uint32_t)at_sets);
    memcpy(out + 20, &model->nbMeshset, 2);
    memcpy(out + 22, &model->nbMat, 2);
    memcpy(out + 24, &model->center, 16);
    memcpy(out + at_points, model->points, 12 * points);
    if (model->normals) {
        memcpy(out + at_normals, model->normals, 12 * points);
    }
    memset(out + at_sets, 0, 24 * (size_t)sets);
    uint32_t data = (uint32_t)at_data;
    for (uint32_t i = 0; i < sets; i++) {
        const NJS_MESHSET *set = &model->meshsets[i];
        uint8_t *record = out + at_sets + 24 * i;
        uint32_t raw_bytes = 2 * sizes[i].halves;
        uint32_t pad_bytes = (raw_bytes + 3U) & ~3U;

        memcpy(record, set, 4);
        put32(record + 4, SA_CAP_INLINE_BASE + data);
        memcpy(out + data, set->meshes, raw_bytes);
        if (pad_bytes > raw_bytes) {
            memset(out + data + raw_bytes, 0, pad_bytes - raw_bytes);
        }
        data += pad_bytes;
        if (set->vertuv) {
            put32(record + 20, SA_CAP_INLINE_BASE + data);
            memcpy(out + data, set->vertuv, 4 * sizes[i].corners);
            data += 4 * sizes[i].corners;
        }
    }
    return size;
}

/* a reader lets go of a mesh that no picture has named for MESH_KEEP pictures.
 * lists of materials, materials and shades age the same way. a draw names its
 * materials before their list, so a list named lately keeps them */
#define MESH_KEEP 30
#define AGE_EVERY 16
#ifdef SA_3DS
/* a mesh only one picture named goes after sa3ds_mesh_once_keep pictures,
 * looked for every MESH_ONCE_EVERY (table_age_once). settings.txt's
 * "meshonce N" sets it, and 0 keeps such a mesh as long as any */
int sa3ds_mesh_once_keep = 12;
#define MESH_ONCE_EVERY 4
#endif
static struct table meshes = {.kind = SA_KIND_MESH};
static struct table lists = {.kind = SA_KIND_MATERIAL};
static struct table materials = {.kind = SA_CAP_MATERIAL};
static struct table shades = {.kind = SA_REC_SHADE};

/* Only the model pointer, hash and record id are memoized. Geometry stays
 * in the sink's existing immutable snapshot, borrowed for this call alone. */
/* each start and return of a task's callback (native_task_step and _draw):
 * any game code may run between two that differ. the act's land task draws
 * its entries with nothing but its matrices and draws between them
 * (src/collision/world.c's world_land_run and world_land_draw), and no draw
 * writes a model or a color */
static uint32_t task_runs;
static uint32_t step_gen;
static const struct task *scene_task; /* the land's task */

#define MESH_MEMOS 1024
#ifdef SA_3DS
#define MESH_TRUST 4
#define MESH_RECHECK 64
#endif
static struct {
    uint64_t hash;
    const NJS_MODEL *model;
    uint32_t id;
    uint32_t shape;
    uint32_t slot; /* last home/probe slot in meshes table */
    /* the run of the land's task that found the model's bytes the hash's,
     * or 0: within it a draw of the model takes the hash as it stands */
    uint32_t run;
#ifdef SA_3DS
    uint32_t nb_point;
    uint32_t last_pic;
    uint16_t nb_meshset, nb_mat, mat_count;
    uint8_t has_normals;
    /* the pictures in a row its bytes matched the snapshot in, and whether
     * they ever didn't (mesh_of's trust) */
    uint8_t stable, moved;
    uint32_t counted; /* the picture whose compare stable last counted */
    float center[4];
#endif
} mesh_memos[MESH_MEMOS];
static native_mesh_snapshot mesh_snapshot;
static uint32_t snapshot_checks, snapshot_matches;

void native_capture_mesh_snapshots(native_mesh_snapshot take)
{
    mesh_snapshot = take;
    memset(mesh_memos, 0, sizeof mesh_memos);
    snapshot_checks = snapshot_matches = 0;
}

/* the capture's own snapshots, where the client's lie on another thread:
 * each memo keeps the bytes the model it holds last gave, as the client
 * keeps the bytes of the mesh its hash names, all of them within
 * OWN_SNAPSHOT_ROOM bytes. a memo the room can't take goes without one,
 * and hashes its model each draw */
#ifdef SA_3DS
#define OWN_SNAPSHOT_ROOM (768U * 1024U)
#else
#define OWN_SNAPSHOT_ROOM (1536U * 1024U)
#endif
static int own_snapshots;
static uint8_t *own_bytes[MESH_MEMOS];
static uint32_t own_size[MESH_MEMOS], own_room[MESH_MEMOS], own_total;

static void own_snapshots_clear(void)
{
    for (uint32_t i = 0; i < MESH_MEMOS; i++) {
        free(own_bytes[i]);
        own_bytes[i] = NULL;
        own_size[i] = 0;
        own_room[i] = 0;
    }
    own_total = 0;
    memset(mesh_memos, 0, sizeof mesh_memos);
}

static const uint8_t *own_snapshot_unused(uint32_t mesh, uint32_t *bytes)
{
    (void)mesh;
    *bytes = 0;
    return NULL;
}

void native_capture_own_mesh_snapshots(void)
{
    native_capture_mesh_snapshots(own_snapshot_unused);
    own_snapshots = 1;
}

static uint32_t mesh_memo_slot(const NJS_MODEL *model)
{
    uint32_t set = (((uint32_t)((uintptr_t)model / 4) * 2654435761U) >> 23) << 1;

    if (mesh_memos[set].model == model) {
        return set;
    }
    if (mesh_memos[set + 1].model == model) {
        return set + 1;
    }
    if (mesh_memos[set].model == NULL) {
        return set;
    }
    if (mesh_memos[set + 1].model == NULL) {
        return set + 1;
    }
#ifdef SA_3DS
    if (mesh_memos[set].last_pic != mesh_memos[set + 1].last_pic) {
        return mesh_memos[set].last_pic < mesh_memos[set + 1].last_pic ? set : set + 1;
    }
    return mesh_memos[set].stable <= mesh_memos[set + 1].stable ? set : set + 1;
#else
    return set;
#endif
}

static int words_same(const void *a, const void *b, size_t words);

/* Read no byte outside the retained record. Source polygons may only be
 * halfword-aligned; use the block comparison only for aligned spans. */
static int mesh_span_same(const uint8_t *record, uint32_t bytes, uint32_t ref,
                           const void *source, uint32_t count)
{
    uint32_t at = ref - SA_CAP_INLINE_BASE;

    if (ref < SA_CAP_INLINE_BASE || at > bytes || count > bytes - at) {
        return 0;
    }
    const uint8_t *saved = record + at;

    if ((((uintptr_t)source | (uintptr_t)saved) & 3) == 0 && count % 4 == 0) {
        return words_same(source, saved, count / 4);
    }
    return memcmp(source, saved, count) == 0;
}

static uint32_t mesh_word(const uint8_t *at)
{
    uint32_t word;

    memcpy(&word, at, sizeof word);
    return word;
}

/* Equality covers every input of model_hash, including mutable strip counts,
 * UVs and normals. A missing or changed snapshot takes the ordinary hash path. */
static int model_snapshot_same(const NJS_MODEL *model, struct set_size *sizes,
                                const uint8_t *record, uint32_t bytes, int spans)
{
    uint32_t points = (uint32_t)model->nbPoint;

    if (!record || bytes < 40 || bytes > MESH_ROOM ||
        points != mesh_word(record + 8) || points > bytes / 12 ||
        memcmp(&model->nbMeshset, record + 20, 2) != 0 ||
        memcmp(&model->nbMat, record + 22, 2) != 0 ||
        memcmp(&model->center, record + 24, 16) != 0 ||
        (spans && !mesh_span_same(record, bytes, mesh_word(record), model->points, 12 * points))) {
        return 0;
    }
    uint32_t normals = mesh_word(record + 4);

    if ((model->normals != NULL) != (normals != 0) ||
        (spans && normals && !mesh_span_same(record, bytes, normals, model->normals, 12 * points))) {
        return 0;
    }
    uint32_t sets = mesh_word(record + 12) - SA_CAP_INLINE_BASE;

    if (sets > bytes || model->nbMeshset > (bytes - sets) / 24) {
        return 0;
    }
    uint64_t total = 40 + 12 * (uint64_t)points * (1 + (normals != 0)) +
                     24 * (uint64_t)model->nbMeshset;
    if (total > bytes) {
        return 0;
    }
    for (uint32_t i = 0; i < model->nbMeshset; i++) {
        const NJS_MESHSET *set = &model->meshsets[i];
        const uint8_t *saved = record + sets + 24 * i;

        if (memcmp(set, saved, 4) != 0) {
            return 0;
        }
        uint32_t uv = mesh_word(saved + 20);

        if ((set->vertuv != NULL) != (uv != 0)) {
            return 0;
        }
        if (!spans) {
            continue;
        }
        set_size(set, &sizes[i]);
        if (sizes[i].halves > bytes / 2 ||
            !mesh_span_same(record, bytes, mesh_word(saved + 4),
                            set->meshes, 2 * sizes[i].halves)) {
            return 0;
        }
        if (uv && (sizes[i].corners > bytes / 4 ||
                   !mesh_span_same(record, bytes, uv, set->vertuv,
                                   4 * sizes[i].corners))) {
            return 0;
        }
        total += (2 * (uint64_t)sizes[i].halves + 3) & ~(uint64_t)3;
        if (uv) {
            total += 4 * (uint64_t)sizes[i].corners;
        }
        if (total > bytes) {
            return 0;
        }
    }
    return !spans || total == bytes;
}

/* model's mesh, or SA_CAP_NONE for a model too large for one record. such a
 * model is counted, and takes no name. a name with no record would leave its
 * later draws naming a mesh no reader has */
static uint32_t mesh_of(const NJS_MODEL *model)
{
    static struct set_size sizes[MESH_SETS];
    uint64_t hash;
    uint32_t id;

    if (model->nbMeshset > MESH_SETS) {
        records_refused++;
        return SA_CAP_NONE;
    }
#ifdef SA_3DS
    uint64_t hashing = CAPTURE_TICK();
#endif
    uint32_t memo = 0;
    uint32_t snapshot_bytes = 0;
    const uint8_t *snapshot = NULL;

    int land = scene_task != NULL && sa1_step_task == scene_task && task_runs != 0;

    if (mesh_snapshot && land) {
        memo = mesh_memo_slot(model);
        if (mesh_memos[memo].model == model && mesh_memos[memo].run == task_runs) {
            /* the land's run named it already, so the name stands */
            if (!table_name(&meshes, mesh_memos[memo].hash, &id)) {
#ifdef SA_3DS
                sa3ds_ticks_capture[1] += CAPTURE_TICK() - hashing;
#endif
                return id;
            }
            /* a name the run lost goes as any new one does */
            (void)model_hash(model, sizes);
            uint64_t out_bytes = model_bytes(model, sizes, NULL);

            if (out_bytes > MESH_ROOM) {
                uint32_t lost_slot = table_find(&meshes, meshes.named);

                if (lost_slot < TABLE_SLOTS) {
                    table_forget(&meshes, lost_slot);
                }
                records_refused++;
                return SA_CAP_NONE;
            }
            sa_cap_mesh again = {.mesh = id, .format = SA_MESH_NINJA_INLINE};

            emit(SA_CAP_MESH, &again, sizeof again, mesh_bytes,
                 (uint32_t)model_bytes(model, sizes, mesh_bytes));
            mesh_memos[memo].id = id;
            mesh_memos[memo].slot = table_find(&meshes, meshes.named);
            return id;
        }
    }
    if (mesh_snapshot) {
        memo = mesh_memo_slot(model);
        if (mesh_memos[memo].model == model) {
            if (!own_snapshots) {
                snapshot = mesh_snapshot(mesh_memos[memo].id, &snapshot_bytes);
            } else if (own_size[memo] != 0) {
                snapshot = own_bytes[memo];
                snapshot_bytes = own_size[memo];
            }
        }
    }
    if (snapshot) {
        snapshot_checks++;
    }
#ifdef SA_3DS
    /* a model whose bytes matched the snapshot MESH_TRUST pictures in a row,
     * and never failed to, has its spans compared in one picture of
     * MESH_RECHECK, each memo's in its own; its counts, sizes and center
     * every draw. a model the game moves keeps every compare */
    int spans = !snapshot || mesh_memos[memo].moved ||
                mesh_memos[memo].stable < MESH_TRUST ||
                ((picture_number + memo) & (MESH_RECHECK - 1)) == 0;
#else
    int spans = 1;
#endif
    int snap_hit = 0;
    uint64_t nbytes = 0;

#ifdef SA_3DS
    /* Fast trusted path (63 of 64 pictures for proven immutable models): ONLY
     * take this when the mesh is still live at its cached slot in meshes. If
     * it aged out (MESH_KEEP) or moved in table_tidy, fall through to full
     * spans=1 verification so sizes[] is always computed before model_bytes. */
    if (!spans && snapshot &&
        (uint32_t)model->nbPoint == mesh_memos[memo].nb_point &&
        model->nbMeshset == mesh_memos[memo].nb_meshset &&
        model->nbMat == mesh_memos[memo].nb_mat &&
        (model->normals != NULL) == (mesh_memos[memo].has_normals != 0) &&
        memcmp(&model->center, mesh_memos[memo].center, 16) == 0) {
        uint64_t cached_hash = mesh_memos[memo].hash;
        uint32_t s = mesh_memos[memo].slot;

        if (s < TABLE_SLOTS && meshes.keys[s] == cached_hash) {
            snapshot_matches++;
            meshes.named = cached_hash;
            id = meshes.ids[s];
            if (meshes.used[s] != picture_number) {
                meshes.used[s] = picture_number;
                meshes.again[s] = 1;
            }
            mesh_memos[memo].run = land ? task_runs : 0;
            mesh_memos[memo].last_pic = picture_number;
            sa3ds_ticks_capture[1] += CAPTURE_TICK() - hashing;
            return id;
        }
        spans = 1;
    }
#endif
    if (snapshot && model_snapshot_same(model, sizes, snapshot, snapshot_bytes, spans)) {
        hash = mesh_memos[memo].hash;
        snapshot_matches++;
        snap_hit = 1;
        nbytes = snapshot_bytes;
#ifdef SA_3DS
        if (spans && mesh_memos[memo].stable < 255 &&
            mesh_memos[memo].counted != picture_number) {
            mesh_memos[memo].stable++;
            mesh_memos[memo].counted = picture_number;
        }
#endif
    } else {
#ifdef SA_3DS
        if (snapshot) {
            mesh_memos[memo].moved = 1;
            mesh_memos[memo].stable = 0;
        }
#endif
        hash = model_hash(model, sizes);
        nbytes = model_bytes(model, sizes, NULL);
        if (own_snapshots) {
            /* the memo's bytes become this model's, where the room holds */
            uint64_t n = nbytes;

            own_size[memo] = 0;
            if (n <= MESH_ROOM && n > own_room[memo] &&
                own_total - own_room[memo] + n <= OWN_SNAPSHOT_ROOM) {
                uint8_t *more = realloc(own_bytes[memo], (size_t)n);

                if (more != NULL) {
                    own_total += (uint32_t)n - own_room[memo];
                    own_bytes[memo] = more;
                    own_room[memo] = (uint32_t)n;
                }
            }
            if (n <= own_room[memo]) {
                model_bytes(model, sizes, own_bytes[memo]);
                own_size[memo] = (uint32_t)n;
            }
        }
    }
#ifdef SA_3DS
    sa3ds_ticks_capture[1] += CAPTURE_TICK() - hashing;
#endif
    if (!snap_hit && nbytes > MESH_ROOM) {
        records_refused++;
        return SA_CAP_NONE;
    }
    if (table_name(&meshes, hash, &id)) {
        sa_cap_mesh mesh = {.mesh = id, .format = SA_MESH_NINJA_INLINE};

        if (own_snapshots && !snap_hit && own_size[memo] == nbytes && nbytes != 0) {
            emit(SA_CAP_MESH, &mesh, sizeof mesh, own_bytes[memo], (uint32_t)nbytes);
        } else {
            if (snap_hit && !spans) {
                for (uint32_t i = 0; i < model->nbMeshset; i++) {
                    set_size(&model->meshsets[i], &sizes[i]);
                }
            }
            uint64_t out_bytes = model_bytes(model, sizes, NULL);

            if (out_bytes > MESH_ROOM) {
                uint32_t lost_slot = table_find(&meshes, meshes.named);

                if (lost_slot < TABLE_SLOTS) {
                    table_forget(&meshes, lost_slot);
                }
                records_refused++;
                return SA_CAP_NONE;
            }
            emit(SA_CAP_MESH, &mesh, sizeof mesh, mesh_bytes,
                 (uint32_t)model_bytes(model, sizes, mesh_bytes));
        }
    }
    if (mesh_snapshot) {
#ifdef SA_3DS
        if (mesh_memos[memo].model != model) {
            mesh_memos[memo].stable = 0;
            mesh_memos[memo].moved = 0;
            mesh_memos[memo].shape = 0;
            mesh_memos[memo].mat_count = 0;
        } else if (!snap_hit) {
            mesh_memos[memo].shape = 0;
            mesh_memos[memo].mat_count = 0;
        }
        mesh_memos[memo].nb_point = (uint32_t)model->nbPoint;
        mesh_memos[memo].last_pic = picture_number;
        mesh_memos[memo].nb_meshset = model->nbMeshset;
        mesh_memos[memo].nb_mat = model->nbMat;
        mesh_memos[memo].has_normals = model->normals != NULL ? 1 : 0;
        memcpy(mesh_memos[memo].center, &model->center, 16);
#else
        if (mesh_memos[memo].model != model || !snap_hit) {
            mesh_memos[memo].shape = 0;
        }
#endif
        mesh_memos[memo].model = model;
        mesh_memos[memo].hash = hash;
        mesh_memos[memo].id = id;
        mesh_memos[memo].slot = table_find(&meshes, meshes.named);
        mesh_memos[memo].run = land ? task_runs : 0;
    }
    return id;
}

/* a texture is keyed by its record in Ninja's texture memory and its global
 * index. a load makes the record, and a release ends it. a texture named by
 * its global index alone takes INDEX_ALONE for the record's word, since no
 * memory record lies at the top of the address space */
static struct table textures = {.kind = SA_KIND_TEXTURE};
#define INDEX_ALONE 0xffffffffU

static uint64_t texture_key(const NJS_TEXLIST *list, uint32_t index)
{
    const NJS_TEXMEMLIST *memory;

    if (!list || index >= list->nbTexture || !list->textures[index].texaddr) {
        return 0;
    }
    memory = native_widen(list->textures[index].texaddr);
    return (uint64_t)(uintptr_t)memory << 32 | memory->globalIndex;
}

/* the bytes of a PVR texture's data as a PVRT chunk holds them. the levels run
 * from the smallest up, after a VQ texture's codebook. the levels of a
 * twiddled texture with mipmaps follow a texel's 2 bytes of padding. a small
 * VQ's codebook holds as many codes as its size needs. it returns 0 for a
 * layout PVR files don't have */
static uint32_t texels_bytes(uint32_t layout, uint32_t w, uint32_t h)
{
    enum {
        TWIDDLED = 1,
        TWIDDLED_MIPS = 2,
        VQ = 3,
        VQ_MIPS = 4,
        RECTANGLE = 9,
        STRIDE = 11,
        BOTH = 13,
        SMALL_VQ = 16,
        SMALL_VQ_MIPS = 17,
        TWIDDLED_MIPS_ALT = 18
    };
    int mips = layout == TWIDDLED_MIPS || layout == TWIDDLED_MIPS_ALT ||
               layout == VQ_MIPS || layout == SMALL_VQ_MIPS;
    uint32_t smaller = 0;
    uint32_t codes = 256;

    switch (layout) {
    case TWIDDLED:
    case RECTANGLE:
    case STRIDE:
    case BOTH:
        return w * h * 2;
    case TWIDDLED_MIPS:
    case TWIDDLED_MIPS_ALT:
        for (uint32_t size = 1; size < w; size <<= 1) {
            smaller += size * size * 2;
        }
        return 2 + smaller + w * h * 2;
    case SMALL_VQ:
    case SMALL_VQ_MIPS:
        codes = w <= 16            ? 16
                : w == 32          ? (mips ? 64 : 32)
                : w == 64 && !mips ? 128
                                   : 256;
        /* fall through */
    case VQ:
    case VQ_MIPS:
        if (mips) {
            smaller = 1;
            for (uint32_t size = 2; size < w; size <<= 1) {
                smaller += (size / 2) * (size / 2);
            }
        }
        return codes * 8 + smaller + (w / 2) * (h / 2);
    }
    return 0;
}

/* send texture id's PVRT chunk: w by h texels from data, of the PVR's pixel
 * type and layout. it goes in parts that each fit a record. a record's size
 * is a multiple of 4. so the chunk ends in zeros where its texels' bytes are
 * no multiple of 4, and its length counts them. the texels' last bytes then
 * go with the zeros in a part of their own. a layout PVR files don't have
 * sends nothing, and a reader then looks in the disc's files */
static void texels_emit(uint32_t id, uint32_t type, uint32_t layout, uint16_t w,
                        uint16_t h, const uint8_t *data)
{
    enum { PART = 0x8000 };
    _Static_assert(sizeof(sa_cap_texels) + PART <= SA_CAP_RECORD_MOST &&
                       PART % 4 == 0,
                   "a part of a texture's texels outgrows a record, or "
                   "is no multiple of 4");
    uint32_t bytes = texels_bytes(layout, w, h);
    uint32_t whole = bytes & ~3U;
    uint32_t length = 8 + ((bytes + 3) & ~3U);
    uint8_t pvrt[16] = {'P', 'V', 'R', 'T'};
    uint8_t last[4] = {0};
    sa_cap_texels part = {.texture = id};

    if (bytes == 0) {
        return;
    }
    memcpy(pvrt + 4, &length, 4);
    pvrt[8] = (uint8_t)type;
    pvrt[9] = (uint8_t)layout;
    memcpy(pvrt + 12, &w, 2);
    memcpy(pvrt + 14, &h, 2);
    emit(SA_CAP_TEXELS, &part, sizeof part, pvrt, sizeof pvrt);
    for (uint32_t at = 0; at < whole; at += PART) {
        emit(SA_CAP_TEXELS, &part, sizeof part, data + at,
             whole - at < PART ? whole - at : PART);
    }
    if (bytes != whole) {
        memcpy(last, data + whole, bytes - whole);
        emit(SA_CAP_TEXELS, &part, sizeof part, last, sizeof last);
    }
}

/* the PVRT chunk of texture id, which the game made in memory as info says */
static void texture_texels(uint32_t id, const NJS_TEXINFO *info)
{
    uint32_t type = info->texsurface.Type >> 16;

    texels_emit(id, type, type >> 8 & 0xff, info->texsurface.nWidth,
                info->texsurface.nHeight, (const uint8_t *)info->texaddr);
}

/* name is the texture's, or null for the name its list holds. a texture the
 * game made in memory has none: its list holds its NJS_TEXINFO there.
 * native_texture_file finds its record's file by its texture memory, whichever
 * list names it */
static uint32_t texture_named(const NJS_TEXLIST *list, uint32_t index,
                              const char *name)
{
    uint64_t key = texture_key(list, index);
    uint32_t attr;
    uint32_t id;

    if (key == 0) {
        return SA_CAP_NONE;
    }
    attr = list->textures[index].attr;
    if (!name && !(attr & NJD_TEXATTR_TYPE_MEMORY)) {
        name = list->textures[index].filename;
    }
    if (table_name(&textures, key, &id)) {
        const NJS_TEXMEMLIST *memory =
            native_widen(list->textures[index].texaddr);

        sa_cap_texture texture = {
            .texture = id,
            .global_index = memory->globalIndex,
            .file = native_texture_file(list->textures[index].texaddr)};

        if (name) {
            strncpy(texture.name, name, sizeof texture.name - 1);
        }
        emit(SA_CAP_TEXTURE, &texture, sizeof texture, NULL, 0);
        if (attr & NJD_TEXATTR_TYPE_MEMORY) {
            texture_texels(id, list->textures[index].filename);
        }
    }
    return id;
}

static uint32_t texture_of(const NJS_TEXLIST *list, uint32_t index)
{
    return texture_named(list, index, NULL);
}

static uint32_t matlist_tex_gen;

/* the game loaded texlist. each texture is named here, so a reader makes it at
 * the load, not at its first draw */
void sa1_textures_loaded(const void *texlist, uint32_t count,
                         const char *const *names)
{
    const NJS_TEXLIST *list = texlist;

    matlist_tex_gen++;
    if (!recording) {
        return;
    }
    for (uint32_t i = 0; i < count && i < list->nbTexture; i++) {
        uint32_t id = texture_named(list, i, names ? names[i] : NULL);

        if (id != SA_CAP_NONE) {
            sa_cap_life life = {.kind = SA_KIND_TEXTURE, .id = id};

            emit(SA_CAP_LOAD, &life, sizeof life, NULL, 0);
        }
    }
}

/* the game released texlist. a later draw of the same record names it
 * again */
void sa1_textures_released(const void *texlist)
{
    const NJS_TEXLIST *list = texlist;

    matlist_tex_gen++;
    for (uint32_t i = 0; i < list->nbTexture; i++) {
        uint64_t key = texture_key(list, i);
        uint32_t slot = table_find(&textures, key);

        if (key != 0 && textures.keys[slot] == key) {
            table_forget(&textures, slot);
        }
    }
}

static uint32_t material_of(sa_cap_material material)
{
    uint32_t id;

    /* a material is what follows its id */
    if (table_name(&materials,
                   mix(1, &material.texture,
                       sizeof material - offsetof(sa_cap_material, texture)),
                   &id)) {
        material.material = id;
        emit(SA_CAP_MATERIAL, &material, sizeof material, NULL, 0);
    }
    return id;
}

/* a list of count materials is named by their keys, not by their ids. a list a
 * part of the act's scene reads may outlive its materials' names. the same
 * materials named anew are still that list */
static uint32_t materials_of(const uint32_t *ids, const uint64_t *keys,
                             uint32_t count)
{
    uint32_t id;

    if (table_name(&lists, mix(count + 1, keys, 8 * count), &id)) {
        sa_cap_materials list = {.materials = id, .count = (uint16_t)count};

        emit(SA_CAP_MATERIALS, &list, sizeof list, ids, 4 * count);
    }
    return id;
}

/* Ninja's light queue as njSetQueue makes it at a full draw. it holds each
 * created light that is on, in order, put in world space by its own matrix.
 * Ninja's list holds the SH-4's 32-bit pointers, as njCreateLight writes
 * them */
static void lights_now(sa_lights *out)
{
    const uint32_t *control = (const uint32_t *)statics[LIGHT_CONTROL];

    memset(out, 0, sizeof *out);
    for (uint32_t i = 0; i < control[NJD_LIGHT_MAX] && i < NJD_LIGHT_MAX; i++) {
        const NJS_LIGHT *l = native_widen(control[i]);
        const float *m;
        sa_light *s;

        if (!l || l->stat != 1) {
            continue;
        }
        m = l->mtrx;
        if (out->count == SA_LIGHTS) {
            picture_lost++;
            break;
        }
        s = &out->light[out->count++];
        /* njCreateLight, which asm2c.py turns into C, writes the type where
         * the SH-4 lays attr, just after ltcal. on the host, the pointer in
         * attr aligns attr 4 bytes later */
        memcpy(&s->type, (const char *)&l->ltcal + sizeof l->ltcal,
               sizeof s->type);
        for (int j = 0; j < 3; j++) {
            s->point[j] = l->pnt.x * m[j] + l->pnt.y * m[4 + j] +
                          l->pnt.z * m[8 + j] + m[12 + j];
            s->direction[j] =
                l->vctr.x * m[j] + l->vctr.y * m[4 + j] + l->vctr.z * m[8 + j];
        }
        s->ambient[0] = l->ltcal.amb.r;
        s->ambient[1] = l->ltcal.amb.g;
        s->ambient[2] = l->ltcal.amb.b;
        s->diffuse[0] = l->ltcal.dif.r;
        s->diffuse[1] = l->ltcal.dif.g;
        s->diffuse[2] = l->ltcal.dif.b;
        s->specular[0] = l->ltcal.spc.a;
        s->specular[1] = l->ltcal.spc.r;
        s->specular[2] = l->ltcal.spc.g;
        s->specular[3] = l->ltcal.spc.b;
        s->inner = l->ltcal.cosi;
        s->outer = l->ltcal.cose;
        s->near = l->ltcal.nrr;
        s->far = l->ltcal.frr;
    }
}

/* shade's id. under SA_SHADE_LIGHTS, the lights on now join its key. a new
 * shade's SA_REC_LIGHTS goes just before it */
static sa_shade last_shade_key;
static uint32_t last_shade_id;
static uint32_t last_shade_pic = UINT32_MAX;

static uint32_t shade_of(sa_shade shade)
{
    if (shade.mode != SA_SHADE_LIGHTS && last_shade_pic == picture_number &&
        memcmp(shade.light, last_shade_key.light,
               sizeof shade - offsetof(sa_shade, light)) == 0) {
        return last_shade_id;
    }
    sa_lights lights;
    /* a shade is what follows its id, and lights their count and each one */
    uint64_t key =
        mix(1, shade.light, sizeof shade - offsetof(sa_shade, light));
    uint32_t id;

    if (shade.mode == SA_SHADE_LIGHTS) {
        lights_now(&lights);
        key =
            mix(key, &lights.count, sizeof lights - offsetof(sa_lights, count));
    }
    if (table_name(&shades, key, &id)) {
        shade.shade = id;
        if (shade.mode == SA_SHADE_LIGHTS) {
            lights.shade = id;
            emit(SA_REC_LIGHTS, &lights, sizeof lights, NULL, 0);
        }
        emit(SA_REC_SHADE, &shade, sizeof shade, NULL, 0);
    }
    if (shade.mode != SA_SHADE_LIGHTS) {
        last_shade_key = shade;
        last_shade_id = id;
        last_shade_pic = picture_number;
    }
    return id;
}

/* the ISP and TSP words the next draw's header takes. a draw that calls
 * njGetkmPointer finds the context's, and a draw inside a run takes
 * _nj_parameterkm_'s copy */
static void header_words(enum sa1_header from, uint32_t *isp, uint32_t *tsp)
{
    if (from == SA1_RUN) {
        *isp = _nj_parameterkm_.ISPPARAMBUFFER;
        *tsp = _nj_parameterkm_.TSPPARAMBUFFER;
    } else {
        *isp = (uint32_t)_nj_current_ctx_->ISPPARAMBUFFER;
        *tsp = (uint32_t)_nj_current_ctx_->TSPPARAMBUFFER;
    }
}

/* the filter a TSP word's field asks for. a material's flags hold the field
 * where the TSP word does. the PowerVR's 2 and 3 are trilinear's two passes */
static uint8_t filter_of(uint32_t tsp)
{
    uint32_t filter = (tsp & TSP_FILTER) >> TSP_FILTER_SHIFT;

    return (uint8_t)(filter > SA_FILTER_TRILINEAR ? SA_FILTER_TRILINEAR
                                                  : filter);
}

/* how a meshset's alpha takes Ninja's constant material, as the Dreamcast's
 * walk in engine/dc/sa1/model.c names the modes */
enum alpha_mode { ALPHA_OWN, ALPHA_CONSTANT, ALPHA_OFFSET };

/* a translucent meshset's alpha byte, as the Dreamcast's point_alpha gives it.
 * ALPHA_CONSTANT puts the constant's alpha in the material's place.
 * ALPHA_OFFSET adds the two, held to 0 to 1. the value times 255 rounds toward
 * zero, as FTRC does, and keeps its low byte. a constant alpha of -0.5 goes as
 * 0x81 */
static uint32_t point_alpha(uint32_t alpha, enum alpha_mode mode,
                            float constant)
{
    float value = (float)((double)alpha * (double)INV_255);

    if (mode == ALPHA_CONSTANT) {
        value = constant;
    } else if (mode == ALPHA_OFFSET) {
        value += constant;
        if (value > 1.0F) {
            value = 1.0F;
        }
        if (!(value > 0.0F)) {
            value = 0.0F;
        }
    }
    return (uint32_t)sa_ftrc((float)((double)value * 255.0)) & 0xff;
}

static uint32_t channel(double value)
{
    double scaled = floor(value * 255.0);

    return scaled < 0.0 ? 0 : scaled > 255.0 ? 255 : (uint32_t)scaled;
}

static uint32_t argb(double a, double r, double g, double b)
{
    return channel(a) << 24 | channel(r) << 16 | channel(g) << 8 | channel(b);
}

static uint32_t argb_cached(const NJS_ARGB *c)
{
    static float last_a = -1.0F, last_r = -1.0F, last_g = -1.0F, last_b = -1.0F;
    static uint32_t last_out;

    if (c->a == last_a && c->r == last_r && c->g == last_g && c->b == last_b) {
        return last_out;
    }
    last_a = c->a;
    last_r = c->r;
    last_g = c->g;
    last_b = c->b;
    last_out = argb(c->a, c->r, c->g, c->b);
    return last_out;
}

static inline double dot3(double a0, double a1, double a2, double b0, double b1,
                          double b2)
{
    return a0 * b0 + a1 * b1 + a2 * b2;
}

/* object to the game's world, as 3 rows of 4. XMTRX is object to view, and
 * Ninja's view now is world to view, whatever the picture opened under.
 * Ninja's rows take a point as p * M. the view is rigid, so W = M V^-1. the
 * record's row j is W's column j */
static void to_world(float world[12])
{
    const float *m = native_xmtrx();
    const float *v = _nj_view_matrix_;
#ifdef SA_3DS
    const uint32_t *mw = (const uint32_t *)m;
    const uint32_t *vw = (const uint32_t *)v;
    uint32_t rot_diff = (mw[0] ^ vw[0]) | (mw[1] ^ vw[1]) | (mw[2] ^ vw[2]) |
                        (mw[4] ^ vw[4]) | (mw[5] ^ vw[5]) | (mw[6] ^ vw[6]) |
                        (mw[8] ^ vw[8]) | (mw[9] ^ vw[9]) | (mw[10] ^ vw[10]);

    if (rot_diff == 0) {
        static const float ident[12] = {1.0F, 0.0F, 0.0F, 0.0F,
                                        0.0F, 1.0F, 0.0F, 0.0F,
                                        0.0F, 0.0F, 1.0F, 0.0F};
        uint32_t tr_diff = (mw[12] ^ vw[12]) | (mw[13] ^ vw[13]) | (mw[14] ^ vw[14]);

        memcpy(world, ident, sizeof ident);
        if (tr_diff != 0) {
            const double t0 = (double)m[12] - v[12];
            const double t1 = (double)m[13] - v[13];
            const double t2 = (double)m[14] - v[14];

            world[3] = (float)(t0 * v[0] + t1 * v[1] + t2 * v[2]);
            world[7] = (float)(t0 * v[4] + t1 * v[5] + t2 * v[6]);
            world[11] = (float)(t0 * v[8] + t1 * v[9] + t2 * v[10]);
        }
        return;
    }
#endif
    const float m0 = m[0], m1 = m[1], m2 = m[2];
    const float m4 = m[4], m5 = m[5], m6 = m[6];
    const float m8 = m[8], m9 = m[9], m10 = m[10];
    const double t0 = (double)m[12] - v[12];
    const double t1 = (double)m[13] - v[13];
    const double t2 = (double)m[14] - v[14];

    for (int j = 0; j < 3; j++) {
        const float r0 = v[4 * j];
        const float r1 = v[4 * j + 1];
        const float r2 = v[4 * j + 2];

        world[4 * j] = m0 * r0 + m1 * r1 + m2 * r2;
        world[4 * j + 1] = m4 * r0 + m5 * r1 + m6 * r2;
        world[4 * j + 2] = m8 * r0 + m9 * r1 + m10 * r2;
        world[4 * j + 3] = (float)(t0 * r0 + t1 * r1 + t2 * r2);
    }
}

/* a word that may name another type's, as the layer's Uint32 colors are */
typedef uint32_t __attribute__((may_alias)) any_word;

/* memcmp's equality for aligned spans, eight words a turn. On ARM11 each
 * side's eight words come in two block loads. */
static int words_same(const void *a_words, const void *b_words, size_t count)
{
    const any_word *a = a_words;
    const any_word *b = b_words;
    size_t i = 0;

#if defined(__arm__) && !defined(__thumb__)
    if (count >= 8) {
        size_t blocks = count / 8;
        uint32_t differ;

        __asm__ volatile(
            "1:\n\t"
            "ldmia %[a]!, {r4, r5, r6, r7}\n\t"
            "ldmia %[b]!, {r8, r9, r10, r12}\n\t"
            "eor r4, r4, r8\n\t"
            "eor r5, r5, r9\n\t"
            "orr r4, r4, r5\n\t"
            "eor r6, r6, r10\n\t"
            "orr r4, r4, r6\n\t"
            "eor r7, r7, r12\n\t"
            "orr %[d], r4, r7\n\t"
            "ldmia %[a]!, {r4, r5, r6, r7}\n\t"
            "ldmia %[b]!, {r8, r9, r10, r12}\n\t"
            "eor r4, r4, r8\n\t"
            "eor r5, r5, r9\n\t"
            "orr r4, r4, r5\n\t"
            "eor r6, r6, r10\n\t"
            "orr r4, r4, r6\n\t"
            "eor r7, r7, r12\n\t"
            "orr r4, r4, r7\n\t"
            "orrs %[d], %[d], r4\n\t"
            "bne 2f\n\t"
            "subs %[n], %[n], #1\n\t"
            "bne 1b\n"
            "2:\n\t"
            : [a] "+r"(a), [b] "+r"(b), [n] "+r"(blocks), [d] "=&r"(differ)
            :
            : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r12", "cc",
              "memory");
        if (differ != 0) {
            return 0;
        }
        count &= 7;
    }
#endif
    for (; i + 8 <= count; i += 8) {
        uint32_t d = (a[i] ^ b[i]) | (a[i + 1] ^ b[i + 1]) |
                     (a[i + 2] ^ b[i + 2]) | (a[i + 3] ^ b[i + 3]) |
                     (a[i + 4] ^ b[i + 4]) | (a[i + 5] ^ b[i + 5]) |
                     (a[i + 6] ^ b[i + 6]) | (a[i + 7] ^ b[i + 7]);

        if (d != 0) {
            return 0;
        }
    }
    for (; i < count; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/* the palettes as they stand, for the picture about to open or the draw about
 * to be made. where they changed since the last version given, they get a new
 * version. either way palettes_words then holds the last version given. the
 * adapter keeps only the last, so a value held before gets a new version too */
static void snap_palettes(void)
{
    _Static_assert(sizeof palettes_words == sizeof sa1_live_colors,
                   "the capture's palettes aren't the layer's");
    /* palettes_words holds the last version given, which nothing else
     * writes: words that still match it need no copy */
    if (palettes_id >= 0 &&
        words_same(palettes_words, sa1_live_colors, sizeof palettes_words / 4)) {
        return;
    }
    uint32_t id = (uint32_t)++palettes_id;
    /* sa_cap_palettes' head and id, which its words follow */
    uint8_t record[offsetof(sa_cap_palettes, words)];

    memcpy(palettes_words, sa1_live_colors, sizeof palettes_words);
    memcpy(record + offsetof(sa_cap_palettes, palettes), &id, sizeof id);
    emit(SA_CAP_PALETTES, record, sizeof record, palettes_words, sizeof palettes_words);
}

/* the palettes ahead of a palette draw of points points under palette. the
 * draw reads palette, and the offset colors of the palette after it where it
 * is specular. it reads the unlit offsets of its points. the Dreamcast's walk
 * reads them at the call. the game may change them between two draws of one
 * picture. Sky Deck's sky sets the unlit offsets for its own draw alone. so
 * where either palette or those offsets changed since the last version given,
 * the palettes get a new version */
#ifdef SA_3DS
/* the palettes' new versions given */
uint32_t sa3ds_palette_versions;
#endif

/* each start and return of a task's callback (native_task_step and _draw):
 * any game code may run between two that differ. palettes_seen is the run of
 * the act's land task its compares below were made in, palettes_blocks the
 * palette blocks of PALETTE_WORDS they found the snapshot to hold, the
 * ninth the unlit offsets' first block, and palettes_offsets the unlit
 * offsets so found */
static uint32_t palettes_seen = UINT32_MAX;
static uint32_t palettes_blocks;
static size_t palettes_offsets;
static uint32_t pal_step_seen = UINT32_MAX;
static uint32_t pal_step_blocks;
#ifdef SA_3DS
static uint32_t pal_pic_seen = UINT32_MAX;
static uint32_t pal_pic_blocks;
#endif

/* words_same of every other word, from a and b on: count words compared */
static int halves_same(const uint32_t *a, const uint32_t *b, size_t count)
{
#if defined(__arm__) && !defined(__thumb__)
    if (count >= 4) {
        size_t blocks = count / 4;
        uint32_t differ;

        __asm__ volatile(
            "1:\n\t"
            "ldmia %[a]!, {r4, r5, r6, r7}\n\t"
            "ldmia %[b]!, {r8, r9, r10, r12}\n\t"
            "eor r4, r4, r8\n\t"
            "eor r6, r6, r10\n\t"
            "orr %[d], r4, r6\n\t"
            "ldmia %[a]!, {r4, r5, r6, r7}\n\t"
            "ldmia %[b]!, {r8, r9, r10, r12}\n\t"
            "eor r4, r4, r8\n\t"
            "eor r6, r6, r10\n\t"
            "orr r4, r4, r6\n\t"
            "orrs %[d], %[d], r4\n\t"
            "bne 2f\n\t"
            "subs %[n], %[n], #1\n\t"
            "bne 1b\n"
            "2:\n\t"
            : [a] "+r"(a), [b] "+r"(b), [n] "+r"(blocks), [d] "=&r"(differ)
            :
            : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r12", "cc",
              "memory");
        if (differ != 0) {
            return 0;
        }
        count &= 3;
    }
#endif
    for (size_t i = 0; i + 4 <= count; i += 4) {
        uint32_t d = (a[2 * i] ^ b[2 * i]) | (a[2 * i + 2] ^ b[2 * i + 2]) |
                     (a[2 * i + 4] ^ b[2 * i + 4]) | (a[2 * i + 6] ^ b[2 * i + 6]);

        if (d != 0) {
            return 0;
        }
    }
    for (size_t i = count & ~(size_t)3; i < count; i++) {
        if (a[2 * i] != b[2 * i]) {
            return 0;
        }
    }
    return 1;
}

static void palettes_drawn(uint32_t palette, int32_t points, int specular)
{
    enum { PALETTE_WORDS = SA_CAP_PALETTE_ENTRIES * 2 };
    const size_t from = palette * PALETTE_WORDS;
#ifdef SA_3DS
    /* On 3DS only the 8 palettes' base colors (even words) are used; specular
     * offset words and SA_CAP_UNLIT_OFFSETS are never read by the 3DS backend
     * or Scene. SA1 never mutates the same palette slot twice within one
     * picture, so checking each slot once per picture avoids ~130 redundant
     * 2 KB palette scans per frame when tasks draw inside step(). */
    (void)points;
    (void)specular;
    uint32_t halves = 1U << (2 * palette);

    if (pal_pic_seen == picture_number && (pal_pic_blocks & halves) != 0) {
        return;
    }
    if (!halves_same((const uint32_t *)&palettes_words[from],
                     (const uint32_t *)&sa1_live_colors[from], PALETTE_WORDS / 2)) {
        sa3ds_palette_versions++;
        snap_palettes();
        halves = 0x3ffffU;
    }
    if (pal_pic_seen != picture_number) {
        pal_pic_seen = picture_number;
        pal_pic_blocks = 0;
    }
    pal_pic_blocks |= halves;
    return;
#else
    const size_t unlit = SA_CAP_PALETTES_COUNT * PALETTE_WORDS;
    size_t offsets = points < 0                      ? 0
                     : points > SA_CAP_UNLIT_OFFSETS ? SA_CAP_UNLIT_OFFSETS
                                                     : (size_t)points;

    /* the halves of the blocks the draw reads, bit 2b a block's even words
     * and 2b + 1 its odd ones: its palette's base colors, the even words,
     * and the offset colors of its own palette, the odd words, or where it
     * is specular those of the next (scene.cpp's placed) */
    uint32_t next = specular ? palette + 1 : palette;
    uint32_t halves = (1U << (2 * palette)) | (1U << (2 * next + 1));
    /* the act's land task draws its entries one after another with nothing
     * but its matrices and draws between them (src/collision/world.c's
     * world_land_run and world_land_draw), and no draw writes a color. so
     * within one run of it, what a compare found holds for the next draw */
    int land = scene_task != NULL && sa1_step_task == scene_task;

    _Static_assert(sizeof sa1_live_colors[0] == 4,
                   "the layer's colors aren't words");
    /* The 8 light palettes are only mutated during task step(), never inside
     * draw(). Cache their verification per step_gen independently of unlit
     * offsets so draws with textured unlit materials skip re-scanning 2 KB. */
    int pal_cached = (pal_step_seen == step_gen && (pal_step_blocks & halves) == halves);
    int off_cached = (offsets == 0) ||
                     (land && palettes_seen == task_runs && palettes_offsets >= offsets);

    if (pal_cached && off_cached) {
        return;
    }
    int same = 1;

    if (!pal_cached) {
        if (!specular) {
            same = words_same(&palettes_words[from], &sa1_live_colors[from], PALETTE_WORDS);
        } else {
            const size_t odd = next * PALETTE_WORDS + 1;

            same = halves_same((const uint32_t *)&palettes_words[from],
                               (const uint32_t *)&sa1_live_colors[from], PALETTE_WORDS / 2) &&
                   halves_same((const uint32_t *)&palettes_words[odd],
                               (const uint32_t *)&sa1_live_colors[odd], PALETTE_WORDS / 2);
        }
    }
    if (!same || (!off_cached &&
                  !words_same(&palettes_words[unlit], &sa1_live_colors[unlit], offsets))) {
        snap_palettes();
        /* the snapshot now holds every word */
        halves = 0x3ffffU;
        offsets = SA_CAP_UNLIT_OFFSETS;
    }
    if (pal_step_seen != step_gen) {
        pal_step_seen = step_gen;
        pal_step_blocks = 0;
    }
    pal_step_blocks |= halves;
    if (land) {
        if (palettes_seen != task_runs) {
            palettes_seen = task_runs;
            palettes_blocks = 0;
            palettes_offsets = 0;
        }
        palettes_blocks |= halves;
        palettes_offsets = offsets > palettes_offsets ? offsets : palettes_offsets;
    }
#endif
}

/* camera.h's camera_control, as far as a cut reads it, laid out by the
 * same members */
struct camera_control_head {
    int32_t changed;
    int16_t collision;
    int8_t mode, type, level, adjust;
    uint8_t unk_0a;
    int8_t flags;
    void *step, *adjust_step;
    int32_t steps;
};
#define CAMERA_ADJUST_NONE 0

/* whether the view cut in the steps since the picture before, by the game's
 * own word. it cut where the camera started again, as camera_steps counts. it
 * also cut where the camera took a mode with no adjust mode to carry it over.
 * a camera that started again just after the picture before has run all those
 * steps. so camera_steps falling below its last count is a cut too */
static int camera_cut_since(uint32_t steps)
{
    const struct camera_control_head *control =
        (const struct camera_control_head *)statics[CAMERA_CONTROL];
    const uint32_t *camera_steps = (const uint32_t *)statics[CAMERA_STEPS];
    static uint32_t last = UINT32_MAX;
    uint32_t now = *camera_steps;

    if (now < last && last != UINT32_MAX) {
        last = now;
        return 1;
    }
    last = now;
    return now < steps || (control->steps < (int32_t)steps &&
                           control->adjust == CAMERA_ADJUST_NONE);
}

/* split_shown is TRUE from the end of a split frame's first picture to the
 * frame's end. a split frame shows two pictures for one frame of play, as 60
 * fps asks. its second picture takes the next step's tick, since play_time
 * counts the frame's steps as it ends. last_tick is the last picture's tick,
 * and tick_before the one before */
static int split_shown;
static uint32_t last_tick, tick_before;

/* Ninja's view of the moment, and what live.c's walk projects by, as a
 * record holds a view */
static sa_view view_now(void)
{
    const float *v = _nj_view_matrix_;
    sa_view now = {.focal = {sa1_screen.scale_x, sa1_screen.scale_y},
                   .center = {sa1_screen.cx, sa1_screen.cy},
                   .near_z = sa1_screen.near_clip,
                   .far_z = _nj_far_clip_};

    for (int j = 0; j < 3; j++) {
        now.world_to_view[4 * j] = v[j];
        now.world_to_view[4 * j + 1] = v[4 + j];
        now.world_to_view[4 * j + 2] = v[8 + j];
        now.world_to_view[4 * j + 3] = v[12 + j];
    }
    return now;
}

/* the id of the view a draw of the open picture is made under: Ninja's view
 * now. the first draw under a view gives it a record. placed is TRUE where the
 * view places the draw, as for all but a draw on the screen. where the picture
 * holds SA_VIEWS views and now's is new, it returns 0 for a placed draw. a
 * draw on the screen needs no view of its own, and then takes SA_VIEWS. a
 * view counts each draw it places, so a caller asks once nothing else can
 * lose its draw */
/* memcmp's equality for two views, a word at a time: each draw asks it */
static inline int view_same(const sa_view *a, const sa_view *b)
{
    const any_word *x = (const any_word *)a;
    const any_word *y = (const any_word *)b;
    uint32_t differ = 0;

    _Static_assert(sizeof *a % 4 == 0, "a view isn't whole words");
    for (size_t i = 0; i < sizeof *a / 4; i++) {
        differ |= x[i] ^ y[i];
    }
    return differ == 0;
}

static uint32_t last_view_raw[22];
static uint8_t last_view_id;

static uint8_t view_id(int placed)
{
    if (last_view_id != 0) {
        const any_word *v = (const any_word *)_nj_view_matrix_;
        any_word cur_lens[6];
        memcpy(&cur_lens[0], &sa1_screen.scale_x, 4);
        memcpy(&cur_lens[1], &sa1_screen.scale_y, 4);
        memcpy(&cur_lens[2], &sa1_screen.cx, 4);
        memcpy(&cur_lens[3], &sa1_screen.cy, 4);
        memcpy(&cur_lens[4], &sa1_screen.near_clip, 4);
        memcpy(&cur_lens[5], &_nj_far_clip_, 4);
        uint32_t differ = (v[0] ^ last_view_raw[0]) | (v[1] ^ last_view_raw[1]) |
                          (v[2] ^ last_view_raw[2]) | (v[4] ^ last_view_raw[4]) |
                          (v[5] ^ last_view_raw[5]) | (v[6] ^ last_view_raw[6]) |
                          (v[8] ^ last_view_raw[8]) | (v[9] ^ last_view_raw[9]) |
                          (v[10] ^ last_view_raw[10]) | (v[12] ^ last_view_raw[12]) |
                          (v[13] ^ last_view_raw[13]) | (v[14] ^ last_view_raw[14]) |
                          (cur_lens[0] ^ last_view_raw[16]) | (cur_lens[1] ^ last_view_raw[17]) |
                          (cur_lens[2] ^ last_view_raw[18]) | (cur_lens[3] ^ last_view_raw[19]) |
                          (cur_lens[4] ^ last_view_raw[20]) | (cur_lens[5] ^ last_view_raw[21]);

        if (differ == 0) {
            views_placed[last_view_id - 1] += placed != 0;
            return last_view_id;
        }
    }
    sa_view now = view_now();
    uint32_t id = view_count;

    while (id > 0 && !view_same(&views[id - 1], &now)) {
        id--;
    }
    if (id == 0) {
        sa_picture_view given = {.view = view_count + 1, .value = now};

        if (view_count == SA_VIEWS) {
            return (uint8_t)(placed ? 0 : SA_VIEWS);
        }
        views[view_count] = now;
        views_placed[view_count] = 0;
        id = ++view_count;
        emit(SA_REC_VIEW, &given, sizeof given, NULL, 0);
    }
    views_placed[id - 1] += placed != 0;
    memcpy(last_view_raw, _nj_view_matrix_, 16 * sizeof(uint32_t));
    memcpy(&last_view_raw[16], &sa1_screen.scale_x, 4);
    memcpy(&last_view_raw[17], &sa1_screen.scale_y, 4);
    memcpy(&last_view_raw[18], &sa1_screen.cx, 4);
    memcpy(&last_view_raw[19], &sa1_screen.cy, 4);
    memcpy(&last_view_raw[20], &sa1_screen.near_clip, 4);
    memcpy(&last_view_raw[21], &_nj_far_clip_, 4);
    last_view_id = (uint8_t)id;
    return (uint8_t)id;
}

/* write the open picture's own view into its record, as its end knows it. it
 * is the view most of the picture's placed draws were made under. the first
 * met wins a tie. where no draw is placed, it is the first view. a picture
 * with no view keeps the one it opened under */
static void picture_view_settle(void)
{
    uint32_t own = 0;

    if (view_count == 0) {
        return;
    }
    for (uint32_t i = 1; i < view_count; i++) {
        own = views_placed[i] > views_placed[own] ? i : own;
    }
    memcpy(records + picture_at + offsetof(sa_cap_picture, view), &views[own],
           sizeof views[own]);
}

/* write the open picture's background into its record, as its end finds it. it
 * is the plane's three colors, opaque as the PowerVR draws its plane. the
 * Dreamcast renders over the plane last set, so a color set mid-picture is
 * that picture's */
static void picture_back_settle(void)
{
    static const size_t corners[3] = {offsetof(sa_cap_picture, clear),
                                      offsetof(sa_cap_picture, clear_right),
                                      offsetof(sa_cap_picture, clear_below)};

    for (int i = 0; i < 3; i++) {
        uint32_t color = sa1_back[i] | 0xff000000U;

        memcpy(records + picture_at + corners[i], &color, sizeof color);
    }
}

static void begin_picture(void)
{
    uint32_t tick = play_time + (uint32_t)split_shown;
    sa_cap_picture picture = {
        .picture = picture_number, .tick = tick, .view = view_now()};
    uint32_t density = REGISTER(FOG_DENSITY);
    int mantissa = (density >> 8) & 0xff;
    int exponent = (int)(int8_t)(density & 0xff);

    snap_palettes();
    picture.fog = REGISTER(FOG_COLOR) | 0xff000000U;
    picture.fog_density = (float)(mantissa / 128.0 * pow(2.0, exponent));
    for (size_t i = 0;
         i < sizeof picture.fog_table / sizeof picture.fog_table[0]; i++) {
        picture.fog_table[i] = (uint16_t)REGISTER(FOG_TABLE + 4 * i);
    }
    picture.palettes = (uint32_t)palettes_id;
    if (camera_cut_since(tick - last_tick) && picture_number != 0) {
        picture.flags = SA_PICTURE_CUT;
    }
    tick_before = last_tick;
    last_tick = tick;
    picture_at = records_used;
    emit(SA_CAP_PICTURE, &picture, sizeof picture, NULL, 0);
    picture_open = 1;
    picture_draws = picture_lost = picture_unowned = 0;
    picture_names++;
    names_held = 0;
    view_count = 0;
    last_view_id = 0;
}

/* a task's serial: from 1, in the order the records first meet it */
#define TASK_SLOTS (1U << 14)
static struct {
    const struct task *task;
    uint32_t serial;
} serials[TASK_SLOTS];
static uint32_t serial_count, serial_live, serial_most;

static uint32_t task_slot(const struct task *task)
{
    uint32_t slot =
        (uint32_t)(((uintptr_t)task / 16) * 2654435761U) % TASK_SLOTS;

    while (serials[slot].task && serials[slot].task != task) {
        slot = (slot + 1) % TASK_SLOTS;
    }
    return slot;
}

static uint32_t serial_of(const struct task *task)
{
    uint32_t slot = task_slot(task);
    sa_task_create create = {0};

    if (serials[slot].task) {
        return serials[slot].serial;
    }
    serials[slot].task = task;
    serials[slot].serial = ++serial_count;
    serial_most = ++serial_live > serial_most ? serial_live : serial_most;
    create.task = serial_count;
    if (task->parent) {
        uint32_t parent = task_slot(task->parent);

        create.parent = serials[parent].task ? serials[parent].serial : 0;
    }
    create.step = native_name_id(task->step);
    create.level = task->parent ? SA_TASK_CHILD : (uint8_t)draw_level;
    create.records = (uint8_t)((task->work ? SA_TASK_WORK : 0) |
                               (task->motion ? SA_TASK_MOTION : 0) |
                               (task->force ? SA_TASK_FORCE : 0) |
                               (task->extra ? SA_TASK_EXTRA : 0));
    emit(SA_REC_TASK_CREATE, &create, sizeof create, NULL, 0);
    return serial_count;
}

/* a freed slot would end the search for an entry later in its run. so each
 * later entry of the run is put back from its home */
static void serial_forget(uint32_t slot)
{
    uint32_t next = (slot + 1) % TASK_SLOTS;

    serial_live--;
    serials[slot].task = NULL;
    while (serials[next].task) {
        const struct task *task = serials[next].task;
        uint32_t serial = serials[next].serial;

        serials[next].task = NULL;
        uint32_t home = task_slot(task);

        serials[home].task = task;
        serials[home].serial = serial;
        next = (next + 1) % TASK_SLOTS;
    }
}

void native_task_destroy(struct task *task)
{
    uint32_t slot = task_slot(task);

    if (recording && serials[slot].task) {
        sa_task_destroy destroy = {.task = serials[slot].serial,
                                   .destructor =
                                       native_name_id(task->destructor)};

        emit(SA_REC_TASK_DESTROY, &destroy, sizeof destroy, NULL, 0);
    }
    if (serials[slot].task) {
        serial_forget(slot);
    }
}

/* present.c's runs of a task's step and draw callback. in the native slice,
 * task.c calls native_task_step and native_task_draw in their place, and
 * Ice Cap's snow trail native_task_step for a flake's first draw */
void present_run(struct task *task, void (*step)(struct task *task));
void present_draw(struct task *task, void (*draw)(struct task *task));

void native_task_step(struct task *task, void (*step)(struct task *task))
{
    struct task *outer = sa1_step_task;

    task_runs++;
    step_gen++;
    sa1_step_task = task;
#ifdef SA_3DS
    if (sa3ds_task_profile) sa3ds_profile_task_run(task, step, 0);
    else
#endif
    present_run(task, step);
    task_runs++;
    step_gen++;
    sa1_step_task = outer;
}

/* a draw callback's draws are its task's, as a step's are. so a split frame's
 * second picture names the task its first picture drew */
void native_task_draw(struct task *task, void (*draw)(struct task *task))
{
    struct task *outer = sa1_step_task;

    if (recording) {
        (void)serial_of(task);
    }
    task_runs++;
    sa1_step_task = task;
#ifdef SA_3DS
    if (sa3ds_task_profile) sa3ds_profile_task_run(task, draw, 1);
    else
#endif
    present_draw(task, draw);
    task_runs++;
    sa1_step_task = outer;
}

/* the level task_draw_level draws, which a root task met there takes. the
 * levels run from 0 to LEVEL_LAST. task.h's TASK_LEVEL_FIRST, 8, names the
 * last, and any other level outside them goes as the last too */
#define LEVEL_LAST 7
void native_draw_level(int level)
{
    draw_level = level < 0 || level > LEVEL_LAST ? LEVEL_LAST : level;
}

static uint32_t instance(void)
{
    if (sa1_step_task) {
        return serial_of(sa1_step_task);
    }
    return SA_INSTANCE_UNOWNED | ++picture_unowned;
}

/* the adapter's number for the shape of a model's mesh, which the draw carries
 * as its thing. it hashes the model's count of points and each meshset's
 * material and polygons, which a pose leaves alone. a model whose points move
 * is a new mesh at each pose, but stays one thing. two models of one shape are
 * one thing, whose draws their order tells apart. it is never 0 */
static uint32_t shape_of(const NJS_MODEL *model)
{
    uint32_t memo = mesh_memo_slot(model);

    if (mesh_memos[memo].model == model && mesh_memos[memo].shape != 0) {
        return mesh_memos[memo].shape;
    }
    uint64_t hash = 0x7368617065736861ULL;

    hash = mix(hash, &model->nbPoint, sizeof model->nbPoint);
    hash = mix(hash, &model->nbMeshset, sizeof model->nbMeshset);
    for (uint32_t i = 0; i < model->nbMeshset; i++) {
        const NJS_MESHSET *set = &model->meshsets[i];
        struct set_size size;

        set_size(set, &size);
        hash = mix(hash, set, 4);
        hash = mix(hash, set->meshes, 2 * size.halves);
    }
    uint32_t shape = (uint32_t)(hash ^ hash >> 32);
    uint32_t out = shape != 0 ? shape : 1;

    if (mesh_memos[memo].model == model) {
        mesh_memos[memo].shape = out;
    }
    return out;
}

/* the count of each drawer's draws of each thing in the open picture: the next
 * one's nth. a slot is the open picture's where its picture equals
 * picture_names. begin_picture steps picture_names, so no slot is cleared.
 * every draw no task owns counts as one drawer's */
#ifdef SA_3DS
/* On 3DS without desktop capture, nth_of() is bypassed (draw.thing/nth are
 * unused by the 3DS backend); keep only 512 slots (8 KB vs 128 KB) in .bss
 * to give Old 3DS +120 KB of permanent heap headroom. */
#define NAME_SLOTS (1U << 9)
#else
#define NAME_SLOTS (1U << 17)
#endif
static struct {
    uint64_t name; /* the drawer's instance, then the thing */
    uint32_t picture, count;
} names[NAME_SLOTS];

/* put in *nth the nth of the open picture's next draw of thing by instance. it
 * returns 1, or 0 where the picture names NAME_SLOTS / 2 drawers' things
 * already */
static int nth_of(uint32_t instance, uint32_t thing, uint32_t *nth)
{
    uint64_t name =
        (uint64_t)(instance & SA_INSTANCE_UNOWNED ? SA_INSTANCE_UNOWNED
                                                  : instance)
            << 32 |
        thing;
    uint32_t slot = (uint32_t)((name ^ name >> 32) * 2654435761U) % NAME_SLOTS;

    while (names[slot].picture == picture_names && names[slot].name != name) {
        slot = (slot + 1) % NAME_SLOTS;
    }
    if (names[slot].picture != picture_names) {
        if (names_held == NAME_SLOTS / 2) {
            return 0;
        }
        names_held++;
        names_most = names_held > names_most ? names_held : names_most;
        names[slot].name = name;
        names[slot].picture = picture_names;
        names[slot].count = 0;
    }
    *nth = names[slot].count++;
    return 1;
}

/* the start of njModelE.c's struct calc_work, laid out as it is there */
struct calc_work {
    NJS_VECTOR light_direction;
    float negative_diffuse;
    int32_t point_count;
    void *queue_points;
    NJS_POINT3 *points;
    NJS_VECTOR *normals;
    float ambient;
};

const float *sa1_light_tint(void)
{
    return (const float *)statics[EASY_TINT];
}

static struct calc_work *easy_calc(void)
{
    return (struct calc_work *)statics[EASY_CALC];
}

/* dreamcast.h's port_easy_light. here the light lies in calc, the work of the
 * njModelE.c that the native slice builds */
NJS_VECTOR *port_easy_light(void)
{
    return &easy_calc()->light_direction;
}

void sa1_easy_light(double light[3], float *ambient, float *diffuse)
{
    const struct calc_work *calc = easy_calc();

    light[0] = calc->light_direction.x;
    light[1] = calc->light_direction.y;
    light[2] = calc->light_direction.z;
    *ambient = calc->ambient;
    *diffuse = -calc->negative_diffuse;
}

void sa1_simple_light(double light[3], float *ambient, float *diffuse)
{
    const float *direction = (const float *)statics[SIMPLE_DIRECTION];
    double length = sqrt(dot3(direction[0], direction[1], direction[2],
                              direction[0], direction[1], direction[2]));

    /* SimpleCalcModelLight holds it to a unit's length */
    for (int i = 0; i < 3; i++) {
        light[i] = length > 0.0 ? direction[i] / length : direction[i];
    }
    *diffuse = *(const float *)statics[SIMPLE_SCALE];
    *ambient = *(const float *)statics[SIMPLE_AMBIENT];
}

/* the state a model's draw reads as it is called. its model, its drawer's
 * light, XMTRX and Ninja's view are read elsewhere */
struct draw_state {
    const NJS_TEXLIST *texlist;
    NJS_ARGB material; /* Ninja's constant material */
    const struct sa1_attrs *attrs;
    uint32_t isp, tsp; /* the header words */
    uint8_t palette; /* under SA_SHADE_PALETTE, which of the eight */
};

/* a material's flags, own, as a draw under attrs takes them */
static uint32_t flags_as_drawn(const struct sa1_attrs *attrs, uint32_t own)
{
    return attrs->constant ? (own & attrs->and_bits) | attrs->or_bits : own;
}

/* a material as the draw takes it, by the drawer it goes through */
static sa_cap_material material_as_drawn(const NJS_MATERIAL *own_material,
                                         uint8_t mode,
                                         const struct draw_state *state,
                                         uint32_t specular_on)
{
    const struct sa1_attrs *attrs = state->attrs;
    uint32_t own = own_material->attrflags;
    uint32_t drawn = flags_as_drawn(attrs, own);
    uint32_t flags = attrs->flags;
    int ninja = attrs->forms;
    enum alpha_mode alpha_mode =
        flags & NJD_CONTROL_3D_CONSTANT_MATERIAL ? ALPHA_CONSTANT
        : flags & NJD_CONTROL_3D_OFFSET_MATERIAL ? ALPHA_OFFSET
                                                 : ALPHA_OWN;
    uint32_t diffuse = own_material->diffuse.color;
    uint32_t texture = SA_CAP_NONE;
    uint32_t bits = 0;
    int translucent = (drawn & NJD_FLAG_USE_ALPHA) != 0;
    int unlit = (drawn & NJD_FLAG_IGNORE_LIGHT) != 0;
    sa_cap_material out = {0};
    double a = (double)((diffuse >> 24) & 255) / 255;
    double r = (double)((diffuse >> 16) & 255) / 255;
    double g = (double)((diffuse >> 8) & 255) / 255;
    double b = (double)(diffuse & 255) / 255;
    uint32_t color = diffuse;

    if ((drawn & NJD_FLAG_USE_TEXTURE) && (own & NJD_FLAG_USE_TEXTURE)) {
        texture = texture_of(state->texlist,
                             own_material->attr_texId & MATERIAL_TEXTURE);
    }
    bits |= texture != SA_CAP_NONE ? SA_MAT_TEXTURE : 0;
    bits |= translucent ? SA_MAT_BLEND : 0;
    bits |= own & NJD_FLAG_USE_ENV ? SA_MAT_ENV : 0;
    bits |= drawn & NJD_FLAG_DOUBLE_SIDE ? SA_MAT_DOUBLE : 0;
    bits |= ninja && !(drawn & NJD_FLAG_DOUBLE_SIDE) ? SA_MAT_CULL : 0;
    bits |= unlit ? SA_MAT_UNLIT : 0;
    bits |= specular_on ? SA_MAT_SPECULAR : 0;
    /* a textured opaque unlit meshset shades as a decal, but under the simple
     * drawer, SA_SHADE_LINEAR. that drawer gives an unlit one its diffuse as
     * the intensity the texel takes, as njModelS.c's
     * njStartVertexTexOpaqueIntens does. a textured meshset adds its offset
     * color, but for a translucent unlit one in the Ninja forms */
    bits |= texture != SA_CAP_NONE && unlit && !translucent &&
                    mode != SA_SHADE_LINEAR
                ? SA_MAT_DECAL
                : 0;
    bits |= texture != SA_CAP_NONE && !(ninja && translucent && unlit)
                ? SA_MAT_OFFSET
                : 0;
    bits |= drawn & NJD_FLAG_CLAMP_U ? SA_MAT_CLAMP_U : 0;
    bits |= drawn & NJD_FLAG_CLAMP_V ? SA_MAT_CLAMP_V : 0;
    bits |= drawn & FLIP_U ? SA_MAT_FLIP_U : 0;
    bits |= drawn & FLIP_V ? SA_MAT_FLIP_V : 0;
    bits |= ninja ? SA_MAT_CONSTANT : 0;
    /* the walk's unlit translucent meshset writes white into every point's
     * base color, as model.src's does. the model's later meshsets draw from
     * those points, whatever their materials. SA_MAT_WHITE marks the material
     * whose meshset whitens, and a backend carries the white on from that
     * meshset. so a material an earlier meshset names too is drawn both ways.
     * the Ninja forms give every point the constant color instead, and Ninja's
     * own drawers shade each meshset alone */
    bits |= mode == SA_SHADE_PALETTE && !ninja && translucent && unlit
                ? SA_MAT_WHITE
                : 0;
    if (mode == SA_SHADE_LIGHTS) {
        /* the full drawer: a lit textured meshset adds its specular as the
         * offset. a face of a one-sided material that turns from the eye is
         * skipped */
        bits &= ~(uint32_t)(SA_MAT_DECAL | SA_MAT_OFFSET);
        bits |= texture != SA_CAP_NONE && !unlit &&
                        !(drawn & NJD_FLAG_IGNORE_SPECULAR)
                    ? SA_MAT_OFFSET
                    : 0;
        bits |= drawn & NJD_FLAG_DOUBLE_SIDE ? 0 : SA_MAT_CULL;
    }
    if (mode == SA_SHADE_RAMP) {
        const float *tint = sa1_light_tint();

        color = drawn & NJD_FLAG_USE_TEXTURE
                    ? argb(a, tint[1], tint[2], tint[3])
                    : argb(a, r * tint[1], g * tint[2], b * tint[3]);
    } else if (mode == SA_SHADE_LINEAR || mode == SA_SHADE_LIGHTS) {
        const NJS_ARGB *c = &state->material;

        if ((drawn & NJD_FLAG_USE_TEXTURE) &&
            (flags & NJD_CONTROL_3D_CONSTANT_TEXTURE_MATERIAL)) {
            r = g = b = 1.0;
        }
        if (flags & NJD_CONTROL_3D_CONSTANT_MATERIAL) {
            a = c->a;
            r = c->r;
            g = c->g;
            b = c->b;
        } else if (flags & NJD_CONTROL_3D_OFFSET_MATERIAL) {
            a += c->a;
            r += c->r;
            g += c->g;
            b += c->b;
        }
        color = argb(a, r, g, b);
    }
    out.texture = texture;
    out.specular = own_material->specular.color;
    out.flags = (uint16_t)bits;
    out.alpha = (uint8_t)point_alpha((diffuse >> 24) & 0xff, alpha_mode,
                                     state->material.a);
    out.filter = filter_of(drawn);
    out.src = (uint8_t)((drawn & TSP_SRC) >> TSP_SRC_SHIFT);
    out.dst = (uint8_t)((drawn & TSP_DST) >> TSP_DST_SHIFT);
    out.mip_bias = (uint8_t)((drawn & TSP_MIPMAP_D) >> TSP_MIPMAP_D_SHIFT);
    out.diffuse = color;
    if (mode == SA_SHADE_LIGHTS) {
        /* the highlight's step, as njCalcLightMaterials truncates it */
        float step = own_material->exponent;

        out.exponent = !(step >= 0.0F) ? 0
                       : step > 255.0F ? 255
                                       : (uint8_t)step;
    }
    return out;
}

/* how many materials a model's meshsets name. it is nbMat, or one past the
 * highest id a meshset names where that is more. the game's drawers take a
 * meshset's material from the list whatever the count says. Sky Deck's cannon
 * counts none and draws with its list's first */
static uint32_t materials_named(const NJS_MODEL *model)
{
#ifdef SA_3DS
    uint32_t memo = mesh_memo_slot(model);

    if (mesh_memos[memo].model == model && mesh_memos[memo].mat_count != 0 &&
        mesh_memos[memo].nb_meshset == model->nbMeshset &&
        mesh_memos[memo].nb_mat == model->nbMat) {
        return mesh_memos[memo].mat_count - 1U;
    }
#endif
    uint32_t count = model->nbMat;

    for (uint32_t i = 0; i < model->nbMeshset; i++) {
        uint32_t id = model->meshsets[i].type_matId & MATERIAL_ID;

        count = id >= count ? id + 1 : count;
    }
#ifdef SA_3DS
    if (mesh_memos[memo].model == model && count < UINT16_MAX) {
        mesh_memos[memo].mat_count = (uint16_t)(count + 1U);
    }
#endif
    return count;
}

/* the state a draw finds as it is called. header says where its header words
 * come from, and attrs are its constant attributes */
static struct draw_state state_now(enum sa1_header header,
                                   const struct sa1_attrs *attrs)
{
    struct draw_state state = {
        .texlist = _nj_current_texlist,
        .material = _nj_constant_material_,
        .attrs = attrs,
        /* the palette whose words the layer's pointer names, of the eight */
        .palette = (uint8_t)(((sa1_live_palette - sa1_live_colors) /
                              (SA_PALETTE_ENTRIES * 2)) &
                             7)};

    header_words(header, &state.isp, &state.tsp);
    return state;
}

/* the keys in meshes and lists of the mesh and the list of materials a draw
 * reads */
struct reads {
    uint64_t mesh, list;
};

/* the most materials a list holds: as many ids as follow an
 * sa_cap_materials in its record */
#define LIST_MOST ((SA_CAP_RECORD_MOST - sizeof(sa_cap_materials)) / 4)

/* give draw what a draw of model under state names: its mesh, materials, tint
 * and shade. reads takes the keys of its mesh and list. it returns 1, or 0
 * where the capture can't name it */
#define MATLIST_MEMOS 512
#define MATLIST_MEMO_MAX 16
static struct {
    const NJS_MATERIAL *mats;
    const NJS_TEXLIST *texlist;
    const NJS_TEXNAME *texnames;
    uint32_t nb_texture;
    uint32_t tex_gen;
    uint32_t count;
    uint32_t specular;
    uint32_t alpha_bits;
    uint32_t list_slot;
    uint32_t last_pic;
    struct sa1_attrs attrs;
    uint64_t list_key;
    NJS_MATERIAL raw[MATLIST_MEMO_MAX];
} matlist_memos[MATLIST_MEMOS];

static int model_draw(const NJS_MODEL *model, uint8_t mode,
                      const struct draw_state *state, sa_draw *draw,
                      struct reads *reads)
{
    static uint32_t ids[LIST_MOST];
    static uint64_t keys[LIST_MOST];
    uint32_t mesh;
    uint32_t count = materials_named(model);
    double light[3] = {0, 0, 0};
    sa_shade shade = {.mode = mode};
    const NJS_ARGB *c = &state->material;
    const float *v = _nj_view_matrix_;

    /* a list one record can't hold is counted, and leaves the draw out
     * ahead of its mesh's name */
    if (count > LIST_MOST) {
        records_refused++;
        return 0;
    }
#ifdef SA_3DS
    uint64_t named_at = CAPTURE_TICK();
#endif
    mesh = mesh_of(model);
#ifdef SA_3DS
    uint64_t meshed_at = CAPTURE_TICK();
    sa3ds_ticks_model_parts[8] += meshed_at - named_at;
#endif
    if (mesh == SA_CAP_NONE) {
        return 0;
    }
    reads->mesh = meshes.named;
    uint32_t specular = 0;

    if (model->nbMeshset != 0 && model->meshsets != NULL && model->mats != NULL &&
        count > 0) {
        const NJS_MATERIAL *first =
            &model->mats[model->meshsets->type_matId & MATERIAL_ID];
        uint32_t first_flags = flags_as_drawn(state->attrs, first->attrflags);

        specular =
            !(first_flags & NJD_FLAG_IGNORE_SPECULAR) && first->specular.color != 0;
    }
    uint32_t list_id = 0;
    int list_cached = 0;
    uint32_t ml_slot = 0;
    uint32_t alpha_bits = 0;

    if (mode == SA_SHADE_PALETTE && count > 0 && count <= MATLIST_MEMO_MAX &&
        model->mats != NULL) {
        memcpy(&alpha_bits, &state->material.a, sizeof alpha_bits);
        uint32_t ml_set = (((uint32_t)((uintptr_t)model->mats / 4) * 2654435761U) >> 24) << 1;
        const NJS_TEXNAME *tn = state->texlist ? state->texlist->textures : NULL;
        uint32_t nt = state->texlist ? state->texlist->nbTexture : 0;

        /* 2-way set-associative matlist cache with direct list_slot lookup. */
        for (uint32_t w = 0; w < 2; w++) {
            uint32_t idx = ml_set + w;

            if (matlist_memos[idx].mats == model->mats &&
                matlist_memos[idx].count == count &&
                matlist_memos[idx].texlist == state->texlist &&
                matlist_memos[idx].texnames == tn &&
                matlist_memos[idx].nb_texture == nt &&
                matlist_memos[idx].tex_gen == matlist_tex_gen &&
                matlist_memos[idx].specular == specular &&
                matlist_memos[idx].alpha_bits == alpha_bits &&
                memcmp(&matlist_memos[idx].attrs, state->attrs, sizeof(struct sa1_attrs)) == 0) {
                ml_slot = idx;
                if (((picture_number + idx) & 31U) != 0 &&
                    words_same(model->mats, matlist_memos[idx].raw,
                               count * (sizeof(NJS_MATERIAL) / 4))) {
                    uint64_t lk = matlist_memos[idx].list_key;
                    uint32_t lslot = matlist_memos[idx].list_slot;

                    if (lslot < TABLE_SLOTS && lists.keys[lslot] == lk) {
                        lists.named = lk;
                        list_id = lists.ids[lslot];
#ifdef SA_3DS
                        if (lists.used[lslot] != picture_number) {
                            lists.used[lslot] = picture_number;
                            lists.again[lslot] = 1;
                        }
#else
                        lists.used[lslot] = picture_number;
#endif
                        matlist_memos[idx].last_pic = picture_number;
                        list_cached = 1;
                    }
                }
                break;
            }
        }
        if (!list_cached && matlist_memos[ml_slot].mats != model->mats) {
            if (matlist_memos[ml_set].mats == NULL) {
                ml_slot = ml_set;
            } else if (matlist_memos[ml_set + 1].mats == NULL) {
                ml_slot = ml_set + 1;
            } else {
                ml_slot = matlist_memos[ml_set].last_pic <= matlist_memos[ml_set + 1].last_pic
                              ? ml_set
                              : ml_set + 1;
            }
        }
    }
    if (!list_cached) {
        for (uint32_t i = 0; i < count; i++) {
            ids[i] = material_of(
                material_as_drawn(&model->mats[i], mode, state, specular));
            keys[i] = materials.named;
        }
    }
#ifdef SA_3DS
    uint64_t listed_at = CAPTURE_TICK();
    sa3ds_ticks_model_parts[9] += listed_at - meshed_at;
#endif
    draw->mesh = mesh;
    if (list_cached) {
        draw->materials = list_id;
        reads->list = lists.named;
    } else {
        draw->materials = materials_of(ids, keys, count);
        reads->list = lists.named;
        if (mode == SA_SHADE_PALETTE && count > 0 && count <= MATLIST_MEMO_MAX &&
            model->mats != NULL) {
            matlist_memos[ml_slot].mats = model->mats;
            matlist_memos[ml_slot].texlist = state->texlist;
            matlist_memos[ml_slot].texnames = state->texlist ? state->texlist->textures : NULL;
            matlist_memos[ml_slot].nb_texture = state->texlist ? state->texlist->nbTexture : 0;
            matlist_memos[ml_slot].tex_gen = matlist_tex_gen;
            matlist_memos[ml_slot].count = count;
            matlist_memos[ml_slot].specular = specular;
            matlist_memos[ml_slot].alpha_bits = alpha_bits;
            matlist_memos[ml_slot].list_slot = table_find(&lists, reads->list);
            matlist_memos[ml_slot].last_pic = picture_number;
            matlist_memos[ml_slot].attrs = *state->attrs;
            matlist_memos[ml_slot].list_key = reads->list;
            memcpy(matlist_memos[ml_slot].raw, model->mats, count * sizeof(NJS_MATERIAL));
        }
    }
    draw->tint = argb_cached(c);
#ifdef SA_3DS
    static uint32_t md_sh_pic = UINT32_MAX, md_sh_isp, md_sh_tsp, md_sh_id;
    static uint8_t md_sh_pal;
    static uint32_t md_sh_v[12];
    static float md_sh_l[3];
    int shade_hit = 0;

    if (mode == SA_SHADE_PALETTE && md_sh_pic == picture_number &&
        md_sh_pal == state->palette && md_sh_isp == state->isp && md_sh_tsp == state->tsp &&
        md_sh_l[0] == sa1_live_light.x && md_sh_l[1] == sa1_live_light.y &&
        md_sh_l[2] == sa1_live_light.z) {
        const any_word *vw = (const any_word *)v;
        uint32_t diff = (vw[0] ^ md_sh_v[0]) | (vw[1] ^ md_sh_v[1]) | (vw[2] ^ md_sh_v[2]) |
                        (vw[4] ^ md_sh_v[4]) | (vw[5] ^ md_sh_v[5]) | (vw[6] ^ md_sh_v[6]) |
                        (vw[8] ^ md_sh_v[8]) | (vw[9] ^ md_sh_v[9]) | (vw[10] ^ md_sh_v[10]);

        if (diff == 0) {
            draw->shade = md_sh_id;
            shade_hit = 1;
        }
    }
    if (!shade_hit)
#endif
    {
        if (mode == SA_SHADE_RAMP) {
            sa1_easy_light(light, &shade.ambient, &shade.diffuse);
        } else if (mode == SA_SHADE_LINEAR) {
            sa1_simple_light(light, &shade.ambient, &shade.diffuse);
        } else if (mode == SA_SHADE_PALETTE) {
            light[0] = sa1_live_light.x;
            light[1] = sa1_live_light.y;
            light[2] = sa1_live_light.z;
        }
        const float lx = (float)light[0], ly = (float)light[1], lz = (float)light[2];

        for (int j = 0; j < 3; j++) {
            shade.light[j] = v[4 * j] * lx + v[4 * j + 1] * ly + v[4 * j + 2] * lz;
        }
        shade.palette = state->palette;
        shade.depth = (uint8_t)((state->isp & ISP_DEPTH) >> ISP_DEPTH_SHIFT);
        shade.fog = (uint8_t)((state->tsp & TSP_FOG) >> TSP_FOG_SHIFT);
        shade.flags =
            state->isp & ISP_Z_WRITE_DISABLE ? SA_SHADE_NO_DEPTH_WRITE : 0;
        draw->shade = shade_of(shade);
#ifdef SA_3DS
        if (mode == SA_SHADE_PALETTE) {
            md_sh_pic = picture_number;
            md_sh_pal = state->palette;
            md_sh_isp = state->isp;
            md_sh_tsp = state->tsp;
            md_sh_l[0] = lx;
            md_sh_l[1] = ly;
            md_sh_l[2] = lz;
            memcpy(md_sh_v, v, 12 * sizeof(uint32_t));
            md_sh_id = draw->shade;
        }
#endif
    }
#ifdef SA_3DS
    sa3ds_ticks_model_parts[10] += CAPTURE_TICK() - listed_at;
    sa3ds_ticks_model_parts[11] += count;
#endif
    return 1;
}

/* the act's scene: the land the land's task holds. each entry it may draw is a
 * part, as is each model of its moving parts. a draw by the land's task finds
 * its part again by the model. a land's entries may share a model, so a part
 * keeps where it stood.
 *
 * a reader's part reads its mesh and its list of materials, and a release of
 * either ends it. so the tables hold just the two a part reads now. at first
 * those are what it was given with. after a kept picture draws it, they are
 * what that picture's first draw of it named. a draw in a dropped picture
 * never reaches a reader, and moves no hold. a reader copies shades and
 * materials as parts and lists are given. so they go as any name does. a
 * material named again finds its list by materials_of's key */
#ifdef SA_3DS
/* under a quarter of the 3DS's TABLE_SLOTS: the stages measured held at most
 * 381 parts (Emerald Coast, Azahar) */
#define SCENE_PARTS 4095
#else
#define SCENE_PARTS 8192
#endif
_Static_assert(SCENE_PARTS < TABLE_SLOTS / 4 && SCENE_PARTS <= UINT16_MAX,
               "the scene's parts outgrow what a table holds for them");
struct part {
    const NJS_MODEL *model;
    uint32_t instance;
    uint32_t next; /* the next part of the model's chain, from 1, or 0 */
    float world[12];
    struct reads reads; /* held in the tables, each key table_hold's */
    struct reads drawn; /* by the open picture's first draw of it */
    int in_picture; /* TRUE once the open picture drew it */
    uint8_t unique_model; /* 1 when no other part shares this model pointer */
#ifdef SA_3DS
    /* Per-part static capture cache (never collides across parts): bypasses
     * mesh_of(), materials_named(), and matlist_memos on unchanged stage chunks. */
    uint8_t fast_mesh_ok;
    uint8_t fast_list_ok;
    uint8_t fast_has_normals;
    uint16_t fast_mat_count;
    uint16_t fast_nb_meshset;
    uint32_t fast_nb_point;
    uint32_t fast_mesh_slot;
    uint32_t fast_list_slot;
    uint32_t fast_tex_gen;
    uint32_t fast_mats_hash;
    uint32_t fast_alpha_bits;
    struct sa1_attrs fast_attrs;
    const NJS_TEXLIST *fast_texlist;
    const NJS_MATERIAL *fast_mats;
    float fast_center[4];
#endif
};
static struct part parts[SCENE_PARTS];
static uint32_t part_heads[SCENE_PARTS]; /* a chain's first part, from 1 */
static uint32_t part_count;
static uint32_t parts_most; /* the most an act's scene held */
static uint32_t parts_drawn[SCENE_PARTS]; /* in the open picture, from 0 */
static uint32_t parts_drawn_count;
/* TRUE from native_land_loaded's scene until native_land_released, and that
 * scene's name */
static int scene_stays;
static uint32_t scene_name;

static uint32_t part_home(const NJS_MODEL *model)
{
    return (uint32_t)(((uintptr_t)model / 4) * 2654435761U) % SCENE_PARTS;
}

/* the parts by model and place, so a part found where it stood takes no walk
 * of its model's chain: each chain of exact_heads holds the parts whose
 * model and world key there, from 1, by exact_next. a world with a value
 * that isn't finite keys nowhere, and its part goes uncounted here. -0 keys
 * as 0, so worlds that key alike and compare equal are those part_drawn
 * finds no distance between */
#define EXACT_SLOTS 4096
static uint32_t exact_heads[EXACT_SLOTS];
static uint32_t exact_next[SCENE_PARTS];
static uint16_t exact_slot[SCENE_PARTS]; /* where a part keys, or EXACT_SLOTS */

static uint32_t exact_key(const NJS_MODEL *model, const float world[12])
{
    uint32_t h = (uint32_t)(uintptr_t)model * 2654435761U;

    for (int i = 0; i < 12; i++) {
        uint32_t bits;
        float v = world[i] == 0.0F ? 0.0F : world[i];

        if (!isfinite(v)) {
            return EXACT_SLOTS;
        }
        memcpy(&bits, &v, sizeof bits);
        h = (h ^ bits) * 0x01000193U;
        h ^= h >> 15;
    }
    return h % EXACT_SLOTS;
}

static int same_world(const float a[12], const float b[12])
{
    for (int i = 0; i < 12; i++) {
        if (!(a[i] == b[i])) {
            return FALSE;
        }
    }
    return TRUE;
}

static void exact_add(uint32_t index)
{
    uint32_t slot = exact_key(parts[index].model, parts[index].world);

    exact_slot[index] = (uint16_t)slot;
    if (slot == EXACT_SLOTS) {
        return;
    }
    exact_next[index] = exact_heads[slot];
    exact_heads[slot] = index + 1;
}

static void exact_remove(uint32_t index)
{
    uint32_t slot = exact_slot[index];

    if (slot == EXACT_SLOTS) {
        return;
    }
    for (uint32_t *at = &exact_heads[slot]; *at != 0; at = &exact_next[*at - 1]) {
        if (*at == index + 1) {
            *at = exact_next[index];
            return;
        }
    }
}

/* the part the land's task draws as it draws model at world, or null. of the
 * model's parts it is the one that stood nearest, and it moves to world */
/* the parts the land's task found, in the order of its draws, for its last
 * run and the one it makes now: the same draw of the next run starts its
 * search from the part it found */
#define SEQ_PARTS 4096
static uint32_t seq_last[SEQ_PARTS], seq_now[SEQ_PARTS]; /* from 1 */
static uint32_t seq_last_count, seq_count, seq_run;

static void seq_turn(void)
{
    if (seq_run != task_runs) {
        memcpy(seq_last, seq_now, seq_count * sizeof seq_now[0]);
        seq_last_count = seq_count;
        seq_count = 0;
        seq_run = task_runs;
    }
}

static struct part *part_seed(const NJS_MODEL *model)
{
    seq_turn();
    if (seq_count < seq_last_count && seq_last[seq_count] != 0 &&
        seq_last[seq_count] <= part_count &&
        parts[seq_last[seq_count] - 1].model == model) {
        return &parts[seq_last[seq_count] - 1];
    }
    return NULL;
}

static void part_seen(uint32_t index)
{
    seq_turn();
    if (seq_count < SEQ_PARTS) {
        seq_now[seq_count++] = index + 1;
    }
}

/* the walk's choice among model's parts, given seed among them: the nearest
 * to world, and of those as near the newest, the chain's first. the walk
 * keeps the chain's first part where its distance is no number, and so does
 * this; null where the seed's distance is no number either */
static struct part *nearest_from(const NJS_MODEL *model, const float world[12],
                                 struct part *seed)
{
    double least = 0;
    struct part *found = seed;
    int first = TRUE;

    for (int i = 0; i < 12; i++) {
        double d = (double)seed->world[i] - world[i];

        least += d * d;
    }
    if (least != least) {
        return NULL;
    }
    for (uint32_t at = part_heads[part_home(model)]; at != 0;
         at = parts[at - 1].next) {
        struct part *part = &parts[at - 1];

        if (part->model != model) {
            continue;
        }
        if (first) {
            /* the chain's first, which the walk keeps where its distance is
             * no number */
            double own = 0;

            first = FALSE;
            for (int i = 0; i < 12; i++) {
                double d = (double)part->world[i] - world[i];

                own += d * d;
            }
            if (own != own) {
                return part;
            }
        }
        if (part == seed) {
            continue;
        }
        int newer = part > found;
        double along_x = (double)part->world[3] - world[3];
        double bound = along_x * along_x;

        if (bound > least || (bound == least && !newer)) {
            continue;
        }
        double apart = 0;

        for (int i = 0; i < 12 && apart <= least; i++) {
            double d = (double)part->world[i] - world[i];

            apart += d * d;
        }
        if (apart < least || (apart == least && newer)) {
            found = part;
            least = apart;
        }
    }
    return found;
}

static struct part *part_drawn(const NJS_MODEL *model, const float world[12])
{
    struct part *found = NULL;
    double least = 0;
    int measured = FALSE;

    if (!scene_task || sa1_step_task != scene_task) {
        return NULL;
    }
    /* Fast path: when the draw sequence matches the last run's part and it
     * stands at the exact same matrix, and is unique (or newest on its chain),
     * skip hashing world into exact_heads. */
    struct part *seed = part_seed(model);

    if (seed != NULL && same_world(seed->world, world)) {
        uint32_t seed_id = (uint32_t)(seed - parts) + 1;

        if (seed->unique_model || part_heads[part_home(model)] == seed_id) {
            part_seen(seed_id - 1);
            return seed;
        }
    }
    /* the walk below finds the first of the chain that stands at world,
     * where one does: the chain runs from the newest part, so that is the
     * newest of the model's parts that stand there */
    uint32_t slot = exact_key(model, world);

    if (slot != EXACT_SLOTS) {
        uint32_t newest = 0;

        for (uint32_t at = exact_heads[slot]; at != 0; at = exact_next[at - 1]) {
            if (at > newest && parts[at - 1].model == model &&
                same_world(parts[at - 1].world, world)) {
                newest = at;
            }
        }
        if (newest != 0) {
            memcpy(parts[newest - 1].world, world, 12 * sizeof world[0]);
            part_seen(newest - 1);
            return &parts[newest - 1];
        }
        /* a part that moves: the walk finds the nearest, the newest of
         * those as near. the part this draw found in the land's last run
         * bounds the distance from the start, so the others' x alone
         * rejects most */
        if (seed != NULL) {
            struct part *nearest = nearest_from(model, world, seed);

            if (nearest != NULL) {
                uint32_t index = (uint32_t)(nearest - parts);

                exact_remove(index);
                memcpy(nearest->world, world, 12 * sizeof world[0]);
                exact_add(index);
                part_seen(index);
                return nearest;
            }
        }
    }
    for (uint32_t at = part_heads[part_home(model)]; at != 0;
         at = parts[at - 1].next) {
        struct part *part = &parts[at - 1];
        double apart = 0;

        if (part->model != model) {
            continue;
        }
        if (!found) {
            found = part;
            continue;
        }
        /* a model with one part needs no distance. when another part shares
         * it, measure the first in the same order as every later candidate */
        if (!measured) {
            for (int i = 0; i < 12; i++) {
                double d = (double)found->world[i] - world[i];

                least += d * d;
            }
            measured = TRUE;
            if (least == 0) {
                break; /* none stands nearer than where it stands */
            }
        }
        /* one squared component is already a lower bound on the whole
         * distance. repeated land entries usually differ along x, so reject
         * those before counting the rotation's first three components */
        double along_x = (double)part->world[3] - world[3];

        if (along_x * along_x >= least) {
            continue;
        }
        /* a sum of squares only grows, so a part that already stands as far
         * as the nearest found can't take its place, and stops counting */
        for (int i = 0; i < 12 && apart < least; i++) {
            double d = (double)part->world[i] - world[i];

            apart += d * d;
        }
        if (apart < least) {
            found = part;
            least = apart;
            if (least == 0) {
                break; /* none stands nearer than where it stands */
            }
        }
    }
    if (found) {
        uint32_t index = (uint32_t)(found - parts);

        exact_remove(index);
        memcpy(found->world, world, 12 * sizeof world[0]);
        exact_add(index);
        part_seen(index);
    }
    return found;
}

/* the open picture ends, kept or dropped. where it is kept, each part it drew
 * holds what the picture's first draw of it named. the part lets go of what it
 * held before */
static void parts_settle(int kept)
{
    for (uint32_t i = 0; i < parts_drawn_count; i++) {
        struct part *part = &parts[parts_drawn[i]];
        struct reads before = part->reads;

        part->in_picture = 0;
        if (kept) {
            if (part->drawn.mesh != before.mesh) {
                part->reads.mesh = table_hold(&meshes, part->drawn.mesh);
                table_release(&meshes, before.mesh);
#ifdef SA_3DS
                part->fast_mesh_ok = 0;
#endif
            }
            if (part->drawn.list != before.list) {
                part->reads.list = table_hold(&lists, part->drawn.list);
                table_release(&lists, before.list);
#ifdef SA_3DS
                part->fast_list_ok = 0;
#endif
            }
        }
    }
    parts_drawn_count = 0;
}

static void record_model(const NJS_MODEL *model, uint8_t mode,
                         enum sa1_header header, const struct sa1_attrs *attrs,
                         uint16_t flags);

void sa1_record_model(const NJS_MODEL *model, uint8_t mode,
                      enum sa1_header header, const struct sa1_attrs *attrs,
                      uint16_t flags)
{
#ifdef SA_3DS
    uint64_t began = CAPTURE_TICK();

    record_model(model, mode, header, attrs, flags);
    sa3ds_ticks_capture[0] += CAPTURE_TICK() - began;
#else
    record_model(model, mode, header, attrs, flags);
#endif
}

static void record_model(const NJS_MODEL *model, uint8_t mode,
                         enum sa1_header header, const struct sa1_attrs *attrs,
                         uint16_t flags)
{
    struct part *part;
    struct reads reads;
    sa_draw draw = {.payload = SA_NO_PAYLOAD};

    if (!(flags & SA_DRAW_OUT)) {
        port_draws_sent++;
    }
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    if (visible_only && (flags & SA_DRAW_OUT)) {
#ifdef SA_3DS
        /* The 3DS backend does not use desktop world.cpp interpolation
         * (draw.thing / draw.nth): skip to_world(), part_drawn(), shape_of(),
         * and nth_of() completely for offscreen culled models on Core 0. */
        if (!capture) {
            return;
        }
#endif
        /* Keep the picture even when every model is out. Keep the hidden
         * call's part matching and naming too, so later visible draws have
         * the same instance/thing/nth. No consumer of this mode needs the
         * hidden call's mesh, materials, shade or palette snapshot. */
        float world[12];
        uint32_t owner, nth;

        to_world(world);
        part = part_drawn(model, world);
        owner = instance();
        if (!part && !nth_of(owner, shape_of(model), &nth)) {
            picture_lost++;
        }
        return;
    }
#ifdef SA_3DS
    uint64_t t0 = CAPTURE_TICK(), t1, t2, t3;
#endif
    struct draw_state state = state_now(header, attrs);
#ifdef SA_3DS
    uint64_t tp = CAPTURE_TICK();
#endif

    if (mode == SA_SHADE_PALETTE) {
#ifdef SA_3DS
        palettes_drawn(state.palette, 0, 0);
        sa3ds_ticks_model_parts[7]++;
#else
        /* specular as model_draw finds it, by the first meshset's material,
         * where the draw reads the palette after its own. without materials
         * to tell, both. unlit offsets are only read by textured unlit
         * materials (scene.cpp: texel_offset). */
        int specular = 1;
        int32_t unlit_points = model->nbPoint;

        if (model->nbMeshset != 0 && model->mats != NULL &&
            model->meshsets != NULL) {
            uint32_t mat_count = materials_named(model);

            if (mat_count != 0) {
                const NJS_MATERIAL *first =
                    &model->mats[model->meshsets->type_matId & MATERIAL_ID];

                specular = !(flags_as_drawn(attrs, first->attrflags) &
                             NJD_FLAG_IGNORE_SPECULAR) &&
                           first->specular.color != 0;
                unlit_points = 0;
                for (uint32_t mi = 0; mi < mat_count; mi++) {
                    Uint32 mf = flags_as_drawn(attrs, model->mats[mi].attrflags);

                    if ((mf & (NJD_FLAG_IGNORE_LIGHT | NJD_FLAG_USE_TEXTURE)) ==
                        (NJD_FLAG_IGNORE_LIGHT | NJD_FLAG_USE_TEXTURE)) {
                        unlit_points = model->nbPoint;
                        break;
                    }
                }
            }
        }
        palettes_drawn(state.palette, unlit_points, specular);
#endif
    }
#ifdef SA_3DS
    uint64_t tw = CAPTURE_TICK();
    sa3ds_ticks_model_parts[4] += tp - t0;
    sa3ds_ticks_model_parts[5] += tw - tp;
    sa3ds_ticks_model_parts[6]++;
#endif
    to_world(draw.object_to_world);
#ifdef SA_3DS
    t1 = CAPTURE_TICK();
    sa3ds_ticks_model_parts[0] += t1 - t0;
#endif
    part = part_drawn(model, draw.object_to_world);
#ifdef SA_3DS
    t2 = CAPTURE_TICK();
    sa3ds_ticks_model_parts[1] += t2 - t1;
    /* Fast static-part bypass for world_land_draw: pinned part->reads.mesh and
     * part->reads.list skip mesh_of(), materials_named(), matlist_memos, and
     * shade_of() on unchanged stage geometry (re-validating every 64 frames). */
    int part_fast_hit = 0;
    uint32_t part_alpha_bits = 0;
    if (part != NULL && mode == SA_SHADE_PALETTE &&
        model->mats != NULL && part->fast_mesh_ok && part->fast_list_ok &&
        (((picture_number + (uint32_t)(part - parts)) & 63U) != 0) &&
        part->fast_nb_point == (uint32_t)model->nbPoint &&
        part->fast_nb_meshset == model->nbMeshset &&
        part->fast_has_normals == (model->normals != NULL ? 1U : 0U) &&
        part->fast_tex_gen == matlist_tex_gen &&
        part->fast_texlist == state.texlist &&
        part->fast_mats == model->mats &&
        (memcpy(&part_alpha_bits, &state.material.a, 4), part->fast_alpha_bits == part_alpha_bits) &&
        memcmp(&part->fast_attrs, attrs, sizeof *attrs) == 0 &&
        memcmp(&model->center, part->fast_center, 16) == 0) {
        const uint32_t *mw = (const uint32_t *)model->mats;
        const uint32_t nw = (uint32_t)part->fast_mat_count * (sizeof(NJS_MATERIAL) / 4);
        uint32_t mh = 2166136261U;

        for (uint32_t wi = 0; wi < nw; wi++) {
            mh = (mh ^ mw[wi]) * 16777619U;
        }
        if (mh == part->fast_mats_hash &&
            part->fast_mesh_slot < TABLE_SLOTS &&
            meshes.keys[part->fast_mesh_slot] == part->reads.mesh &&
            part->fast_list_slot < TABLE_SLOTS &&
            lists.keys[part->fast_list_slot] == part->reads.list) {
            uint32_t ms = part->fast_mesh_slot;
            uint32_t ls = part->fast_list_slot;

            if (meshes.used[ms] != picture_number) {
                meshes.used[ms] = picture_number;
                meshes.again[ms] = 1;
            }
            if (lists.used[ls] != picture_number) {
                lists.used[ls] = picture_number;
                lists.again[ls] = 1;
            }
            draw.mesh = meshes.ids[ms];
            draw.materials = lists.ids[ls];
            reads.mesh = part->reads.mesh;
            reads.list = part->reads.list;
            draw.tint = argb_cached(&state.material);
            /* Reuse shade within one land task run when palette/isp/tsp/light match. */
            static uint32_t ls_run = UINT32_MAX, ls_isp, ls_tsp, ls_id;
            static uint8_t ls_pal;
            static float ls_light[3];

            if (ls_run == task_runs && ls_pal == state.palette &&
                ls_isp == state.isp && ls_tsp == state.tsp &&
                ls_light[0] == sa1_live_light.x &&
                ls_light[1] == sa1_live_light.y &&
                ls_light[2] == sa1_live_light.z) {
                draw.shade = ls_id;
            } else {
                const float *v = _nj_view_matrix_;
                const float lx = sa1_live_light.x, ly = sa1_live_light.y, lz = sa1_live_light.z;
                sa_shade sh = {.mode = SA_SHADE_PALETTE};

                for (int j = 0; j < 3; j++) {
                    sh.light[j] = v[4 * j] * lx + v[4 * j + 1] * ly + v[4 * j + 2] * lz;
                }
                sh.palette = state.palette;
                sh.depth = (uint8_t)((state.isp & ISP_DEPTH) >> ISP_DEPTH_SHIFT);
                sh.fog = (uint8_t)((state.tsp & TSP_FOG) >> TSP_FOG_SHIFT);
                sh.flags = state.isp & ISP_Z_WRITE_DISABLE ? SA_SHADE_NO_DEPTH_WRITE : 0;
                draw.shade = shade_of(sh);
                ls_run = task_runs;
                ls_pal = state.palette;
                ls_isp = state.isp;
                ls_tsp = state.tsp;
                ls_light[0] = lx;
                ls_light[1] = ly;
                ls_light[2] = lz;
                ls_id = draw.shade;
            }
            part_fast_hit = 1;
        }
    }
    if (!part_fast_hit)
#endif
    if (!model_draw(model, mode, &state, &draw, &reads)) {
        picture_lost++;
        return;
    }
#ifdef SA_3DS
    else if (part != NULL && mode == SA_SHADE_PALETTE &&
             model->mats != NULL) {
        uint32_t memo = mesh_memo_slot(model);
        uint32_t mc = materials_named(model);

        if (mesh_memos[memo].model == model && !mesh_memos[memo].moved &&
            mesh_memos[memo].stable >= 2 && mc > 0 && mc <= 32 &&
            reads.mesh == part->reads.mesh && reads.list == part->reads.list) {
            uint32_t mslot = table_find(&meshes, reads.mesh);
            uint32_t lslot = table_find(&lists, reads.list);

            if (meshes.keys[mslot] == reads.mesh && lists.keys[lslot] == reads.list) {
                const uint32_t *mw = (const uint32_t *)model->mats;
                const uint32_t nw = mc * (sizeof(NJS_MATERIAL) / 4);
                uint32_t mh = 2166136261U;

                for (uint32_t wi = 0; wi < nw; wi++) {
                    mh = (mh ^ mw[wi]) * 16777619U;
                }
                part->fast_mesh_slot = mslot;
                part->fast_list_slot = lslot;
                part->fast_nb_point = (uint32_t)model->nbPoint;
                part->fast_nb_meshset = model->nbMeshset;
                part->fast_has_normals = model->normals != NULL ? 1U : 0U;
                part->fast_mat_count = (uint16_t)mc;
                part->fast_tex_gen = matlist_tex_gen;
                part->fast_texlist = state.texlist;
                part->fast_mats = model->mats;
                part->fast_mats_hash = mh;
                memcpy(&part->fast_alpha_bits, &state.material.a, 4);
                part->fast_attrs = *attrs;
                memcpy(part->fast_center, &model->center, 16);
                part->fast_mesh_ok = 1;
                part->fast_list_ok = 1;
            }
        }
    }
    t3 = CAPTURE_TICK();
    sa3ds_ticks_model_parts[2] += t3 - t2;
#endif
    draw.flags = flags;
    /* the task is born to a reader by its first draw, a part's too */
    draw.instance = instance();
    /* a part's draw takes the part's own instance, which names it whole. any
     * other draw is its drawer's nth of the model's shape */
    if (part) {
        draw.instance = part->instance;
    } else {
#ifdef SA_3DS
        /* The 3DS backend never reads draw.thing or draw.nth (only desktop
         * world.cpp interpolation does); skip shape_of() hashing and nth_of()
         * probing on every non-part draw on Core 0 unless writing a capture. */
        if (!capture) {
            draw.thing = 0;
            draw.nth = 0;
        } else {
            uint64_t shaping = CAPTURE_TICK();

            draw.thing = shape_of(model);
            sa3ds_ticks_model_parts[3] += CAPTURE_TICK() - shaping;
            if (!nth_of(draw.instance, draw.thing, &draw.nth)) {
                picture_lost++;
                return;
            }
        }
#else
        draw.thing = shape_of(model);
        if (!nth_of(draw.instance, draw.thing, &draw.nth)) {
            picture_lost++;
            return;
        }
#endif
    }
    draw.view = view_id(1);
    if (draw.view == 0) {
        picture_lost++;
        return;
    }
    if (part && !part->in_picture) {
        part->in_picture = 1;
        part->drawn = reads;
        parts_drawn[parts_drawn_count++] = (uint32_t)(part - parts);
    }
    emit(SA_REC_DRAW, &draw, sizeof draw, NULL, 0);
    picture_draws++;
}

/* a place as Ninja's rows hold one. a point goes as p * M. rows 0 to 2 are the
 * axes, and row 3 is the origin. each move goes ahead of M, as Ninja's
 * njTranslate, njRotateX to Z and njScale make theirs */
struct place {
    double m[4][3];
};
/* the place that moves nothing */
static const struct place origin = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};

static void place_translate(struct place *place, const Float *at)
{
    for (int j = 0; j < 3; j++) {
        place->m[3][j] += at[0] * place->m[0][j] + at[1] * place->m[1][j] +
                          at[2] * place->m[2][j];
    }
}

/* turn about axis by angle. sa_fsca gives turn the sine, then the cosine */
static void place_turn(struct place *place, int axis, Angle angle)
{
    int a = (axis + 1) % 3;
    int b = (axis + 2) % 3;
    float turn[2];

    sa_fsca((uint32_t)angle, turn);
    for (int j = 0; j < 3; j++) {
        double first = place->m[a][j];
        double second = place->m[b][j];

        place->m[a][j] = turn[1] * first + turn[0] * second;
        place->m[b][j] = turn[1] * second - turn[0] * first;
    }
}

/* njRotateXYZ's turn, or njRotateZXY's */
static void place_rotate(struct place *place, const Angle *ang, int zxy)
{
    static const int orders[2][3] = {{2, 1, 0}, {1, 0, 2}};

    for (int i = 0; i < 3; i++) {
        place_turn(place, orders[zxy][i], ang[orders[zxy][i]]);
    }
}

static void place_scale(struct place *place, const Float *scale)
{
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            place->m[i][j] *= scale[i];
        }
    }
}

/* give a reader model as a part of the scene, under state, at place. number
 * names the part in the scene. a part the capture can't name, or one past
 * SCENE_PARTS, counts in lost */
static void part_give(const NJS_MODEL *model, const struct draw_state *state,
                      const struct place *place, uint32_t number,
                      uint16_t flags, uint32_t *lost)
{
    struct part *part = &parts[part_count];
    uint32_t home = part_home(model);
    struct reads reads;
    sa_draw draw = {.payload = SA_NO_PAYLOAD,
                    .flags = flags,
                    .instance = SA_INSTANCE_SCENE | number};

    if (part_count == SCENE_PARTS ||
        !model_draw(model, SA_SHADE_PALETTE, state, &draw, &reads)) {
        static int told;

        if (part_count == SCENE_PARTS && !told) {
            told = 1;
            fprintf(stderr, "sa1: the act's scene is full at %u parts: "
                            "SCENE_PARTS needs more room\n", SCENE_PARTS);
        }
        (*lost)++;
        return;
    }
    for (int j = 0; j < 3; j++) {
        for (int k = 0; k < 4; k++) {
            draw.object_to_world[4 * j + k] = (float)place->m[k][j];
        }
    }
    uint8_t unique = 1;

    for (uint32_t at = part_heads[home]; at != 0; at = parts[at - 1].next) {
        if (parts[at - 1].model == model) {
            parts[at - 1].unique_model = 0;
            unique = 0;
        }
    }
    *part = (struct part){.model = model,
                          .instance = draw.instance,
                          .next = part_heads[home],
                          .unique_model = unique};
    memcpy(part->world, draw.object_to_world, sizeof part->world);
    part->reads.mesh = table_hold(&meshes, reads.mesh);
    part->reads.list = table_hold(&lists, reads.list);
    exact_add(part_count);
    part_heads[home] = ++part_count;
    parts_most = part_count > parts_most ? part_count : parts_most;
    emit(SA_REC_DRAW, &draw, sizeof draw, NULL, 0);
}

/* a motion at a frame, as src/draw/action.c's draw_motion walks it. a keyed
 * node's record is count key pointers, one for each factor, then each one's
 * count of keys. type says which of position, angle and scale the factors are.
 * node is the node whose record comes next */
struct pose {
    const uint32_t *records;
    uint32_t count, type, node;
    float frame;
    int zxy; /* the root's order of turns, which every keyed node takes */
};

/* put a factor's three values at the pose's frame in out, as action.c's
 * action_find_key and action_sample_vector do. the last key at or before the
 * frame blends toward the next. after the last key, the next is the first. it
 * returns 1, or 0 where the node has no key of the factor. a key is its frame,
 * then three words */
static int pose_sample(const struct pose *pose, uint32_t factor, int angles,
                       double out[3])
{
    const uint32_t *record = pose->records + 2 * pose->count * pose->node;
    const uint32_t *keys = native_widen(record[factor]);
    uint32_t count = record[pose->count + factor];
    uint32_t low = 0;
    uint32_t high = count;
    double weight;
    int32_t span;

    if (!keys || count == 0) {
        return 0;
    }
    while (high - low - 1 > 0) {
        uint32_t middle = (high + low) >> 1;

        if ((uint32_t)(int32_t)pose->frame >= keys[4 * middle]) {
            low = middle;
        } else {
            high = middle;
        }
    }
    const uint32_t *key = &keys[4 * low];
    const uint32_t *next = low + 1 < count ? key + 4 : keys;

    weight = (double)pose->frame - (double)(int32_t)key[0];
    span = (int32_t)(next[0] - key[0]);
    if (span > 0) {
        weight /= span;
    }
    for (int i = 0; i < 3; i++) {
        float from, to;

        if (angles) {
            from = (float)(int32_t)key[1 + i];
            to = (float)(int32_t)next[1 + i];
        } else {
            memcpy(&from, &key[1 + i], sizeof from);
            memcpy(&to, &next[1 + i], sizeof to);
        }
        out[i] = from * (1.0 - weight) + to * weight;
    }
    return 1;
}

/* give each model of object's tree as a moving part of the scene. a part
 * stands where pose places its node under parent, as action.c's
 * action_draw_motion_tree does. a node under NJD_EVAL_SKIP takes its own
 * position, angles and scale, and its own order of turns. any other takes each
 * from its keys, or its own where it has none, and the root's order */
static void parts_of_tree(const NJS_OBJECT *object, struct pose *pose,
                          const struct place *parent,
                          const struct draw_state *state, uint32_t *number,
                          uint32_t *lost)
{
    for (; object; object = object->sibling) {
        struct place place = *parent;
        uint32_t flags = object->evalflags;
        int keyed = !(flags & NJD_EVAL_SKIP) && pose->count != 0;
        uint32_t factor = 0;
        double value[3];
        Float at[3];
        Angle ang[3];

        memcpy(at, object->pos, sizeof at);
        if (keyed && (pose->type & NJD_MTYPE_POS_0) &&
            pose_sample(pose, factor++, 0, value)) {
            for (int i = 0; i < 3; i++) {
                at[i] = (Float)value[i];
            }
        }
        place_translate(&place, at);
        memcpy(ang, object->ang, sizeof ang);
        if (keyed && (pose->type & NJD_MTYPE_ANG_1) &&
            pose_sample(pose, factor++, 1, value)) {
            for (int i = 0; i < 3; i++) {
                ang[i] = (Angle)(float)value[i];
            }
        }
        place_rotate(&place, ang,
                     flags & NJD_EVAL_SKIP ? (flags & NJD_EVAL_ZXY_ANG) != 0
                                           : pose->zxy);
        memcpy(at, object->scl, sizeof at);
        if (keyed && (pose->type & NJD_MTYPE_SCL_2) &&
            pose_sample(pose, factor, 0, value)) {
            for (int i = 0; i < 3; i++) {
                at[i] = (Float)value[i];
            }
        }
        place_scale(&place, at);
        pose->node += keyed;
        if (object->model && !(flags & NJD_EVAL_HIDE)) {
            part_give(object->model, state, &place, (*number)++, SA_DRAW_MOVING,
                      lost);
        }
        parts_of_tree(object->child, pose, &place, state, number, lost);
    }
}

/* card.c's sources_file, as far as the scene's lights read it, laid out as a
 * sources file holds it. the act's sources come first, then its light's turn,
 * color and strengths */
struct act_lights {
    struct {
        int32_t used;
        float pos[3];
        float range, rate;
        float color[3];
        float touch_pos[3];
    } sources[SA_LIGHTING_SOURCES];
    int32_t ry, rz;
    float color[3];
    float specular, diffuse, ambient;
};
_Static_assert(offsetof(struct act_lights, ry) == 0x5a0,
               "the turn starts 0x5a0 into a sources file");

/* give the scene's lights, as sa_sa1.h says: the act's light and the sources
 * its file marks used. light_load_act filled them before the land's task took
 * the land. the light shines straight down, turned as light_load_act turns
 * it */
static void scene_lighting(void)
{
    const struct act_lights *act =
        (const struct act_lights *)statics[ACT_LIGHTS];
    struct place turn = origin;
    sa_lighting lighting = {.count = 0};

    place_turn(&turn, 1, act->ry);
    place_turn(&turn, 2, act->rz);
    for (int j = 0; j < 3; j++) {
        lighting.direction[j] = (float)-turn.m[1][j];
        lighting.color[j] = act->color[j];
    }
    lighting.specular = act->specular;
    lighting.diffuse = act->diffuse;
    lighting.ambient = act->ambient;
    for (int i = 0; i < SA_LIGHTING_SOURCES; i++) {
        sa_light_source *source = &lighting.source[lighting.count];

        if (!act->sources[i].used) {
            continue;
        }
        memcpy(source->point, act->sources[i].pos, sizeof source->point);
        source->range = act->sources[i].range;
        memcpy(source->color, act->sources[i].color, sizeof source->color);
        source->rate = act->sources[i].rate;
        lighting.count++;
    }
    emit(SA_CAP_SCENE_LIGHTING, &lighting, sizeof lighting, NULL, 0);
}

/* whether the run's pictures are recorded now: a window's are, and a
 * capture's while its stage plays */
static int recorded(void)
{
    return native_picture_sink ||
           (capture && stage_current == native_target_stage);
}

/* the land's task took land, its act's land, as its step is about to draw it.
 * name is the game's name for the act, and gray the gray of its constant
 * material. the adapter gives the land whole as the act's scene, its lights
 * first. each entry the task may draw is a part, numbered by its place in the
 * table. the moving parts' models follow, numbered on in the order the task
 * draws them. each takes world_land_run's constant material and palette, and
 * the texlist world_land_draw_visible sets or a moving part's own. the rest of
 * its state is as the call finds it. recording changes only at a picture's
 * end, so the scene asks recorded() itself */
void native_land_loaded(const struct land_table *land, unsigned int name,
                        float gray)
{
    struct sa1_attrs attrs;
    struct draw_state state;
    sa_scene scene = {.scene = name};
    sa_cap_scene_end end = {.scene = name};
    uint32_t number = (uint32_t)land->count;

    if (scene_stays || !recorded()) {
        return;
    }
    attrs = sa1_attrs_now();
    state = state_now(SA1_CONTEXT, &attrs);
    emit(SA_CAP_SCENE, &scene, sizeof scene, NULL, 0);
    scene_stays = 1;
    scene_name = name;
    scene_task = sa1_step_task;
    scene_lighting();
    state.material = (NJS_ARGB){0.0F, gray, gray, gray};
    state.palette = 0;
    if (land->flags & (LAND_TEXLIST | LAND_PVM)) {
        state.texlist = land->texlist;
    }
    for (int i = 0; i < land->count; i++) {
        const struct land_entry *entry = &land->entries[i];
        const NJS_OBJECT *object = entry->object;
        struct place place = origin;

        if (!(entry->flags & LAND_DRAWN) || !object || !object->model) {
            continue;
        }
        place_translate(&place, object->pos);
        place_rotate(&place, object->ang, 0);
        part_give(object->model, &state, &place, (uint32_t)i, 0, &end.lost);
    }
    for (int i = 0; (land->flags & LAND_MOTIONS) && i < land->motion_count;
         i++) {
        const struct land_motion *moving = &land->motions[i];
        const NJS_OBJECT *object = land->flags & LAND_FILE
                                       ? moving->object
                                       : moving->play.action->object;
        const NJS_MOTION *motion = land->flags & LAND_FILE
                                       ? moving->play.motion
                                       : moving->play.action->motion;
        struct pose pose = {.frame = moving->frame,
                            .zxy = (object->evalflags & NJD_EVAL_ZXY_ANG) != 0};

        /* at a frame at or past the motion's last, the game's motion draws
         * nothing. here its part takes no key, and stands as its nodes do */
        if (motion && moving->frame < (float)(int32_t)motion->nbFrame) {
            pose.records = motion->mdata;
            pose.count = motion->inp_fn & ~(uint32_t)NJD_MTYPE_MASK;
            pose.type = motion->type;
        }
        state.texlist = moving->texlist;
        parts_of_tree(object, &pose, &origin, &state, &number, &end.lost);
    }
    end.parts = part_count;
    emit(SA_CAP_SCENE_END, &end, sizeof end, NULL, 0);
}

/* the land's task lets its land go. the scene ends, and what its parts read
 * may be forgotten as any name is */
void native_land_released(void)
{
    sa_scene ended = {.scene = scene_name};

    if (!scene_stays) {
        return;
    }
    emit(SA_CAP_SCENE_ENDED, &ended, sizeof ended, NULL, 0);
    scene_stays = 0;
    scene_task = NULL;
    part_count = 0;
    parts_drawn_count = 0;
    memset(part_heads, 0, sizeof part_heads);
    memset(exact_heads, 0, sizeof exact_heads);
    memset(meshes.holds, 0, sizeof meshes.holds);
    memset(lists.holds, 0, sizeof lists.holds);
    if (own_snapshots) {
        own_snapshots_clear();
    }
}

/* Ninja's attributes of a sprite, NJD_SPRITE_ANGLE to NJD_SPRITE_ALPHA, each
 * the bit of the SA_SPRITE_ flag of its name */
#define SPRITE_ATTRS                                                           \
    (NJD_SPRITE_ANGLE | NJD_SPRITE_COLOR | NJD_SPRITE_HFLIP |                  \
     NJD_SPRITE_VFLIP | NJD_SPRITE_SCALE | NJD_SPRITE_ALPHA)

/* the pivot the game's 2D draws squeeze about, src/system/port.h's: away
 * from the middle, the draw is one of the HUD's, pinned to an edge */
extern float port_wide_anchor;

static void record_sprite(const NJS_SPRITE *sprite, int entry, uint32_t attr,
                          float y_scale, float bias, int screen);

void sa1_record_sprite(const NJS_SPRITE *sprite, int entry, uint32_t attr,
                       float y_scale, float bias, int screen)
{
#ifdef SA_3DS
    uint64_t began = CAPTURE_TICK();

    record_sprite(sprite, entry, attr, y_scale, bias, screen);
    sa3ds_ticks_capture[2] += CAPTURE_TICK() - began;
#else
    record_sprite(sprite, entry, attr, y_scale, bias, screen);
#endif
}

static void record_sprite(const NJS_SPRITE *sprite, int entry, uint32_t attr,
                          float y_scale, float bias, int screen)
{
    static const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const NJS_TEXANIM *frame;
    const NJS_ARGB *c = &_nj_constant_material_;
    uint32_t isp, tsp;
    sa_sprite out = {0};

    port_draws_sent++;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    out.view = view_id(!screen);
    if (out.view == 0) {
        picture_lost++;
        return;
    }
    frame = &sprite->tanim[entry];
    if (screen) {
        memcpy(out.object_to_world, identity, sizeof identity);
        /* where the 2D draws squeeze, x squeezes after the turn, about
         * port_wide_x's pivot, as the Dreamcast's sprite_send_2d does */
        if (port_wide_squeezes()) {
            out.object_to_world[0] = port_draw_aspect;
            out.object_to_world[3] = port_wide_x(0.0F);
        }
    } else {
        to_world(out.object_to_world);
    }
    header_words(SA1_CONTEXT, &isp, &tsp);
    out.texture = texture_of(sprite->tlist, (uint32_t)(int32_t)frame->texid);
    out.instance = instance();
    out.at[0] = sprite->p.x;
    out.at[1] = sprite->p.y;
    /* a sprite on the screen takes its depth from the bias, and no z */
    out.at[2] = screen ? 0.0F : sprite->p.z;
    out.scale[0] = sprite->sx;
    out.scale[1] = y_scale;
    out.corner[0][0] = (float)-frame->cx;
    out.corner[0][1] = (float)-frame->cy;
    out.corner[1][0] = (float)(frame->sx - frame->cx);
    out.corner[1][1] = (float)(frame->sy - frame->cy);
    out.uv[0][0] = (float)((double)frame->u1 / 256.0);
    out.uv[0][1] = (float)((double)frame->v1 / 256.0);
    out.uv[1][0] = (float)((double)frame->u2 / 256.0);
    out.uv[1][1] = (float)((double)frame->v2 / 256.0);
    out.angle = (float)((double)((uint32_t)sprite->ang & 0xffff) *
                        (2 * M_PI / 65536.0));
    out.bias = bias;
    out.color = argb(c->a, c->r, c->g, c->b);
    out.flags =
        (uint8_t)((attr & SPRITE_ATTRS) | (screen ? SA_SPRITE_SCREEN : 0) |
                  (screen && port_wide_anchor != 0.0F ? SA_SPRITE_HUD : 0));
    out.depth = (uint8_t)((isp & ISP_DEPTH) >> ISP_DEPTH_SHIFT);
    out.fog = (uint8_t)((tsp & TSP_FOG) >> TSP_FOG_SHIFT);
    out.src = (uint8_t)((tsp & TSP_SRC) >> TSP_SRC_SHIFT);
    out.dst = (uint8_t)((tsp & TSP_DST) >> TSP_DST_SHIFT);
    out.filter = filter_of(tsp);
    emit(SA_CAP_SPRITE, &out, sizeof out, NULL, 0);
    picture_draws++;
}

/* a texture by its global index, as Ninja's texture memory finds it. the
 * current list's entry comes first. else it is the texture keyed by the
 * record Ninja's draw takes, where the table holds it. E-101 mkII's jets draw a
 * texture their list doesn't hold. it returns SA_CAP_NONE for none */
static uint32_t texture_global(uint32_t global_index)
{
    const NJS_TEXLIST *list = _nj_current_texlist;
    const NJS_TEXMEMLIST *held;
    Sint32 record;
    uint64_t key;
    uint32_t slot;

    for (uint32_t i = 0; list && i < list->nbTexture; i++) {
        const NJS_TEXMEMLIST *memory = native_widen(list->textures[i].texaddr);

        if (memory && memory->globalIndex == global_index) {
            return texture_of(list, i);
        }
    }
    /* the shim's search, as njSetkmTextureNumG calls it, gives record 0 for
     * an index no record holds. record 0 is no texture's */
    record = njSearchTexList(_nj_texmemlist, _nj_texmemsize, global_index);
    if (record <= 0) {
        return SA_CAP_NONE;
    }
    held = &_nj_texmemlist[record];
    key = (uint64_t)(uintptr_t)held << 32 | held->globalIndex;
    slot = table_find(&textures, key);
    if (textures.keys[slot] != key) {
        return SA_CAP_NONE;
    }
    textures.used[slot] = picture_number;
    return textures.ids[slot];
}

/* the current texture, which Ninja's triangles take by global index */
static uint32_t current_texture(void)
{
    return texture_global(_nj_current_texture);
}

/* how triangles' pixels meet the picture: the depth test, fog, blend and
 * filter. they come from the header words in the context */
static void triangles_header(sa_triangles *out)
{
    uint32_t isp, tsp;

    header_words(SA1_CONTEXT, &isp, &tsp);
    out->depth = (uint8_t)((isp & ISP_DEPTH) >> ISP_DEPTH_SHIFT);
    out->fog = (uint8_t)((tsp & TSP_FOG) >> TSP_FOG_SHIFT);
    out->src = (uint8_t)((tsp & TSP_SRC) >> TSP_SRC_SHIFT);
    out->dst = (uint8_t)((tsp & TSP_DST) >> TSP_DST_SHIFT);
    out->filter = filter_of(tsp);
}

/* how many of left triangles or lines of form the next record takes. it takes
 * all where their points fit a record, else the most that fit. a strip split
 * across records takes an even count, as sa_capture.h says */
static uint32_t triangles_part(uint8_t form, uint32_t left)
{
    uint32_t most = (uint32_t)SA_CAP_POINTS_MOST;

    if (sa_triangles_points(form, left) <= most) {
        return left;
    }
    return form == SA_TRIANGLES_LIST    ? most / 3
           : form == SA_TRIANGLES_FAN   ? (most - 1) / 2
           : form == SA_TRIANGLES_LINES ? most / 2
                                        : (most - 2) & ~1U;
}

/* put out's triangles or lines over points into SA_CAP_TRIANGLES records, as
 * many as they need, in order. each record is out but for its count. a strip's
 * next record opens with the two points the one before closed with. a fan's
 * next opens with the fan's first point, written into points just ahead of the
 * record's own. points is the caller's scratch, and the point that write
 * replaces has gone already */
static void triangles_emit(sa_triangles *out, sa_point *points)
{
    /* the points a triangle or a line takes past the one before it */
    uint32_t step = out->form == SA_TRIANGLES_LIST    ? 3
                    : out->form == SA_TRIANGLES_STRIP ? 1
                                                      : 2;
    uint32_t count = out->count;
    uint32_t first = 0;

    do {
        uint32_t part = triangles_part(out->form, count - first);
        sa_point *from = points + step * first;

        if (out->form == SA_TRIANGLES_FAN && first != 0) {
            *from = points[0];
        }
        out->count = (uint16_t)part;
        emit(SA_CAP_TRIANGLES, out, sizeof *out, from,
             sa_triangles_points(out->form, part) * (uint32_t)sizeof *from);
        picture_draws++;
        first += part;
    } while (first < count);
}

static void record_triangles(const NJS_POINT3COL *p, int count, uint32_t attr);

void sa1_record_triangles(const NJS_POINT3COL *p, int count, uint32_t attr)
{
#ifdef SA_3DS
    uint64_t began = CAPTURE_TICK();

    record_triangles(p, count, attr);
    sa3ds_ticks_capture[3] += CAPTURE_TICK() - began;
#else
    record_triangles(p, count, attr);
#endif
}

static void record_triangles(const NJS_POINT3COL *p, int count, uint32_t attr)
{
    static sa_point points[1 << 12];
    int form = attr & NJD_DRAW_CONNECTED ? SA_TRIANGLES_STRIP
               : attr & NJD_DRAW_FAN     ? SA_TRIANGLES_FAN
                                         : SA_TRIANGLES_LIST;
    int total = form == SA_TRIANGLES_STRIP ? count + 2
                : form == SA_TRIANGLES_FAN ? 2 * count + 1
                                           : 3 * count;
    int textured = (attr & NJD_USE_TEXTURE) != 0;
    sa_triangles out = {0};

    port_draws_sent++;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    if (!(attr & NJD_FILL) || count < 0 ||
        total > (int)(sizeof points / sizeof points[0])) {
        picture_lost++;
        return;
    }
    out.view = view_id(1);
    if (out.view == 0) {
        picture_lost++;
        return;
    }
    to_world(out.object_to_world);
    out.texture = textured ? current_texture() : SA_CAP_NONE;
    out.instance = instance();
    out.count = (uint16_t)count;
    out.form = (uint8_t)form;
    out.flags = (uint8_t)((textured ? SA_TRIANGLES_TEXTURE : 0) |
                          (attr & NJD_TRANSPARENT ? SA_TRIANGLES_BLEND : 0));
    triangles_header(&out);
    for (int i = 0; i < total; i++) {
        memcpy(points[i].at, &p->p[i], sizeof points[i].at);
        points[i].uv[0] =
            textured ? (float)((double)p->tex[i].tex.u / 256.0) : 0.0F;
        points[i].uv[1] =
            textured ? (float)((double)p->tex[i].tex.v / 256.0) : 0.0F;
        points[i].color = p->col[i].color;
    }
    triangles_emit(&out, points);
}

/* njDrawLine3D's n lines as they leave Kamui's context: each line's two points
 * in the object's space. the backend projects and widens them as Ninja does */
void sa1_record_lines(const NJS_POINT3COL *p, int n, uint32_t attr)
{
    static sa_point points[1 << 12];
    int textured = (attr & NJD_USE_TEXTURE) != 0;
    int step = attr & NJD_DRAW_MASK ? 1 : 2;
    sa_triangles out = {0};

    port_draws_sent++;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    if (n < 1 || 2 * n > (int)(sizeof points / sizeof points[0])) {
        picture_lost++;
        return;
    }
    out.view = view_id(1);
    if (out.view == 0) {
        picture_lost++;
        return;
    }
    to_world(out.object_to_world);
    out.texture = textured ? current_texture() : SA_CAP_NONE;
    out.instance = instance();
    out.count = (uint16_t)n;
    out.form = SA_TRIANGLES_LINES;
    out.flags = (uint8_t)((textured ? SA_TRIANGLES_TEXTURE : 0) |
                          (attr & NJD_TRANSPARENT ? SA_TRIANGLES_BLEND : 0));
    triangles_header(&out);
    for (int k = 0; k < 2 * n; k++) {
        int i = k % 2                 ? (k / 2) * step + 1
                : attr & NJD_DRAW_FAN ? 0
                                      : (k / 2) * step;

        memcpy(points[k].at, &p->p[i], sizeof points[k].at);
        points[k].uv[0] =
            textured ? (float)((double)p->tex[i].tex.u / 256.0) : 0.0F;
        points[k].uv[1] =
            textured ? (float)((double)p->tex[i].tex.v / 256.0) : 0.0F;
        points[k].color = p->col[i].color;
    }
    triangles_emit(&out, points);
}

/* the most corners of a polygon the Dreamcast's layer squeezes,
 * njDrawPolygon2D.c's CORNERS */
#define SQUEEZED_CORNERS 32

/* njDrawPolygon2D's filled polygon, as a strip on the screen of its corners
 * from front and back in turn. x and y are in pixels. z is the depth 1/z
 * stands for: -pri where pri is below -1, and 1 otherwise. an outline is lost.
 * where the 2D draws squeeze, x squeezes as the Dreamcast's layer squeezes it.
 * a polygon of over SQUEEZED_CORNERS corners keeps its x, as does an
 * untextured one covering the screen */
void sa1_record_polygon_2d(const NJS_POINT2COL *p, int n, float pri,
                           uint32_t attr)
{
    static sa_point points[64];
    int textured = (attr & NJD_USE_TEXTURE) != 0;
    int squeeze;
    int front = 0;
    int back = n - 1;
    sa_triangles out = {0};

    port_draws_sent++;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    if (!(attr & NJD_FILL) || n < 3 ||
        n > (int)(sizeof points / sizeof points[0])) {
        picture_lost++;
        return;
    }
    out.view = view_id(0);
    squeeze = n <= SQUEEZED_CORNERS && port_wide_squeezes() &&
              (textured ||
               !port_wide_covers(&p->p->x, n, sizeof *p->p / sizeof(Float)));
    out.object_to_world[0] = out.object_to_world[5] = out.object_to_world[10] =
        1.0F;
    out.texture = textured ? current_texture() : SA_CAP_NONE;
    out.instance = instance();
    out.count = (uint16_t)(n - 2);
    out.form = SA_TRIANGLES_STRIP;
    out.flags =
        (uint8_t)(SA_TRIANGLES_SCREEN | (textured ? SA_TRIANGLES_TEXTURE : 0) |
                  (attr & NJD_TRANSPARENT ? SA_TRIANGLES_BLEND : 0));
    triangles_header(&out);
    for (int k = 0; k < n; k++) {
        int i = k % 2 ? back-- : front++;

        points[k].at[0] = squeeze ? port_wide_x(p->p[i].x) : p->p[i].x;
        points[k].at[1] = p->p[i].y;
        points[k].at[2] = pri < -1.0F ? -pri : 1.0F;
        points[k].uv[0] =
            textured ? (float)((double)p->tex[i].tex.u / 256.0) : 0.0F;
        points[k].uv[1] =
            textured ? (float)((double)p->tex[i].tex.v / 256.0) : 0.0F;
        points[k].color = p->col[i].color;
    }
    triangles_emit(&out, points);
}

/* a texture by its global index, as njDrawTexture names it. texture_global
 * finds it first, else it is named by the index alone */
static uint32_t texture_by_index(uint32_t global_index)
{
    uint32_t id = texture_global(global_index);

    if (id != SA_CAP_NONE) {
        return id;
    }
    if (table_name(&textures, (uint64_t)INDEX_ALONE << 32 | global_index,
                   &id)) {
        sa_cap_texture texture = {.texture = id, .global_index = global_index};

        emit(SA_CAP_TEXTURE, &texture, sizeof texture, NULL, 0);
    }
    return id;
}

/* njDrawTexture's and njDrawPolygon's strip, under the header words the call
 * finds. each vertex is x, y and 1/z, then u and v for a texture's, then the
 * color. it goes as a strip on the screen whose z is the depth 1/z stands for.
 * where the 2D draws squeeze, x squeezes as the Dreamcast's layer squeezes it.
 * an untextured strip that covers the screen keeps its x */
void sa1_record_screen_strip(const void *vertices, int count, int textured,
                             uint32_t global_index, int blend)
{
    static sa_point points[1 << 12];
    const NJS_POLYGON_VTX *first = vertices;
    int squeeze;
    sa_triangles out = {0};

    port_draws_sent++;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    if (count < 3 || count > (int)(sizeof points / sizeof points[0])) {
        picture_lost++;
        return;
    }
    out.view = view_id(0);
    squeeze = port_wide_squeezes() &&
              (textured || !port_wide_covers(&first->x, count,
                                             sizeof *first / sizeof(Float)));
    for (int i = 0; i < count; i++) {
        const NJS_TEXTURE_VTX *t = (const NJS_TEXTURE_VTX *)vertices + i;
        const NJS_POLYGON_VTX *v = (const NJS_POLYGON_VTX *)vertices + i;
        float ooz = textured ? t->z : v->z;

        points[i].at[0] = textured ? t->x : v->x;
        if (squeeze) {
            points[i].at[0] = port_wide_x(points[i].at[0]);
        }
        points[i].at[1] = textured ? t->y : v->y;
        points[i].at[2] = ooz > 0.0F ? (float)(1.0 / (double)ooz) : 1.0F;
        points[i].uv[0] = textured ? t->u : 0.0F;
        points[i].uv[1] = textured ? t->v : 0.0F;
        points[i].color = textured ? t->col : v->col;
    }
    out.object_to_world[0] = out.object_to_world[5] = out.object_to_world[10] =
        1.0F;
    out.texture = textured ? texture_by_index(global_index) : SA_CAP_NONE;
    out.instance = instance();
    out.count = (uint16_t)(count - 2);
    out.form = SA_TRIANGLES_STRIP;
    out.flags =
        (uint8_t)(SA_TRIANGLES_SCREEN | (textured ? SA_TRIANGLES_TEXTURE : 0) |
                  (blend ? SA_TRIANGLES_BLEND : 0));
    triangles_header(&out);
    triangles_emit(&out, points);
}

void sa1_record_band(float x0, float y0, float x1, float y1, uint32_t color)
{
    sa_triangles out = {0};
    sa_point points[4] = {{.at = {x0, y0, 1}, .color = color},
                          {.at = {x0, y1, 1}, .color = color},
                          {.at = {x1, y0, 1}, .color = color},
                          {.at = {x1, y1, 1}, .color = color}};

    port_draws_sent++;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    out.view = view_id(0);
    out.object_to_world[0] = out.object_to_world[5] = out.object_to_world[10] =
        1;
    out.texture = SA_CAP_NONE;
    out.instance = instance();
    out.count = 2;
    out.form = SA_TRIANGLES_STRIP;
    out.flags = SA_TRIANGLES_SCREEN | SA_TRIANGLES_BLEND;
    out.depth = SA_DEPTH_ALWAYS;
    out.fog = SA_FOG_NONE;
    out.src = SA_BLEND_SRC_ALPHA;
    out.dst = SA_BLEND_INV_SRC_ALPHA;
    triangles_emit(&out, points);
}

/* the overlay's text, one square of side pixels for each character from x, y,
 * in color. its glyphs come from font, the texels of Ninja's built-in font as
 * njInitPrint loads them. it lies over all else, as the Dreamcast's print at
 * 1/w 1 lies over what drew before */
void sa1_record_text(const char *text, float x, float y, float side,
                     uint32_t color, const void *font)
{
    /* the font's key: global index -2, which no texture takes. Ninja's -2
     * marks its texture to be set again */
    static const uint64_t font_key = (uint64_t)INDEX_ALONE << 32 | 0xfffffffeU;
    /* CHARACTERS is the most a call records. the rest describe Ninja's font:
     * glyphs to a row, PVR type and layout, and side in texels */
    enum {
        CHARACTERS = 64,
        ROW = 16,
        ARGB1555 = 0,
        TWIDDLED = 1,
        FONT_SIDE = 128
    };
    static sa_point points[6 * CHARACTERS];
    static const int corners[6][2] = {{0, 0}, {0, 1}, {1, 0},
                                      {1, 0}, {0, 1}, {1, 1}};
    int count = (int)strlen(text);
    uint32_t id;
    sa_triangles out = {0};

    port_draws_sent += (uint32_t)count;
    if (!recording) {
        return;
    }
    if (!picture_open) {
        begin_picture();
    }
    out.view = view_id(0);
    if (count > CHARACTERS) {
        picture_lost++;
        count = CHARACTERS;
    }
    if (table_name(&textures, font_key, &id)) {
        sa_cap_texture texture = {.texture = id,
                                  .global_index = (uint32_t)font_key};

        emit(SA_CAP_TEXTURE, &texture, sizeof texture, NULL, 0);
        texels_emit(id, ARGB1555, TWIDDLED, FONT_SIDE, FONT_SIDE, font);
    }
    for (int i = 0; i < count; i++) {
        uint8_t glyph = (uint8_t)text[i];

        for (int k = 0; k < 6; k++) {
            sa_point *p = &points[6 * i + k];

            p->at[0] = x + side * (float)(i + corners[k][0]);
            p->at[1] = y + side * (float)corners[k][1];
            p->at[2] = 1.0F;
            p->uv[0] = (float)(glyph % ROW + corners[k][0]) / ROW;
            p->uv[1] = (float)(glyph / ROW + corners[k][1]) / ROW;
            p->color = color;
        }
    }
    out.object_to_world[0] = out.object_to_world[5] = out.object_to_world[10] =
        1.0F;
    out.texture = id;
    out.instance = instance();
    out.count = (uint16_t)(2 * count);
    out.form = SA_TRIANGLES_LIST;
    out.flags = SA_TRIANGLES_SCREEN | SA_TRIANGLES_TEXTURE | SA_TRIANGLES_BLEND;
    out.depth = SA_DEPTH_ALWAYS;
    out.fog = SA_FOG_NONE;
    out.src = SA_BLEND_SRC_ALPHA;
    out.dst = SA_BLEND_INV_SRC_ALPHA;
    out.filter = SA_FILTER_POINT;
    triangles_emit(&out, points);
}

/* forget the open picture's draws, and keep what they named, which the next
 * picture's records carry */
static void sa1_picture_drop(void)
{
    size_t kept = 0;

    if (!picture_open) {
        return;
    }
    int in_scene = 0;

    for (size_t at = 0; at + sizeof(sa_record_head) <= records_used;) {
        sa_record_head head;

        memcpy(&head, records + at, sizeof head);
        /* a scene given while the picture was open stays, its parts too */
        in_scene = head.kind == SA_CAP_SCENE       ? 1
                   : head.kind == SA_CAP_SCENE_END ? 0
                                                   : in_scene;
        if (in_scene ||
            (head.kind != SA_CAP_PICTURE && head.kind != SA_REC_VIEW &&
             head.kind != SA_REC_DRAW && head.kind != SA_CAP_SPRITE &&
             head.kind != SA_CAP_TRIANGLES)) {
            memmove(records + kept, records + at, head.size);
            kept += head.size;
        }
        at += head.size;
    }
    records_used = kept;
    picture_open = 0;
    last_tick = tick_before;
    parts_settle(0);
}

void __real_frame_wait(void);
int32_t __real_kmRender(void);
int sa1_frame_shown;

/* the picture ends as frame_wait begins, with the overlay over it. the next
 * picture begins with its first draw. a frame draw_off holds back, as on a
 * skip or a load, is dropped. so is a split frame's second picture that
 * present.c dropped. on the Dreamcast, frame_wait's reset of Kamui's lists
 * drops both, and the picture before stays. the Dreamcast draws the overlay in
 * frame_wait's frame end, after the wait. the PC's picture doesn't wait. until
 * frame_wait returns, sa1_frame_shown is TRUE and the overlay draws nothing */
void __wrap_frame_wait(void)
{
    extern int frame_interval;

    /* the frame's vsyncs as the game set them, not as they passed: a script
     * of keys that plays by them reaches the same frames however late each
     * ran (native.h). a skip's interval of 0 adds none */
    if (frame_interval > 0) {
        native_frame_vsyncs += (unsigned long)frame_interval;
    }
    if (draw_off == TRUE || (split_shown && present_shown(0) != SHOWN_BOTH)) {
        sa1_picture_drop();
    } else {
        overlay_draw();
        sa1_picture_end();
    }
    split_shown = 0;
    sa1_frame_shown = 1;
    __real_frame_wait();
    sa1_frame_shown = 0;
}

/* a split frame's first picture is over as its render begins, in
 * present_step. frame_wait's render finds no picture open */
int32_t __wrap_kmRender(void)
{
    if (picture_open) {
        sa1_picture_end();
        split_shown = 1;
    }
    return __real_kmRender();
}

void sa1_picture_end(void)
{
    if (picture_open) {
        sa_cap_end end = {.picture = picture_number,
                          .draws = picture_draws,
                          .lost = picture_lost};

        picture_view_settle();
        picture_back_settle();
        emit(SA_CAP_END, &end, sizeof end, NULL, 0);
        picture_number++;
        picture_open = 0;
        parts_settle(1);
        if (picture_number % AGE_EVERY == 0) {
            table_age(&meshes, MESH_KEEP);
            table_age(&lists, MESH_KEEP);
            table_age(&materials, MESH_KEEP);
            table_age(&shades, MESH_KEEP);
        }
#ifdef SA_3DS
        else if (sa3ds_mesh_once_keep > 0 && picture_number % MESH_ONCE_EVERY == 0) {
            table_age_once(&meshes, (uint32_t)sa3ds_mesh_once_keep);
        }
#endif
    }
    if (capture && records_used) {
        fwrite(records, 1, records_used, capture);
        fflush(capture);
    }
    if (native_picture_swap && records_used) {
        native_picture_swap(&records, &records_room, records_used);
    } else if (native_picture_sink && records_used) {
        native_picture_sink(records, records_used);
    }
    records_used = 0;
#ifdef SA_3DS
    if (records_room > (512U << 10)) {
        uint8_t *tight = realloc(records, 256U << 10);

        if (tight != NULL) {
            records = tight;
            records_room = 256U << 10;
        }
    }
#endif
    recording = recorded();
}

/* report the most names each table held in the run, against a quarter of its
 * slots. past that, a tidy forgets all but the names the act's scene reads. it
 * also reports how many versions of the palettes it gave */
void sa1_names_report(void)
{
    static const struct {
        const char *name;
        const struct table *table;
    } tables[] = {{"meshes", &meshes},
                  {"lists", &lists},
                  {"materials", &materials},
                  {"shades", &shades},
                  {"textures", &textures}};

    for (size_t i = 0; i < sizeof tables / sizeof tables[0]; i++) {
        fprintf(stderr,
                "sa1: the adapter's %s: at most %u named of %u, %u at the "
                "end, %u in all\n",
                tables[i].name, tables[i].table->most, TABLE_SLOTS / 4,
                tables[i].table->live, tables[i].table->next);
    }
    fprintf(stderr, "sa1: the adapter's palettes: %d versions given\n",
            palettes_id + 1);
    if (mesh_snapshot) {
#ifdef SA_3DS
        fprintf(stderr,
                "sa1: meshes one picture named: %u forgotten soon, in %u "
                "looks\n",
                once_forgotten, once_ages);
#endif
        fprintf(stderr, "sa1: mesh snapshots matched %u of %u borrowed\n",
                snapshot_matches, snapshot_checks);
    }
    fprintf(stderr,
            "sa1: the adapter's tasks took at most %u slots of %u, and a "
            "picture's records at most %zu bytes\n",
            serial_most, TASK_SLOTS, records_most);
    fprintf(stderr, "sa1: the act's scene held at most %u parts of %u\n",
            parts_most, SCENE_PARTS);
    fprintf(stderr, "sa1: a picture named at most %u drawers' things of %u\n",
            names_most, NAME_SLOTS / 2);
    fprintf(stderr,
            "sa1: the adapter left out %u records as more than a record "
            "holds, a mesh's or a list's once for each draw or part of a "
            "scene that needs it\n",
            records_refused);
}
