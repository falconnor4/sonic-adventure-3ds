#include "scene.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <iterator>

#include "ninja.h"
#include "sa_sa1.h"

namespace pc {

namespace {

/* the most a picture holds, past which a draw is refused. the 3DS, whose
 * pictures hold a few thousand triangles, keeps room for far fewer */
#ifdef SA_3DS
constexpr uint32_t MOST_TRIANGLES = 1U << 15;
/* the room a picture's lists take at first. the scene keeps two pictures'
 * lists for its reuse, and room for MOST_TRIANGLES in each took 13 MB of an
 * Old 3DS's 64. a picture that needs more grows them, up to MOST_TRIANGLES:
 * none is refused for it. the stages' busiest pictures (Azahar, eight stages
 * in motion) held at most 43269 vertices, Emerald Coast's, and 4994 blend
 * triangles, Ice Cap's */
constexpr uint32_t START_VERTICES = 1U << 16;
constexpr uint32_t START_BLENDS = 1U << 13;
#else
constexpr uint32_t MOST_TRIANGLES = 1U << 19;
constexpr uint32_t START_VERTICES = MOST_TRIANGLES * 3;
constexpr uint32_t START_BLENDS = MOST_TRIANGLES;
#endif
constexpr uint32_t MOST_POINTS = 65536; /* a corner's index is 16 bits */
/* the per-point work's room at first: a mesh of more points grows it, up to
 * MOST_POINTS. room for MOST_POINTS from the start took 3.6 MB */
#ifdef SA_3DS
constexpr uint32_t START_POINTS = 4096;
#else
constexpr uint32_t START_POINTS = MOST_POINTS;
#endif
constexpr uint32_t WORDS =
    SA_PALETTES * SA_PALETTE_ENTRIES * 2 + SA_UNLIT_OFFSETS;

/* an ARGB color as the raster's vertex holds it, RGBA in memory */
uint32_t rgba(uint32_t argb)
{
    return ((argb >> 16) & 0xff) | (argb & 0xff00) | (argb & 0xff) << 16 |
           (argb & 0xff000000);
}

/* Ordinary palette meshsets gather prepared colors and stored UVs. A
 * translucent material replaces only the base alpha before sorting. */
/* how a meshset's corners take their colors outside the plain palette's
 * path (Scene::placed) */
enum CornerColor {
    CORNER_LIT,
    CORNER_DIFFUSE,
    CORNER_SCALED,
    CORNER_CONSTANT,
    CORNER_ALPHA_WHITE,
    CORNER_ALPHA,
    CORNER_WHITE,
    CORNER_PLAIN
};

template<bool Blended>
void palette_triangle(Vertex *tri, const uint16_t *corners, const float *uv,
                      const float *world, const uint32_t *base,
                      const uint32_t *offset, uint32_t alpha = 0)
{
#ifdef SA_3DS
    (void)offset;
#endif
    for (int k = 0; k < 3; k++) {
        uint32_t i = corners[k];
        Vertex &out = tri[k];

        memcpy(out.at, world + i * 3, sizeof out.at);
        out.base = Blended ? alpha | (base[i] & 0xffffff) : base[i];
#ifndef SA_3DS
        out.offset = offset[i];
#endif
        out.uv[0] = uv != nullptr ? uv[k * 2] : 0.0F;
        out.uv[1] = uv != nullptr ? uv[k * 2 + 1] : 0.0F;
    }
}

/* whether two states are the same, as memcmp of their bytes says: a State
 * has no padding */
inline bool same_state(const State &a, const State &b)
{
    static_assert(sizeof(State) == 20, "a state is five words");
    uint32_t x[5], y[5];

    memcpy(x, &a, sizeof x);
    memcpy(y, &b, sizeof y);
    return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]) |
            (x[4] ^ y[4])) == 0;
}

/* append triangles of one state to list. they join the last batch where it
 * has the same state */
void add(std::vector<Vertex> &list, std::vector<Batch> &batches,
         const State &state, const Vertex *corners, uint32_t count)
{
    if (batches.empty() ||
        memcmp(&batches.back().state, &state, sizeof state) != 0 ||
        batches.back().first + batches.back().count != list.size()) {
        Batch b;
        b.state = state;
        b.first = static_cast<uint32_t>(list.size());
        batches.push_back(b);
    }
    list.insert(list.end(), corners, corners + count);
    batches.back().count += count;
}

/* a 3 by 4 matrix by rows times one of floats, rounded to floats */
void carry_matrix(const double *c, const float *m, float *out)
{
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            double sum = j == 3 ? c[(i * 4) + 3] : 0.0;

            for (int k = 0; k < 3; k++) {
                sum += c[(i * 4) + k] * m[(k * 4) + j];
            }
            out[(i * 4) + j] = static_cast<float>(sum);
        }
    }
}

/* a 3 by 3 matrix by rows times a vector of floats */
void turn_vector(const double *t, const float *v, float *out)
{
    float in[3] = {v[0], v[1], v[2]};

    for (int i = 0; i < 3; i++) {
        out[i] =
            static_cast<float>((t[i * 3] * in[0]) + (t[(i * 3) + 1] * in[1]) +
                               (t[(i * 3) + 2] * in[2]));
    }
}

} // namespace

bool affine_inverse(const float *m, double *out)
{
    double a[3][3];

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            a[i][j] = m[(i * 4) + j];
        }
    }
    double c00 = (a[1][1] * a[2][2]) - (a[1][2] * a[2][1]);
    double c01 = (a[1][2] * a[2][0]) - (a[1][0] * a[2][2]);
    double c02 = (a[1][0] * a[2][1]) - (a[1][1] * a[2][0]);
    double det = (a[0][0] * c00) + (a[0][1] * c01) + (a[0][2] * c02);

    if (!(fabs(det) > 1e-30) || !isfinite(det)) {
        return false;
    }
    double inv[3][3] = {
        {c00 / det, ((a[0][2] * a[2][1]) - (a[0][1] * a[2][2])) / det,
         ((a[0][1] * a[1][2]) - (a[0][2] * a[1][1])) / det},
        {c01 / det, ((a[0][0] * a[2][2]) - (a[0][2] * a[2][0])) / det,
         ((a[0][2] * a[1][0]) - (a[0][0] * a[1][2])) / det},
        {c02 / det, ((a[0][1] * a[2][0]) - (a[0][0] * a[2][1])) / det,
         ((a[0][0] * a[1][1]) - (a[0][1] * a[1][0])) / det}};

    for (int i = 0; i < 3; i++) {
        double t = 0;

        for (int j = 0; j < 3; j++) {
            out[(i * 4) + j] = inv[i][j];
            t -= inv[i][j] * m[(j * 4) + 3];
        }
        out[(i * 4) + 3] = t;
    }
    return true;
}

void affine_product(const double *a, const double *b, double *out)
{
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            double sum = j == 3 ? a[(i * 4) + 3] : 0.0;

            for (int k = 0; k < 3; k++) {
                sum += a[(i * 4) + k] * b[(k * 4) + j];
            }
            out[(i * 4) + j] = sum;
        }
    }
}

bool mesh_view(const void *bytes, uint32_t size, MeshView &view)
{
    const auto *b = static_cast<const uint8_t *>(bytes);
    sa_mesh head;

    if (b == nullptr || size < sizeof head) {
        return false;
    }
    memcpy(&head, b, sizeof head);
    uint64_t at = sizeof head + uint64_t{head.points} * 12;
    uint64_t sets = at + uint64_t{head.normals} * 12;

    if ((head.normals != 0 && head.normals != head.points) ||
        head.points > MOST_POINTS || sets > size) {
        return false;
    }
    view = MeshView{};
    view.points = reinterpret_cast<const float *>(b + sizeof head);
    view.normals =
        head.normals != 0 ? reinterpret_cast<const float *>(b + at) : nullptr;
    view.sets = b + sets;
    view.count = head.points;
    view.meshsets = head.meshsets;
#ifdef SA_3DS
    view.bounded_uv = true;
#endif
    at = sets;
    for (uint32_t i = 0; i < head.meshsets; i++) {
        sa_meshset set;

        if (at + sizeof set > size) {
            return false;
        }
        memcpy(&set, b + at, sizeof set);
        at += sizeof set;
        uint64_t next = at + ((uint64_t{set.corners} * 2 + 3) & ~uint64_t{3});
        if (set.flags & SA_MESHSET_UV) {
            next += uint64_t{set.corners} * 8;
        }
        if (set.corners % 3 != 0 || next > size) {
            return false;
        }
        for (uint32_t c = 0; c < set.corners; c++) {
            uint16_t corner;

            memcpy(&corner, b + at + c * 2, sizeof corner);
            if (corner >= head.points) {
                return false;
            }
        }
#ifdef SA_3DS
        if ((set.flags & SA_MESHSET_UV) && view.bounded_uv) {
            const uint8_t *uv = b + next - uint64_t{set.corners} * 8;

            for (uint32_t c = 0; c < set.corners * 2; c++) {
                uint32_t bits;

                memcpy(&bits, uv + c * 4, sizeof bits);
                if ((bits & 0x7fffffffU) >= ((127U + 8U) << 23)) {
                    view.bounded_uv = false;
                    break;
                }
            }
        }
#endif
        view.triangles += set.corners / 3;
        if (set.material >= view.materials) {
            view.materials = set.material + 1U;
        }
        at = next;
    }
#ifdef SA_3DS
    view.bounded_points = true;
    for (uint32_t i = 0; i < head.points * 3; i++) {
        uint32_t bits;

        memcpy(&bits, &view.points[i], sizeof bits);
        if ((bits & 0x7fffffffU) > ((127U + 16U) << 23)) {
            view.bounded_points = false;
            break;
        }
    }
#endif
    return head.materials >= view.materials;
}

/* room in the per-point work for a mesh of points points. the optional
 * lists grow only for meshes that read them: a large palette-lit mesh need
 * not also reserve normals, intensity and environment coordinates */
void Scene::points_room(uint32_t points, bool intensity, bool normal, bool env)
{
    if (lit_.size() < points) {
        world_.resize(size_t{points} * 3);
        base_.resize(points);
        offset_.resize(points);
        lit_.resize(points);
    }
    if (intensity && intensity_.size() < points) {
        intensity_.resize(points);
    }
    if (normal && normal_.size() < size_t{points} * 3) {
        normal_.resize(size_t{points} * 3);
    }
    if (env && env_.size() < size_t{points} * 2) {
        env_.resize(size_t{points} * 2);
    }
}

void Scene::open(uint32_t blend)
{
    blend_ = blend;
    vertices_.reserve(start_vertices_ != 0 ? start_vertices_ : START_VERTICES);
#ifdef SA_3DS
    batches_.reserve(1U << 13);
#else
    batches_.reserve(1U << 16);
#endif
    /* a picture takes at most its own view, a home, and one for each of
     * World's lenses_ */
    lenses_.reserve(2 + LENSES);
    blend_list_.reserve(START_BLENDS);
    blend_keys_.reserve(START_BLENDS);
    points_room(START_POINTS);
}

/* words into a 64-bit hash, 4 bytes at a time; bytes past the last whole
 * word go in alone */
/* lrintf(x) for an x well within an int32_t's reach. where the FPSCR rounds
 * to nearest, the VFP's own conversion by it gives the same, where newlib's
 * lrintf took a call and its unpacking for each of a resident upload's
 * normals */
static int32_t nearest_int(float x, bool nearest)
{
#if defined(SA_3DS) && defined(__arm__)
    if (nearest) {
        float integral;
        int32_t cell;

        __asm__ volatile("vcvtr.s32.f32 %0, %1" : "=t"(integral) : "t"(x));
        memcpy(&cell, &integral, sizeof cell);
        return cell;
    }
#else
    (void)nearest;
#endif
    return static_cast<int32_t>(lrintf(x));
}

/* x's cell on a grid of steps a unit; one that is no number, or past the
 * grid's reach, its bits */
static int32_t on_grid(float x, float steps, bool nearest)
{
    float scaled = x * steps;

    if (scaled > -1e9F && scaled < 1e9F) {
#if defined(SA_3DS) && defined(__arm__)
        /* The renderer normally uses nearest rounding. Only that mode is
         * checked against newlib's round-and-unpack path: other modes keep
         * the library's behavior, including its treatment of tiny values. */
        if (nearest) {
            float integral;
            int32_t cell;

            __asm__ volatile("vcvtr.s32.f32 %0, %1" : "=t"(integral) : "t"(scaled));
            memcpy(&cell, &integral, sizeof cell);
            return cell;
        }
#else
        (void)nearest;
#endif
        return static_cast<int32_t>(lrintf(scaled));
    }
    int32_t bits;

    memcpy(&bits, &x, sizeof bits);
    return bits;
}

/* whether a draw's matrix and light lie close enough to those a placing was
 * made under that its corners stand for the draw's: a turn's terms within
 * 1e-4, the place within 0.02 of a unit, and the light within 1e-3 */
static bool close(const float *a, const float *b, const float *la, const float *lb)
{
    for (int i = 0; i < 12; i++) {
        float limit = i % 4 == 3 ? 0.02F : 1e-4F;

        if (!(fabsf(a[i] - b[i]) <= limit)) {
            return false;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (!(fabsf(la[i] - lb[i]) <= 1e-3F)) {
            return false;
        }
    }
    return true;
}

static uint64_t hash_bytes(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *at = static_cast<const uint8_t *>(data);
    size_t words = bytes / 4;

    for (size_t i = 0; i < words; i++) {
        uint32_t w;

        memcpy(&w, at + i * 4, 4);
        h = (h ^ w) * 0x100000001b3ULL;
        h ^= h >> 29;
    }
    for (size_t i = words * 4; i < bytes; i++) {
        h = (h ^ at[i]) * 0x100000001b3ULL;
    }
    return h;
}

constexpr uint32_t KEY_SLOTS = 1U << 13;

uint32_t Scene::Keys::find(uint64_t key, const std::vector<Placing> &in) const
{
    if (slot.empty()) {
        return 0;
    }
    for (uint32_t i = static_cast<uint32_t>(key) & (KEY_SLOTS - 1), n = 0; n < 16;
         i = (i + 1) & (KEY_SLOTS - 1), n++) {
        if (stamp[i] != now) {
            return 0;
        }
        if (in[slot[i] - 1].key == key) {
            return slot[i];
        }
    }
    return 0;
}

void Scene::Keys::add(uint64_t key, uint32_t index)
{
    if (slot.empty()) {
        slot.resize(KEY_SLOTS);
        stamp.resize(KEY_SLOTS);
        now = 1;
    }
    for (uint32_t i = static_cast<uint32_t>(key) & (KEY_SLOTS - 1), n = 0; n < 16;
         i = (i + 1) & (KEY_SLOTS - 1), n++) {
        if (stamp[i] != now) {
            stamp[i] = now;
            slot[i] = index + 1;
            return;
        }
    }
}

void Scene::palettes(const uint32_t *words)
{
    palettes_ = words;
    if (reuse_ && words != nullptr) {
        palettes_key_ = hash_bytes(0xcbf29ce484222325ULL, words, WORDS * sizeof *words);
    }
#ifdef SA_3DS
    if (words != nullptr && (words != palettes_lut_src_ || palettes_key_ != palettes_lut_key_)) {
        for (uint32_t p = 0; p < SA_PALETTES; p++) {
            for (uint32_t e = 0; e < SA_PALETTE_ENTRIES; e++) {
                palettes_rgba_[p * SA_PALETTE_ENTRIES + e] =
                    rgba(words[p * SA_PALETTE_ENTRIES * 2 + e * 2]);
            }
        }
        palettes_lut_src_ = words;
        palettes_lut_key_ = palettes_key_;
    }
#endif
}

void Scene::palettes(const uint32_t *words, uint64_t key)
{
    palettes_ = words;
    palettes_key_ = key;
#ifdef SA_3DS
    if (words != nullptr && (words != palettes_lut_src_ || key != palettes_lut_key_)) {
        for (uint32_t p = 0; p < SA_PALETTES; p++) {
            for (uint32_t e = 0; e < SA_PALETTE_ENTRIES; e++) {
                palettes_rgba_[p * SA_PALETTE_ENTRIES + e] =
                    rgba(words[p * SA_PALETTE_ENTRIES * 2 + e * 2]);
            }
        }
        palettes_lut_src_ = words;
        palettes_lut_key_ = key;
    }
#endif
}

/* all that placed() reads of a draw, hashed: its matrix and tint, its mesh
 * by number, its materials and textures, its shade, its lights, the
 * palettes in a game's mode, and the view's matrix where an env map turns
 * by it. a draw's depth in the view and its blend triangles' go unhashed:
 * replay works them out again */
uint64_t Scene::key_of(const sa_draw &d, const MeshView &mesh,
                       const sa_material *materials, const uint32_t *textures,
                       const sa_shade &shade, const sa_lights *lights,
                       bool env) const
{
    uint64_t h = 0xcbf29ce484222325ULL;

    int32_t grid[15];
    bool nearest = false;
#if defined(SA_3DS) && defined(__arm__)
    uint32_t control;

    __asm__ volatile("vmrs %0, fpscr" : "=r"(control));
    nearest = (control & (3U << 22)) == 0;
#endif

    /* the matrix and the light on a grid, rather than as they are: the
     * capture gives a still model's matrix through the view's inverse, and
     * a moving camera leaves it some float's rounding off each picture.
     * replay holds a match to close() */
    for (int i = 0; i < 12; i++) {
        grid[i] = on_grid(d.object_to_world[i], i % 4 == 3 ? 4.0F : 1024.0F, nearest);
    }
    for (int i = 0; i < 3; i++) {
        grid[12 + i] = on_grid(shade.light[i], 1024.0F, nearest);
    }
    h = hash_bytes(h, &mesh.serial, sizeof mesh.serial);
    h = hash_bytes(h, grid, sizeof grid);
    h = hash_bytes(h, &d.tint, sizeof d.tint);
    h = hash_bytes(h, materials, mesh.materials * sizeof *materials);
    h = hash_bytes(h, textures, mesh.materials * sizeof *textures);
    h = hash_bytes(h, &shade.ambient,
                   sizeof shade - (reinterpret_cast<const uint8_t *>(&shade.ambient) -
                                   reinterpret_cast<const uint8_t *>(&shade)));
    if (lights != nullptr) {
        uint32_t count = lights->count < SA_LIGHTS ? lights->count : SA_LIGHTS;

        h = hash_bytes(h, &count, sizeof count);
        h = hash_bytes(h, lights->light, count * sizeof lights->light[0]);
    }
    if (shade.mode == SA_SHADE_PALETTE) {
        h = hash_bytes(h, &palettes_key_, sizeof palettes_key_);
    }
    if (env) {
        h = hash_bytes(h, look(), 12 * sizeof(float));
    }
#ifdef SA_3DS
    if (skip_opaque_) {
        h ^= 0x9e3779b97f4a7c15ULL;
    }
#endif
    return h != 0 ? h : 1;
}

/* the last picture's corners for the draw of key, given again as placed()
 * gave them, where the last picture has them */
bool Scene::replay(uint64_t key, const sa_draw &d, const sa_shade &shade)
{
    uint32_t found = last_keys_.find(key, last_placings_);

    if (found == 0) {
        return false;
    }
    const Placing &was = last_placings_[found - 1];

    if (!close(was.world, d.object_to_world, was.light, shade.light)) {
        return false;
    }
    Placing now = was;

    now.runs = static_cast<uint32_t>(runs_.size());
    for (uint32_t r = 0; r < was.run_count; r++) {
        const Run &run = last_runs_[was.runs + r];
        const size_t at = vertices_.size();

        if (batches_.empty() || !same_state(batches_.back().state, run.state) ||
            batches_.back().first + batches_.back().count != at) {
            Batch fresh;

            fresh.state = run.state;
            fresh.first = static_cast<uint32_t>(at);
            batches_.push_back(fresh);
        }
        runs_.push_back(Run{run.state, static_cast<uint32_t>(at), run.count});
        vertices_.resize(at + run.count);
        memcpy(vertices_.data() + at, last_vertices_.data() + run.first,
               run.count * sizeof(Vertex));
        batches_.back().count += run.count;
    }
    now.blends = static_cast<uint32_t>(blend_list_.size());
    /* A placing's blend triangles are contiguous in the retained picture.
     * Under SA_3DS, BlendTriangle is only 12 bytes referencing persistent
     * blend_pool_verts_ / blend_pool_centers_, so replay copies zero vertices
     * and computes own_z from precomputed centroids in 3 muls + 3 adds. */
    if (was.blend_count != 0) {
        const uint32_t bc = was.blend_count;
        blend_list_.resize(now.blends + bc);
        const BlendTriangle *__restrict src = last_blend_list_.data() + was.blends;
        BlendTriangle *__restrict dst = blend_list_.data() + now.blends;
#ifdef SA_3DS
        uint16_t prev_old = UINT16_MAX, prev_new = 0;
        const float *v = look();
        const float v8 = v[8], v9 = v[9], v10 = v[10], v11 = v[11];

        for (uint32_t i = 0; i < bc; i++) {
            BlendTriangle t = src[i];
            uint16_t old_idx = t.state_idx;

            if (old_idx != prev_old) {
                prev_old = old_idx;
                prev_new = add_blend_state(last_blend_states_[old_idx]);
            }
            t.state_idx = prev_new;
            if ((t.pool_idx & BLEND_POOL_FRAME_BIT) != 0) {
                /* Two-stage promotion: a dynamic draw that stayed identical for
                 * 2 consecutive frames promotes once into persistent blend_pool_verts_
                 * so frame N+2 onward is zero-copy without animated meshes ever
                 * polluting or resetting the persistent pool. */
                const uint32_t fidx = t.pool_idx & 0x7fffffffU;
                const uint32_t tri_cnt = t.count & 0x7fffU;
                const BlendVerts *fsrc = last_blend_frame_verts_.data() + fidx;
                float cx = 0.0F, cy = 0.0F, cz = 0.0F;

                for (uint32_t ti = 0; ti < tri_cnt; ti++) {
                    const Vertex *tc = fsrc[ti].corners;

                    cx += tc[0].at[0] + tc[1].at[0] + tc[2].at[0];
                    cy += tc[0].at[1] + tc[1].at[1] + tc[2].at[1];
                    cz += tc[0].at[2] + tc[1].at[2] + tc[2].at[2];
                }
                const float inv = 1.0F / static_cast<float>(tri_cnt * 3U);

                cx *= inv;
                cy *= inv;
                cz *= inv;
                if (blend_pool_verts_.size() + tri_cnt <= 9216) {
                    const uint32_t np = static_cast<uint32_t>(blend_pool_verts_.size());

                    blend_pool_verts_.insert(blend_pool_verts_.end(), fsrc, fsrc + tri_cnt);
                    blend_pool_centers_.resize(np + tri_cnt);
                    blend_pool_centers_[np] = BlendCenter{cx, cy, cz};
                    t.pool_idx = np;
                } else {
                    const uint32_t nf = static_cast<uint32_t>(blend_frame_verts_.size());

                    blend_frame_verts_.insert(blend_frame_verts_.end(), fsrc, fsrc + tri_cnt);
                    t.pool_idx = nf | BLEND_POOL_FRAME_BIT;
                }
                if (!same_view_z_) {
                    t.own_z = v8 * cx + v9 * cy + v10 * cz + v11;
                }
            } else if (!same_view_z_) {
                const BlendCenter &ctr = blend_pool_centers_[t.pool_idx];

                t.own_z = v8 * ctr.x + v9 * ctr.y + v10 * ctr.z + v11;
            }
            dst[i] = t;
        }
#else
        memcpy(dst, src, bc * sizeof(BlendTriangle));
        if (!same_view_z_) {
            const float *w = d.object_to_world;
            const float *v = look();
            const float v8 = v[8], v9 = v[9], v10 = v[10], v11 = v[11];
            const float draw_z = v8 * w[3] + v9 * w[7] + v10 * w[11] + v11;
            const float third = 1.0F / 3.0F;
            const float v8_3 = v8 * third, v9_3 = v9 * third, v10_3 = v10 * third;

            for (uint32_t i = 0; i < bc; i++) {
                BlendTriangle &t = dst[i];
                const float *a = t.corners[0].at;
                const float *b = t.corners[1].at;
                const float *c = t.corners[2].at;

                t.draw_z = draw_z;
                t.own_z = v8_3 * (a[0] + b[0] + c[0]) +
                          v9_3 * (a[1] + b[1] + c[1]) +
                          v10_3 * (a[2] + b[2] + c[2]) +
                          v11;
            }
        }
#endif
    }
    triangle_count_ += was.triangles;
#ifdef SA_3DS
    blend_tri_total_ += was.blend_tris;
#endif
    reused_points_ += was.points;
    placings_.push_back(now);
    keys_.add(key, static_cast<uint32_t>(placings_.size() - 1));
    return true;
}

void Scene::begin(const sa_picture &picture)
{
#ifdef SA_3DS
    resident_worlds_.clear();
    memset(resident_world_hash_, 0, sizeof resident_world_hash_);
    /* the GPU may still read the last picture's entries until the backend
     * waits for it, after this picture's uploads: they stay as the open
     * picture's do */
    if (resident_used_from_ != UINT64_MAX) {
        resident_span_most_ = std::max(resident_span_most_, resident_at_ - resident_used_from_);
    }
    resident_last_from_ = resident_used_from_;
    resident_used_from_ = UINT64_MAX;
    cache_clock_++;
    /* forget entries the ring has passed over, now and then */
    if (resident_host_ != nullptr && residents_.size() > 1024) {
        const uint32_t size = resident_ring_size_;

        for (auto at = residents_.begin(); at != residents_.end();) {
            at = resident_at_ > at->second.at + size ? residents_.erase(at)
                                                      : std::next(at);
        }
    }
#endif
    if (reuse_) {
        /* the picture past keeps its draws for this one to take */
        std::swap(last_vertices_, vertices_);
        std::swap(last_blend_list_, blend_list_);
#ifdef SA_3DS
        std::swap(last_blend_states_, blend_states_);
        std::swap(last_blend_frame_verts_, blend_frame_verts_);
#endif
        std::swap(last_runs_, runs_);
        std::swap(last_placings_, placings_);
        std::swap(last_keys_, keys_);
        runs_.clear();
        placings_.clear();
        keys_.clear();
#ifdef SA_3DS
        /* Cap persistent blend vertex pool (static/promoted draws only) at
         * ~1 MB so animated meshes never reset static replays. */
        if (blend_pool_verts_.size() > 9216) {
            blend_pool_verts_.clear();
            blend_pool_centers_.clear();
            last_blend_list_.clear();
            last_placings_.clear();
            last_keys_.clear();
        }
#endif
        uint32_t start = start_vertices_ != 0 ? start_vertices_ : START_VERTICES;

        if (vertices_.capacity() < start) {
            vertices_.reserve(start);
        }
        if (blend_list_.capacity() < START_BLENDS) {
            blend_list_.reserve(START_BLENDS);
        }
    }
#ifdef SA_3DS
    else {
        blend_pool_verts_.clear();
        blend_pool_centers_.clear();
    }
#endif
    picture_ = picture;
    lenses_.clear();
    view(picture.view);
    home_ = 0;
    same_view_z_ = memcmp(last_view_z_, picture.view.world_to_view + 8, sizeof last_view_z_) == 0;
    memcpy(last_view_z_, picture.view.world_to_view + 8, sizeof last_view_z_);
    fog_ = sa_fog{};
    palettes_ = nullptr;
    triangle_count_ = 0;
    vertices_.clear();
    batches_.clear();
    blend_list_.clear();
#ifdef SA_3DS
    blend_states_.clear();
    blend_frame_verts_.clear();
    blend_tri_total_ = 0;
    memset(blend_state_hash_, 0, sizeof blend_state_hash_);
#endif
    if (picture.back[0] != picture.back[1] ||
        picture.back[0] != picture.back[2]) {
        back_plane(picture.back);
    }
}

/* a background under everything that follows, with back's colors at the top
 * left, top right and bottom left. the bottom right takes what their plane
 * gives there */
void Scene::back_plane(const uint32_t back[3])
{
    uint32_t corner = 0;
    State state;

    for (uint32_t shift = 0; shift < 32; shift += 8) {
        int left = static_cast<int>(back[0] >> shift & 0xff);
        int right = static_cast<int>(back[1] >> shift & 0xff);
        int below = static_cast<int>(back[2] >> shift & 0xff);
        int sum = right + below - left;

        corner |= static_cast<uint32_t>(sum < 0     ? 0
                                        : sum > 255 ? 255
                                                    : sum)
                  << shift;
    }
    const float width = static_cast<float>(WIDTH);
    const float height = static_cast<float>(HEIGHT);
    /* Ninja's plane lies at 1/z of 0.00001 */
    const float z = 100000.0F;
#ifdef SA_3DS
    Vertex quad[6] = {{{0.0F, 0.0F, z}, {0.0F, 0.0F}, rgba(back[0])},
                      {{width, 0.0F, z}, {0.0F, 0.0F}, rgba(back[1])},
                      {{0.0F, height, z}, {0.0F, 0.0F}, rgba(back[2])},
                      {{width, 0.0F, z}, {0.0F, 0.0F}, rgba(back[1])},
                      {{0.0F, height, z}, {0.0F, 0.0F}, rgba(back[2])},
                      {{width, height, z}, {0.0F, 0.0F}, rgba(corner)}};
#else
    Vertex quad[6] = {{{0.0F, 0.0F, z}, {0.0F, 0.0F}, rgba(back[0]), 0},
                      {{width, 0.0F, z}, {0.0F, 0.0F}, rgba(back[1]), 0},
                      {{0.0F, height, z}, {0.0F, 0.0F}, rgba(back[2]), 0},
                      {{width, 0.0F, z}, {0.0F, 0.0F}, rgba(back[1]), 0},
                      {{0.0F, height, z}, {0.0F, 0.0F}, rgba(back[2]), 0},
                      {{width, height, z}, {0.0F, 0.0F}, rgba(corner), 0}};
#endif

    state.flags = BATCH_SCREEN | BATCH_OPAQUE |
                  static_cast<uint32_t>(SA_FOG_NONE) << BATCH_FOG_SHIFT;
    state.depth = SA_DEPTH_ALWAYS;
    state.depth_write = 0;
    add(vertices_, batches_, state, quad, 6);
}

bool Scene::room(uint32_t triangles) const
{
    return triangle_count_ + uint64_t{triangles} <= MOST_TRIANGLES;
}

uint32_t Scene::view(const sa_view &view)
{
    Lens lens{};

    lens.view = view;
    lens.home = NONE;
    lenses_.push_back(lens);
    return static_cast<uint32_t>(lenses_.size() - 1);
}

bool Scene::carries(uint32_t home, uint32_t index) const
{
    if (home == index) {
        return true;
    }
    const float *from = lenses_[home].view.world_to_view;
    double inverse[12];

    return memcmp(from, lenses_[index].view.world_to_view,
                  sizeof lenses_[index].view.world_to_view) == 0 ||
           affine_inverse(from, inverse);
}

/* the lens that carries a draw under view index into the home's space. it
 * returns null where the views share a matrix or the home has no inverse,
 * which carries() refuses */
const Scene::Lens *Scene::carried(uint32_t index)
{
    Lens &lens = lenses_[index];

    if (lens.home != home_) {
        const float *from = look();
        const float *to = lens.view.world_to_view;
        double inverse[12];
        double own[12];
        double back[12] = {};

        lens.home = home_;
        lens.same = memcmp(from, to, sizeof lens.view.world_to_view) == 0 ||
                    !affine_inverse(from, inverse);
        if (!lens.same) {
            for (int i = 0; i < 12; i++) {
                own[i] = to[i];
            }
            affine_product(inverse, own, lens.carry);
            /* a light turns as a normal does, by the transpose of the
             * carry's inverse. where the lens's view has no inverse, the light
             * takes the carry's own 3 by 3. that is the same turn for rigid
             * views */
            bool turns = affine_inverse(to, inverse);

            if (turns) {
                for (int i = 0; i < 12; i++) {
                    own[i] = from[i];
                }
                affine_product(inverse, own, back);
            }
            for (int i = 0; i < 3; i++) {
                for (int j = 0; j < 3; j++) {
                    lens.turn[(i * 3) + j] =
                        turns ? back[(j * 4) + i] : lens.carry[(i * 4) + j];
                }
            }
        }
    }
    return lens.same ? nullptr : &lens;
}

/* the view z of a point in the home's space */
float Scene::view_z(const float *p) const
{
    const float *v = look();

    return v[8] * p[0] + v[9] * p[1] + v[10] * p[2] + v[11];
}

void Scene::draw(const sa_draw &d, const MeshView &mesh,
                 const sa_material *materials, const uint32_t *textures,
                 const sa_shade &shade, const sa_lights *lights, uint32_t view)
{
    const Lens *lens = carried(view);

    if (lens == nullptr) {
        placed(d, mesh, materials, textures, shade, lights);
        return;
    }
    sa_draw there = d;
    sa_shade lit = shade;
    sa_lights turned;

    carry_matrix(lens->carry, d.object_to_world, there.object_to_world);
    turn_vector(lens->turn, shade.light, lit.light);
    if (lights != nullptr) {
        turned = *lights;
        for (uint32_t i = 0; i < turned.count && i < SA_LIGHTS; i++) {
            sa_light &l = turned.light[i];
            float at[3] = {l.point[0], l.point[1], l.point[2]};

            for (int j = 0; j < 3; j++) {
                const double *row = &lens->carry[j * 4];

                l.point[j] =
                    static_cast<float>((row[0] * at[0]) + (row[1] * at[1]) +
                                       (row[2] * at[2]) + row[3]);
            }
            turn_vector(lens->turn, l.direction, l.direction);
        }
    }
    placed(there, mesh, materials, textures, lit,
           lights != nullptr ? &turned : nullptr);
}

#ifdef SA_3DS
uint16_t Scene::add_blend_state(const State &s)
{
    uint32_t w[5];

    memcpy(w, &s, sizeof w);
    uint32_t h = (w[0] ^ (w[1] * 2654435761U) ^ (w[2] * 2246822519U) ^ w[3] ^ w[4]);
    uint32_t slot = (h ^ (h >> 16)) & (BLEND_STATE_HASH_SIZE - 1);

    for (uint32_t probe = 0; probe < 8; probe++) {
        uint16_t idx = blend_state_hash_[(slot + probe) & (BLEND_STATE_HASH_SIZE - 1)];

        if (idx == 0) {
            uint16_t out = static_cast<uint16_t>(blend_states_.size());

            blend_states_.push_back(s);
            if (out < UINT16_MAX) {
                blend_state_hash_[(slot + probe) & (BLEND_STATE_HASH_SIZE - 1)] =
                    static_cast<uint16_t>(out + 1U);
            }
            return out;
        }
        if (same_state(blend_states_[idx - 1U], s)) {
            return static_cast<uint16_t>(idx - 1U);
        }
    }
    if (!blend_states_.empty() && same_state(blend_states_.back(), s)) {
        return static_cast<uint16_t>(blend_states_.size() - 1);
    }
    uint16_t out = static_cast<uint16_t>(blend_states_.size());

    blend_states_.push_back(s);
    return out;
}

/* the resident draws take most of a picture's corners, so its own vertex
 * lists start smaller: with them, Emerald Coast's busiest picture held 22194
 * vertices with its blend list (Azahar's Old 3DS mode). a list still grows
 * where a picture needs more */
constexpr uint32_t RESIDENT_START_VERTICES = 1U << 15;

void Scene::resident(const ResidentHost *host)
{
    resident_host_ = host;
    resident_ring_size_ = 0;
    if (host != nullptr) {
        resident_ring_size_ =
            host->size >= 65536U ? host->size - RESIDENT_CACHE_CORNERS : host->size;
    }
    cache_clock_ = 0;
    cache_next_ = 0;
    memset(cache_owners_, 0, sizeof cache_owners_);
    for (CacheItem &item : cache_items_) {
        item = CacheItem{};
    }
    start_vertices_ = host != nullptr ? RESIDENT_START_VERTICES : 0;
    std::vector<Vertex>().swap(vertices_);
    std::vector<Vertex>().swap(last_vertices_);
    vertices_.reserve(start_vertices_ != 0 ? start_vertices_ : START_VERTICES);
}

void Scene::cache_release(CacheItem &item)
{
    uint32_t pages = (item.count + RESIDENT_CACHE_PAGE - 1) / RESIDENT_CACHE_PAGE;

    for (uint32_t i = 0; i < pages; i++) {
        cache_owners_[item.page + i] = 0;
    }
    item.count = 0;
    item.mat_hash = 0;
    item.has_blend = 0;
    item.spans.clear();
}

bool Scene::cache_acquire(CacheItem &item, uint32_t count)
{
    uint32_t pages = (count + RESIDENT_CACHE_PAGE - 1) / RESIDENT_CACHE_PAGE;
    uint32_t at = cache_next_;
    uint16_t slot_id = static_cast<uint16_t>((&item - cache_items_) + 1);

    /* Never reuse a page referenced by the open or previous picture. */
    for (uint32_t attempts = 0; attempts < 12; attempts++) {
        if (at + pages > RESIDENT_CACHE_PAGES) {
            at = 0;
        }
        uint32_t i = 0;

        for (; i < pages; i++) {
            uint16_t owner = cache_owners_[at + i];

            if (owner != 0 && cache_clock_ - cache_items_[owner - 1].seen <= 1) {
                break;
            }
        }
        if (i < pages) {
            at += i + 1;
            continue;
        }
        for (i = 0; i < pages; i++) {
            uint16_t owner = cache_owners_[at + i];

            if (owner != 0) {
                cache_release(cache_items_[owner - 1]);
            }
            cache_owners_[at + i] = slot_id;
        }
        cache_next_ = at + pages;
        item.page = static_cast<uint16_t>(at);
        item.count = static_cast<uint16_t>(count);
        return true;
    }
    return false;
}

/* Persistent paged cache for immutable opaque palette vertex attributes.
 * On hit (matching mesh.serial + immutable materials pointer), emits pre-merged
 * material-sorted batches directly without scanning meshsets or touching vertex
 * arrays. */
uint16_t Scene::add_resident_world(const float m[12], const float light[3], uint8_t palette,
                                   const float matclr[4], const float ramp[4])
{
    ResidentWorld w;

    memcpy(w.m, m, sizeof w.m);
    memcpy(w.light, light, 3 * sizeof(float));
    w.light[3] = static_cast<float>(palette & 7);
    if (matclr != nullptr) {
        memcpy(w.matclr, matclr, sizeof w.matclr);
    } else {
        w.matclr[0] = w.matclr[1] = w.matclr[2] = w.matclr[3] = 1.0F;
    }
    if (ramp != nullptr) {
        memcpy(w.ramp, ramp, sizeof w.ramp);
    } else {
        w.ramp[0] = 0.0F;
        w.ramp[1] = 1.0F;
        w.ramp[2] = 0.0F;
        w.ramp[3] = 0.0F;
    }
    if (!resident_worlds_.empty() && memcmp(&resident_worlds_.back(), &w, sizeof w) == 0) {
        return static_cast<uint16_t>(resident_worlds_.size() - 1);
    }
    uint32_t words[24];

    memcpy(words, &w, sizeof words);
    uint32_t h = 2166136261U;

    for (uint32_t i = 0; i < 24; i++) {
        h = (h ^ words[i]) * 16777619U;
    }
    uint32_t slot = (h ^ (h >> 16)) & (RESIDENT_WORLD_HASH_SIZE - 1);

    for (uint32_t probe = 0; probe < 4; probe++) {
        uint16_t entry = resident_world_hash_[(slot + probe) & (RESIDENT_WORLD_HASH_SIZE - 1)];

        if (entry == 0) {
            uint16_t out = static_cast<uint16_t>(resident_worlds_.size());

            resident_worlds_.push_back(w);
            if (out < UINT16_MAX) {
                resident_world_hash_[(slot + probe) & (RESIDENT_WORLD_HASH_SIZE - 1)] =
                    static_cast<uint16_t>(out + 1U);
            }
            return out;
        }
        if (memcmp(&resident_worlds_[entry - 1U], &w, sizeof w) == 0) {
            return static_cast<uint16_t>(entry - 1U);
        }
    }
    uint16_t out = static_cast<uint16_t>(resident_worlds_.size());

    resident_worlds_.push_back(w);
    return out;
}

bool Scene::resident_cached(const sa_draw &d, const MeshView &mesh,
                            const sa_material *materials, const uint32_t *textures,
                            const sa_shade &shade, const float light[3],
                            bool &skip_ring)
{
    skip_ring = false;
    const bool is_palette = shade.mode == SA_SHADE_PALETTE;
    const bool is_ramp_lin = shade.mode == SA_SHADE_RAMP || shade.mode == SA_SHADE_LINEAR;

    if (resident_ring_size_ == resident_host_->size || mesh.serial == 0 ||
        mesh.meshsets == 0 || mesh.meshsets > 128 ||
        (!is_palette && !is_ramp_lin) ||
        resident_worlds_.size() >= UINT16_MAX) {
        return false;
    }
    if (!is_palette) {
        skip_ring = true;
    }
    /* 2-way set-associative lookup keyed by (mesh.serial, layout-relevant
     * material flags hash) so animated materials whose pointer changes each
     * frame still hit without re-uploading or falling back to CPU. */
    uint32_t mhash =
        mesh.materials ^ ((shade.flags & SA_SHADE_NO_DEPTH_WRITE) ? 0x80000000U : 0U);

    if (materials != nullptr) {
        for (uint32_t m = 0; m < mesh.materials; m++) {
            uint32_t mf = materials[m].flags &
                          (SA_MAT_BLEND | SA_MAT_ENV | SA_MAT_WHITE | SA_MAT_DECAL |
                           SA_MAT_CONSTANT);
            mhash = mhash * 33U ^ mf;
        }
    }
    uint32_t idx0 = (static_cast<uint32_t>(mesh.serial) * 2U) & (RESIDENT_CACHE_SLOTS - 2U);
    CacheItem *slot_ptr = nullptr;
    bool hit = false;

    for (uint32_t w = 0; w < 2; w++) {
        CacheItem &cand = cache_items_[idx0 + w];

        if (cand.serial == mesh.serial && cand.count != 0 && cand.mat_hash == mhash) {
            slot_ptr = &cand;
            hit = true;
            break;
        }
    }
    if (!hit) {
        CacheItem &c0 = cache_items_[idx0];
        CacheItem &c1 = cache_items_[idx0 + 1];

        if (c0.serial == mesh.serial && c0.count == 0) {
            slot_ptr = &c0;
        } else if (c1.serial == mesh.serial && c1.count == 0) {
            slot_ptr = &c1;
        } else if (c0.count == 0) {
            slot_ptr = &c0;
        } else if (c1.count == 0) {
            slot_ptr = &c1;
        } else {
            slot_ptr = c0.seen <= c1.seen ? &c0 : &c1;
        }
    }
    CacheItem &item = *slot_ptr;

    if (!hit) {
        bool nearest = false;
#ifdef __arm__
        uint32_t control;

        __asm__ volatile("vmrs %0, fpscr" : "=r"(control));
        if ((control & (3U << 22)) != 0) {
            return false;
        }
        nearest = true;
#endif
        const uint8_t *scan = mesh.sets;
        uint32_t opaque_corners = 0;
        uint32_t blend_sets = 0;
        bool can_sort = (shade.flags & SA_SHADE_NO_DEPTH_WRITE) == 0;
        bool white_seen = false;
        bool const_seen = false;
        struct SetInfo {
            const uint8_t *ptr;
            uint16_t material;
            uint16_t corners;
            uint8_t flags; /* bit 0: env, bit 1: white */
            uint8_t order;
        };
        SetInfo opq[128];
        uint32_t opq_n = 0;

        for (uint32_t set = 0; set < mesh.meshsets; set++) {
            sa_meshset head;

            memcpy(&head, scan, sizeof head);
            if (head.material >= mesh.materials || head.corners == 0 ||
                head.corners % 3 != 0) {
                return false;
            }
            uint32_t flags = materials[head.material].flags;

            if (flags & SA_MAT_CONSTANT) {
                const_seen = true;
            }
            if (mesh.normals == nullptr && (flags & SA_MAT_ENV) != 0) {
                skip_ring = true;
                return false;
            }
            white_seen = white_seen || (flags & SA_MAT_WHITE) != 0;
            if (flags & SA_MAT_BLEND) {
                blend_sets++;
            } else {
                if (head.corners > 8192U - opaque_corners) {
                    return false;
                }
                if (flags & SA_MAT_DECAL) {
                    can_sort = false;
                }
                uint8_t sflags = ((flags & SA_MAT_ENV) ? 1U : 0U) |
                                 (((flags & SA_MAT_WHITE) != 0 || mesh.normals == nullptr) ? 2U : 0U);

                opq[opq_n++] = SetInfo{scan, static_cast<uint16_t>(head.material),
                                       static_cast<uint16_t>(head.corners), sflags,
                                       static_cast<uint8_t>(opq_n)};
                opaque_corners += head.corners;
            }
            scan += meshset_bytes(head);
        }
        if (blend_sets != 0 || white_seen || const_seen || opaque_corners == 0) {
            skip_ring = true;
        }
        if (opaque_corners == 0) {
            return false;
        }
        if (item.count != 0) {
            if (cache_clock_ - item.seen <= 1) {
                return false;
            }
            cache_release(item);
        }
        /* Require repeat use before caching non-scene actors that may deform.
         * Also skip the resident ring on first sight so 1-frame deforming
         * meshes (animations, Character Select, events) do not thrash the
         * ring buffer and residents_ hash map with throwaway uploads. */
        if (item.serial != mesh.serial) {
            item.serial = mesh.serial;
            if ((d.instance & SA_INSTANCE_SCENE) == 0) {
                skip_ring = true;
                return false;
            }
        }
        if (!cache_acquire(item, opaque_corners)) {
            return false;
        }
        /* Group opaque non-decal depth-writing meshsets by material so repeated
         * materials within a model upload contiguously and merge into 1 draw. */
        if (can_sort && opq_n > 1) {
            std::stable_sort(opq, opq + opq_n, [](const SetInfo &a, const SetInfo &b) {
                if (a.material != b.material) {
                    return a.material < b.material;
                }
                return a.flags < b.flags;
            });
        }
        bake_lit_.resize(opaque_corners);
        item.spans.clear();
        uint32_t out_at = 0;

        for (uint32_t si = 0; si < opq_n; si++) {
            const SetInfo &info = opq[si];
            sa_meshset head;

            memcpy(&head, info.ptr, sizeof head);
            const auto *corners =
                reinterpret_cast<const uint16_t *>(info.ptr + sizeof head);
            const float *uv =
                head.flags & SA_MESHSET_UV
                    ? reinterpret_cast<const float *>(info.ptr + meshset_uv_at(head))
                    : nullptr;
            const bool is_env = (info.flags & 1U) != 0;
            const uint16_t span_first = static_cast<uint16_t>(out_at);

            for (uint32_t i = 0; i < head.corners; i++) {
                uint32_t p = corners[i];

                if (p >= mesh.count) {
                    cache_release(item);
                    return false;
                }
                LitCorner &out = bake_lit_[out_at++];
                const float *pos = &mesh.points[p * 3];

                memcpy(out.at, pos, sizeof out.at);
                if (!is_env && uv != nullptr) {
                    out.uv[0] = uv[i * 2];
                    out.uv[1] = uv[i * 2 + 1];
                } else {
                    out.uv[0] = 0.0F;
                    out.uv[1] = 0.0F;
                }
                if (mesh.normals != nullptr) {
                    const float *n = &mesh.normals[p * 3];

                    for (int k = 0; k < 3; k++) {
                        if (!(fabsf(n[k]) < 1.999F)) {
                            cache_release(item);
                            return false;
                        }
                        out.normal[k] = static_cast<int16_t>(
                            nearest_int(n[k] * LIT_NORMAL_SCALE, nearest));
                    }
                } else {
                    out.normal[0] = out.normal[1] = out.normal[2] = 0;
                }
                out.normal[3] = 0;
            }
            if (!item.spans.empty() &&
                item.spans.back().material == info.material &&
                item.spans.back().flags == info.flags &&
                item.spans.back().offset + item.spans.back().count == span_first) {
                item.spans.back().count =
                    static_cast<uint16_t>(item.spans.back().count + head.corners);
            } else {
                item.spans.push_back(CacheSpan{span_first, info.corners, info.material, info.flags, 0});
            }
        }
        uint32_t slot = resident_ring_size_ + item.page * RESIDENT_CACHE_PAGE;

        if (!resident_host_->upload(resident_host_->context, slot, bake_lit_.data(),
                                    opaque_corners)) {
            cache_release(item);
            return false;
        }
        item.count = static_cast<uint16_t>(opaque_corners);
        item.mat_hash = mhash;
        item.has_blend = blend_sets != 0 ? 1 : 0;
        resident_uploaded_ += opaque_corners;
    }
    item.seen = cache_clock_;
    uint16_t base_world_index = UINT16_MAX;
    uint32_t base_slot = resident_ring_size_ + item.page * RESIDENT_CACHE_PAGE;
    uint32_t fog_bits = static_cast<uint32_t>(shade.fog & 3) << BATCH_FOG_SHIFT;
    uint8_t depth_write = shade.flags & SA_SHADE_NO_DEPTH_WRITE ? 0 : 1;
    bool bounded_world = mesh.bounded_points;
    constexpr float INV_255 = 1.0F / 255.0F;

    for (int i = 0; i < 12 && bounded_world; i++) {
        bounded_world = fabsf(d.object_to_world[i]) <= (i % 4 == 3 ? 0x1p22F : 0x1p4F);
    }
    for (const CacheSpan &sp : item.spans) {
        const sa_material &mat = materials[sp.material];
        bool env = (sp.flags & 1U) != 0;
        bool use_primary = false;
        uint16_t world_index = 0;

        if (is_palette) {
            if (mat.flags & SA_MAT_CONSTANT) {
                float mc[4] = {
                    static_cast<float>((d.tint >> 16) & 0xffU) * INV_255,
                    static_cast<float>((d.tint >> 8) & 0xffU) * INV_255,
                    static_cast<float>(d.tint & 0xffU) * INV_255,
                    static_cast<float>(mat.alpha) * INV_255};
                float rm[4] = {0.0F, 1.0F, 0.0F, 0.0F};

                world_index = add_resident_world(d.object_to_world, light, shade.palette, mc, rm);
                use_primary = true;
            } else {
                if (base_world_index == UINT16_MAX) {
                    base_world_index = add_resident_world(d.object_to_world, light, shade.palette);
                }
                world_index = base_world_index;
                use_primary = (sp.flags & 2U) != 0;
            }
        } else {
            /* SA_SHADE_RAMP / SA_SHADE_LINEAR: hardware vertex lighting via lit.v.pica */
            const bool unlit = (mat.flags & SA_MAT_UNLIT) != 0;
            const bool is_diffuse_only =
                (shade.mode == SA_SHADE_LINEAR && unlit) || mesh.normals == nullptr;
            float mc[4] = {
                static_cast<float>((mat.diffuse >> 16) & 0xffU) * INV_255,
                static_cast<float>((mat.diffuse >> 8) & 0xffU) * INV_255,
                static_cast<float>(mat.diffuse & 0xffU) * INV_255,
                static_cast<float>((mat.diffuse >> 24) & 0xffU) * INV_255};
            float rm[4] = {
                is_diffuse_only ? 0.0F : -shade.diffuse,
                is_diffuse_only ? 1.0F : shade.ambient,
                is_diffuse_only ? 0.0F : (shade.mode == SA_SHADE_RAMP ? 1.0F : 0.0F),
                0.0F};

            world_index = add_resident_world(d.object_to_world, light, shade.palette, mc, rm);
            use_primary = true;
        }
        uint32_t tex = (mat.flags & SA_MAT_TEXTURE) != 0 ? textures[sp.material] : 0;
        Batch out;

        out.state.flags = BATCH_OPAQUE | BATCH_RESIDENT |
                          (bounded_world ? BATCH_BOUNDED_WORLD : 0) |
                          (tex != 0 ? BATCH_TEXTURE : 0) |
                          (mat.flags & SA_MAT_DECAL ? BATCH_DECAL : 0) |
                          (mat.flags & SA_MAT_OFFSET ? BATCH_OFFSET : 0) |
                          (mesh.bounded_uv && !env ? BATCH_BOUNDED_UV : 0) |
                          (env ? BATCH_ENV : 0) |
                          (use_primary ? BATCH_WHITE : 0) | fog_bits;
        out.state.texture = tex;
        out.state.sample = sample_of(mat.filter, mat.mip_bias) |
                           (mat.flags & SA_MAT_CLAMP_U ? SAMPLE_CLAMP_U : 0) |
                           (mat.flags & SA_MAT_CLAMP_V ? SAMPLE_CLAMP_V : 0) |
                           (mat.flags & SA_MAT_FLIP_U ? SAMPLE_FLIP_U : 0) |
                           (mat.flags & SA_MAT_FLIP_V ? SAMPLE_FLIP_V : 0);
        out.state.blend = 0;
        out.state.src = static_cast<uint8_t>(SA_BLEND_ONE);
        out.state.dst = static_cast<uint8_t>(SA_BLEND_ZERO);
        out.state.depth = shade.depth;
        out.state.depth_write = depth_write;
        out.state.cull = mat.flags & SA_MAT_CULL ? 1 : 0;
        out.state.reserved = world_index;
        out.first = base_slot + sp.offset;
        out.count = sp.count;
        if (!batches_.empty() &&
            same_state(batches_.back().state, out.state) &&
            batches_.back().first + batches_.back().count == out.first) {
            batches_.back().count += out.count;
        } else {
            batches_.push_back(out);
        }
    }
    resident_draws_++;
    if (item.has_blend != 0) {
        skip_opaque_ = true;
        placed(d, mesh, materials, textures, shade, nullptr);
        skip_opaque_ = false;
    }
    return true;
}

/* an opaque palette draw's corners from the resident area: on a miss they
 * are made once, as placed() makes them, but under the identity and with
 * the light in the draw's own space, which gives the same palette colors.
 * the draw then names them and its matrix. it returns false, and leaves the
 * draw to placed(), where a meshset blends or takes an env map, or where the
 * area can't hold the corners */
bool Scene::resident_draw(const sa_draw &d, const MeshView &mesh,
                          const sa_material *materials, const uint32_t *textures,
                          const sa_shade &shade, const float light[3])
{
    bool skip_ring = false;

    if (resident_cached(d, mesh, materials, textures, shade, light, skip_ring)) {
        return true;
    }
    if (skip_ring) {
        return false;
    }
    const uint8_t *scan = mesh.sets;
    uint32_t total_corners = 0;

    for (uint32_t set = 0; set < mesh.meshsets; set++) {
        sa_meshset head;

        memcpy(&head, scan, sizeof head);
        /* the shader gives each point its palette's color: a constant or
         * white material's corners take others */
        if (materials[head.material].flags &
            (SA_MAT_BLEND | SA_MAT_CONSTANT | SA_MAT_WHITE)) {
            return false;
        }
        total_corners += head.corners - head.corners % 3;
        scan += meshset_bytes(head);
    }
    if (resident_worlds_.size() >= UINT16_MAX || mesh.normals == nullptr) {
        return false;
    }
    ResidentKey key;
    bool nearest = false;
#ifdef __arm__
    uint32_t control;

    __asm__ volatile("vmrs %0, fpscr" : "=r"(control));
    nearest = (control & (3U << 22)) == 0;
#endif

    memset(&key, 0, sizeof key);
    key.serial = mesh.serial;
    key.materials = hash_bytes(0xcbf29ce484222325ULL, materials,
                               mesh.materials * sizeof *materials);
    key.materials = hash_bytes(key.materials, textures, mesh.materials * sizeof *textures);
    /* the corners hold no color: the light and the palettes go to the
     * shader with each draw */
    key.tint = d.tint;
    key.points = mesh.count;
    key.meshsets = mesh.meshsets;
    memcpy(key.shade, &shade.ambient, sizeof key.shade);
    uint64_t id = hash_bytes(0xcbf29ce484222325ULL, &key, sizeof key);
    const uint32_t size = resident_ring_size_;
    auto found = residents_.find(id);
    ResidentEntry *entry = nullptr;
    /* an entry past three quarters of the ring's age goes again at its
     * head, where it can: one drawn every picture would otherwise hold the
     * ring's tail, and once the ring came round to it, no draw could upload
     * again. where the upload can't go, the old one still serves. each
     * upload moves the head and ages the rest, so where the pictures' entries
     * together pass this age, they go up again without end: at half the
     * ring, Twinkle Park's 36000 corners of a picture did. the quarter left
     * keeps room for an upload past the entries two pictures draw */
    ResidentEntry *aged = nullptr;

    if (found != residents_.end() && memcmp(&found->second.key, &key, sizeof key) == 0 &&
        resident_at_ <= found->second.at + size) {
        if (resident_at_ <= found->second.at + size - size / 4) {
            entry = &found->second;
        } else {
            aged = &found->second;
        }
    }
    if (entry == nullptr) {
        uint32_t count = total_corners;
        uint64_t at = resident_at_;
        uint32_t slot = static_cast<uint32_t>(at % size);

        if (count == 0 || count > size) {
            resident_refused_++;
            if (aged == nullptr) {
                return false;
            }
            entry = aged;
            goto drawn;
        }
        if (slot + count > size) {
            at += size - slot;
            slot = 0;
        }
        /* an upload never passes over an entry the open picture draws, nor
         * one the last picture drew, which the GPU may be reading */
        uint64_t kept_from = std::min(resident_used_from_, resident_last_from_);

        if (kept_from != UINT64_MAX && at + count > kept_from + size) {
            resident_refused_++;
            if (aged == nullptr) {
                return false;
            }
            entry = aged;
            goto drawn;
        }
        /* Pack LitCorner and Batch directly from mesh without invoking
         * placed() under identity (skips throwaway transforms and colors). */
        bake_lit_.resize(count);
        bake_batches_.clear();
        uint32_t out_at = 0;
        const uint8_t *ms = mesh.sets;
        const uint32_t fog_bits = static_cast<uint32_t>(shade.fog & 3) << BATCH_FOG_SHIFT;
        const uint8_t depth_write = shade.flags & SA_SHADE_NO_DEPTH_WRITE ? 0 : 1;

        for (uint32_t set = 0; set < mesh.meshsets; set++) {
            sa_meshset head;

            memcpy(&head, ms, sizeof head);
            const auto *corners =
                reinterpret_cast<const uint16_t *>(ms + sizeof head);
            const float *uv =
                head.flags & SA_MESHSET_UV
                    ? reinterpret_cast<const float *>(ms + meshset_uv_at(head))
                    : nullptr;
            ms += meshset_bytes(head);
            const uint32_t cc = head.corners - head.corners % 3;

            if (cc == 0) {
                continue;
            }
            const sa_material &mat = materials[head.material];
            const bool env = (mat.flags & SA_MAT_ENV) != 0;
            const uint32_t tex = (mat.flags & SA_MAT_TEXTURE) != 0 ? textures[head.material] : 0;
            State st;

            st.flags = BATCH_OPAQUE |
                       (tex != 0 ? BATCH_TEXTURE : 0) |
                       (mat.flags & SA_MAT_DECAL ? BATCH_DECAL : 0) |
                       (mat.flags & SA_MAT_OFFSET ? BATCH_OFFSET : 0) |
                       (mesh.bounded_points ? BATCH_BOUNDED_WORLD : 0) |
                       (mesh.bounded_uv && !env ? BATCH_BOUNDED_UV : 0) |
                       (env ? BATCH_ENV : 0) | fog_bits;
            st.texture = tex;
            st.sample = sample_of(mat.filter, mat.mip_bias) |
                        (mat.flags & SA_MAT_CLAMP_U ? SAMPLE_CLAMP_U : 0) |
                        (mat.flags & SA_MAT_CLAMP_V ? SAMPLE_CLAMP_V : 0) |
                        (mat.flags & SA_MAT_FLIP_U ? SAMPLE_FLIP_U : 0) |
                        (mat.flags & SA_MAT_FLIP_V ? SAMPLE_FLIP_V : 0);
            st.blend = 0;
            st.src = static_cast<uint8_t>(SA_BLEND_ONE);
            st.dst = static_cast<uint8_t>(SA_BLEND_ZERO);
            st.depth = shade.depth;
            st.depth_write = depth_write;
            st.cull = mat.flags & SA_MAT_CULL ? 1 : 0;
            st.reserved = 0;
            if (bake_batches_.empty() || !same_state(bake_batches_.back().state, st) ||
                bake_batches_.back().first + bake_batches_.back().count != out_at) {
                Batch fresh;

                fresh.state = st;
                fresh.first = out_at;
                fresh.count = cc;
                bake_batches_.push_back(fresh);
            } else {
                bake_batches_.back().count += cc;
            }
            for (uint32_t i = 0; i < cc; i++) {
                uint32_t p = corners[i];

                if (p >= mesh.count) {
                    resident_refused_++;
                    if (aged == nullptr) {
                        return false;
                    }
                    entry = aged;
                    goto drawn;
                }
                LitCorner &out = bake_lit_[out_at++];
                const float *pos = &mesh.points[p * 3];
                const float *n = &mesh.normals[p * 3];

                memcpy(out.at, pos, sizeof out.at);
                if (!env && uv != nullptr) {
                    out.uv[0] = uv[i * 2];
                    out.uv[1] = uv[i * 2 + 1];
                } else {
                    out.uv[0] = 0.0F;
                    out.uv[1] = 0.0F;
                }
                /* a normal past +/-2 or no number, which 16 bits can't hold
                 * as the shader reads them, leaves the draw to placed() */
                for (int k = 0; k < 3; k++) {
                    if (!(fabsf(n[k]) < 1.999F)) {
                        resident_refused_++;
                        if (aged == nullptr) {
                            return false;
                        }
                        entry = aged;
                        goto drawn;
                    }
                    out.normal[k] = static_cast<int16_t>(nearest_int(n[k] * LIT_NORMAL_SCALE, nearest));
                }
                out.normal[3] = 0;
            }
        }
        if (!resident_host_->upload(resident_host_->context, slot, bake_lit_.data(), count)) {
            resident_refused_++;
            if (aged == nullptr) {
                return false;
            }
            entry = aged;
            goto drawn;
        }
        resident_at_ = at + count;
        resident_uploaded_ += count;
        ResidentEntry &made = residents_[id];

        made.key = key;
        made.at = at;
        made.count = count;
        made.batches = bake_batches_;
        entry = &made;
    }
drawn:
    uint32_t slot = static_cast<uint32_t>(entry->at % resident_ring_size_);
    uint16_t world_index = add_resident_world(d.object_to_world, light, shade.palette);

    for (const Batch &made : entry->batches) {
        Batch out = made;

        out.state.flags |= BATCH_RESIDENT;
        out.state.reserved = world_index;
        out.first = slot + made.first;
        batches_.push_back(out);
    }
    resident_used_from_ = std::min(resident_used_from_, entry->at);
    resident_draws_++;
    return true;
}
#endif

void Scene::placed(const sa_draw &d, const MeshView &mesh,
                   const sa_material *materials, const uint32_t *textures,
                   const sa_shade &shade, const sa_lights *lights)
{
    const float *w = d.object_to_world;
    const float *v = look();
    const uint32_t *words = palettes_;
    /* the light in the model's space: its dots with w's columns, the
     * model's axes in world space */
    float light[3];
    for (int k = 0; k < 3; k++) {
        light[k] = w[k] * shade.light[0] + w[4 + k] * shade.light[1] +
                   w[8 + k] * shade.light[2];
    }
#ifdef SA_3DS
    /* Dispatch resident draws BEFORE scanning meshsets or computing
     * placed()-only state (bounded_world, draw_z, want_env, offsets). */
    if (resident_host_ != nullptr && !baking_ && !skip_opaque_ &&
        (shade.mode == SA_SHADE_PALETTE || shade.mode == SA_SHADE_RAMP ||
         shade.mode == SA_SHADE_LINEAR) &&
        mesh.serial != 0 &&
        resident_draw(d, mesh, materials, textures, shade, light)) {
        return;
    }
    bool baking = baking_;
    /* Each row has three products at most 2^16 * 2^4, plus a translation
     * at most 2^22: 7 * 2^20 at most, short of 2^23 even with float
     * rounding. Less a camera within +/-2^23 (backend.cpp), a corner stays
     * short of the 2^24 the GPU's guard takes. Replayed runs retain the
     * proof for the vertices they actually reuse. */
    bool bounded_world = mesh.bounded_points;
    for (int i = 0; i < 12 && bounded_world; i++) {
        bounded_world = fabsf(w[i]) <= (i % 4 == 3 ? 0x1p22F : 0x1p4F);
    }
#else
    bool baking = false;
#endif
    uint32_t points = mesh.count;
    if (mesh.meshsets == 0 || mesh.materials == 0 || materials == nullptr) {
        return;
    }
    bool specular = (materials[0].flags & SA_MAT_SPECULAR) != 0;
    uint32_t pal = shade.palette & 7;
    float origin[3] = {w[3], w[7], w[11]};
    float draw_z = view_z(origin);
    uint32_t offsets = (pal + (specular ? 1 : 0)) * SA_PALETTE_ENTRIES * 2 + 1;
    /* what the corners below read of each point, by the shade's mode and the
     * meshsets' materials: the palette's colors in the palette's mode, the
     * intensity in the modes that scale the diffuse, the normal in the
     * world where lights light it, and the env map's uv where a material
     * takes it. a point leaves the rest unworked, which no corner reads */
    bool want_palette = shade.mode == SA_SHADE_PALETTE;
    uint32_t tint = want_palette ? rgba(d.tint) : d.tint;
    bool want_intensity = shade.mode != SA_SHADE_PALETTE && shade.mode != SA_SHADE_LIGHTS;
    bool want_normal = shade.mode == SA_SHADE_LIGHTS && lights != nullptr;
    bool want_env = false;
    {
        bool any_mat_env = false;

        for (uint32_t m = 0; m < mesh.materials; m++) {
            if ((materials[m].flags & SA_MAT_ENV) != 0) {
                any_mat_env = true;
                break;
            }
        }
        if (any_mat_env) {
            const uint8_t *scan = mesh.sets;

            for (uint32_t set = 0; set < mesh.meshsets && !want_env; set++) {
                sa_meshset head;

                memcpy(&head, scan, sizeof head);
                want_env = (materials[head.material].flags & SA_MAT_ENV) != 0;
                scan += meshset_bytes(head);
            }
        }
    }
    uint64_t key = 0;
    Placing placing{};

    if (reuse_ && !baking && mesh.serial != 0) {
        key = key_of(d, mesh, materials, textures, shade, lights, want_env);
        if (replay(key, d, shade)) {
            return;
        }
        placing.key = key;
        memcpy(placing.world, d.object_to_world, sizeof placing.world);
        memcpy(placing.light, shade.light, sizeof placing.light);
        placing.runs = static_cast<uint32_t>(runs_.size());
        placing.blends = static_cast<uint32_t>(blend_list_.size());
#ifdef SA_3DS
        placing.blend_tris = blend_tri_total_;
#else
        placing.blend_tris = 0;
#endif
        placing.triangles = triangle_count_;
        placing.points = points;
    }
    worked_points_ += points;
    points_room(points, want_intensity, want_normal, want_env);

    const float w00 = w[0], w01 = w[1], w02 = w[2], w03 = w[3];
    const float w10 = w[4], w11 = w[5], w12 = w[6], w13 = w[7];
    const float w20 = w[8], w21 = w[9], w22 = w[10], w23 = w[11];
    const float lx = light[0], ly = light[1], lz = light[2];
    const float *__restrict mpts = mesh.points;
    const float *__restrict mnrm = mesh.normals;
    float *__restrict wout = world_.data();
    uint32_t *__restrict bout = base_.data();
    uint32_t *__restrict oout = offset_.data();
#ifdef SA_3DS
    /* Fast path for palette draws with normals and no env/lights: keep matrix
     * and light in VFP registers and read pre-converted RGBA palette entries.
     * When skip_opaque_ is active, transform only points referenced by blended
     * meshsets so opaque points already handled on GPU are skipped. */
    if (want_palette && !want_normal && !want_env && mnrm != nullptr && words != nullptr) {
        const uint32_t *__restrict pal_base = &palettes_rgba_[pal * SA_PALETTE_ENTRIES];

        if (skip_opaque_ && points > 32) {
            if (point_mask_.size() < points) {
                point_mask_.resize(points);
            }
            memset(point_mask_.data(), 0, points);
            const uint8_t *ms = mesh.sets;

            for (uint32_t set = 0; set < mesh.meshsets; set++) {
                sa_meshset head;

                memcpy(&head, ms, sizeof head);
                const auto *corners =
                    reinterpret_cast<const uint16_t *>(ms + sizeof head);

                ms += meshset_bytes(head);
                if ((materials[head.material].flags & SA_MAT_BLEND) == 0) {
                    continue;
                }
                uint32_t cc = head.corners - head.corners % 3;

                for (uint32_t c = 0; c < cc; c++) {
                    point_mask_[corners[c]] = 1;
                }
            }
            const uint8_t *__restrict mask = point_mask_.data();

            for (uint32_t i = 0; i < points; i++) {
                if (!mask[i]) {
                    continue;
                }
                const float px = mpts[i * 3 + 0];
                const float py = mpts[i * 3 + 1];
                const float pz = mpts[i * 3 + 2];

                wout[i * 3 + 0] = w00 * px + w01 * py + w02 * pz + w03;
                wout[i * 3 + 1] = w10 * px + w11 * py + w12 * pz + w13;
                wout[i * 3 + 2] = w20 * px + w21 * py + w22 * pz + w23;
                float dot = mnrm[i * 3 + 0] * lx + mnrm[i * 3 + 1] * ly + mnrm[i * 3 + 2] * lz;
                float scaled = dot * 127.5F + 127.5F;
                int entry = scaled > 0.0F
                                ? (scaled < 255.0F ? static_cast<int>(scaled) : 255)
                                : 0;
                bout[i] = pal_base[entry];
            }
        } else {
            for (uint32_t i = 0; i < points; i++) {
                const float px = mpts[i * 3 + 0];
                const float py = mpts[i * 3 + 1];
                const float pz = mpts[i * 3 + 2];

                wout[i * 3 + 0] = w00 * px + w01 * py + w02 * pz + w03;
                wout[i * 3 + 1] = w10 * px + w11 * py + w12 * pz + w13;
                wout[i * 3 + 2] = w20 * px + w21 * py + w22 * pz + w23;
                float dot = mnrm[i * 3 + 0] * lx + mnrm[i * 3 + 1] * ly + mnrm[i * 3 + 2] * lz;
                float scaled = dot * 127.5F + 127.5F;
                int entry = scaled > 0.0F
                                ? (scaled < 255.0F ? static_cast<int>(scaled) : 255)
                                : 0;
                bout[i] = pal_base[entry];
            }
        }
    } else if (want_intensity && !want_normal && !want_env && mnrm != nullptr) {
        /* Fast VFP-register path for SA_SHADE_RAMP / SA_SHADE_LINEAR (Sonic,
         * Tails, NPCs, enemies, items): eliminates per-vertex mode branches
         * and cross-TU ninja_intensity() calls. */
        const float dlx = -shade.diffuse * lx;
        const float dly = -shade.diffuse * ly;
        const float dlz = -shade.diffuse * lz;
        const float amb = shade.ambient;
        float *__restrict iout = intensity_.data();

        if (shade.mode == SA_SHADE_RAMP) {
            for (uint32_t i = 0; i < points; i++) {
                const float px = mpts[i * 3 + 0];
                const float py = mpts[i * 3 + 1];
                const float pz = mpts[i * 3 + 2];

                wout[i * 3 + 0] = w00 * px + w01 * py + w02 * pz + w03;
                wout[i * 3 + 1] = w10 * px + w11 * py + w12 * pz + w13;
                wout[i * 3 + 2] = w20 * px + w21 * py + w22 * pz + w23;
                float prod = mnrm[i * 3 + 0] * dlx + mnrm[i * 3 + 1] * dly +
                             mnrm[i * 3 + 2] * dlz;

                iout[i] = amb + (prod > 0.0F ? prod : 0.0F);
            }
        } else {
            for (uint32_t i = 0; i < points; i++) {
                const float px = mpts[i * 3 + 0];
                const float py = mpts[i * 3 + 1];
                const float pz = mpts[i * 3 + 2];

                wout[i * 3 + 0] = w00 * px + w01 * py + w02 * pz + w03;
                wout[i * 3 + 1] = w10 * px + w11 * py + w12 * pz + w13;
                wout[i * 3 + 2] = w20 * px + w21 * py + w22 * pz + w23;
                iout[i] = amb + (mnrm[i * 3 + 0] * dlx + mnrm[i * 3 + 1] * dly +
                                 mnrm[i * 3 + 2] * dlz);
            }
        }
    } else
#endif
    for (uint32_t i = 0; i < points; i++) {
        const float px = mpts[i * 3 + 0];
        const float py = mpts[i * 3 + 1];
        const float pz = mpts[i * 3 + 2];

        wout[i * 3 + 0] = w00 * px + w01 * py + w02 * pz + w03;
        wout[i * 3 + 1] = w10 * px + w11 * py + w12 * pz + w13;
        wout[i * 3 + 2] = w20 * px + w21 * py + w22 * pz + w23;
        if (want_normal) {
            lit_[i] = 0;
        }
        if (mnrm == nullptr) {
            bout[i] = 0xffffffff;
            oout[i] = 0;
            if (want_intensity) {
                intensity_[i] = 1.0F;
            }
            if (want_normal) {
                normal_[i * 3] = normal_[i * 3 + 1] = normal_[i * 3 + 2] = 0.0F;
            }
            continue;
        }
        const float *n = &mnrm[i * 3];
        float dot = n[0] * lx + n[1] * ly + n[2] * lz;

        if (want_intensity) {
            intensity_[i] = ninja_intensity(shade, dot);
        }
        if (want_palette) {
            /* a dot that is no number takes the first entry */
            float scaled = dot * 127.5F + 127.5F;
            int entry = scaled > 0.0F
                            ? (scaled < 255.0F ? static_cast<int>(scaled) : 255)
                            : 0;
            uint32_t at = offsets + entry * 2;
            /* Palette colors are material-independent until corners are
             * gathered. Convert them once per point to the raster's RGBA,
             * rather than once for each corner that names the point. */
            bout[i] = words != nullptr
                          ? rgba(words[pal * SA_PALETTE_ENTRIES * 2 + entry * 2])
                          : 0;
            oout[i] = words != nullptr && at < WORDS ? rgba(words[at]) : 0;
        }
        if (!want_normal && !want_env) {
            continue;
        }
        /* an env map's uv: the normal turned into view space */
        float wn[3];
        for (int j = 0; j < 3; j++) {
            wn[j] = w[j * 4] * n[0] + w[j * 4 + 1] * n[1] + w[j * 4 + 2] * n[2];
            if (want_normal) {
                normal_[i * 3 + j] = wn[j];
            }
        }
        if (want_env) {
            float vx = v[0] * wn[0] + v[1] * wn[1] + v[2] * wn[2];
            float vy = v[4] * wn[0] + v[5] * wn[1] + v[6] * wn[2];
            env_[i * 2] = vx * 0.5F + 0.5F;
            env_[i * 2 + 1] = vy * 0.5F + 0.5F;
        }
    }
    const uint8_t *at = mesh.sets;
    bool have_point_z = false;
    /* SA1's shade: a meshset under SA_MAT_WHITE leaves the draw's points
     * white for itself and each meshset after it */
    bool white = false;

    for (uint32_t set = 0; set < mesh.meshsets; set++) {
        sa_meshset head;

        memcpy(&head, at, sizeof head);
        const auto *corners =
            reinterpret_cast<const uint16_t *>(at + sizeof head);
        const float *uv =
            head.flags & SA_MESHSET_UV
                ? reinterpret_cast<const float *>(at + meshset_uv_at(head))
                : nullptr;
        at += meshset_bytes(head);
        const sa_material &mat = materials[head.material];
        const bool orig_blended = (mat.flags & SA_MAT_BLEND) != 0;
        bool blended = orig_blended;
        bool cutout = false;

        white = white || (mat.flags & SA_MAT_WHITE) != 0;
#ifdef SA_3DS
        if (skip_opaque_ && !orig_blended) {
            continue;
        }
#endif
        State state;
        uint32_t tex = 0;

        if (mat.flags & SA_MAT_TEXTURE) {
            tex = textures[head.material];
        }
#ifdef SA_3DS
        if (blended && mat.src == SA_BLEND_SRC_ALPHA &&
            mat.dst == SA_BLEND_INV_SRC_ALPHA && mat.alpha == 255 &&
            (shade.mode == SA_SHADE_PALETTE || (mat.diffuse >> 24) == 255)) {
            uint8_t kind = TEX_ALPHA_TRANSLUCENT;

            if (tex == 0) {
                kind = TEX_ALPHA_OPAQUE;
            } else if (tex_alphas_ != nullptr && tex <= tex_alpha_count_) {
                kind = tex_alphas_[tex - 1];
            }
            if (kind == TEX_ALPHA_OPAQUE) {
                blended = false;
            } else if (kind == TEX_ALPHA_CUTOUT) {
                blended = false;
                cutout = true;
            }
        }
#endif
        state.flags = (tex != 0 ? BATCH_TEXTURE : 0) |
                      (mat.flags & SA_MAT_DECAL ? BATCH_DECAL : 0) |
                      (mat.flags & SA_MAT_OFFSET ? BATCH_OFFSET : 0) |
                      (blended ? 0 : BATCH_OPAQUE) |
                      (cutout ? BATCH_CUTOUT : 0) |
                      (shade.mode == SA_SHADE_LIGHTS ? BATCH_NEAR : 0) |
                      static_cast<uint32_t>(shade.fog & 3) << BATCH_FOG_SHIFT;
#ifdef SA_3DS
        if (bounded_world) {
            state.flags |= BATCH_BOUNDED_WORLD;
        }
        if (mesh.bounded_uv && !(mat.flags & SA_MAT_ENV)) {
            state.flags |= BATCH_BOUNDED_UV;
        }
        /* a resident env meshset's batch, which the shader maps */
        if (baking_ && (mat.flags & SA_MAT_ENV)) {
            state.flags |= BATCH_ENV;
        }
#endif
        state.texture = tex;
        state.sample = sample_of(mat.filter, mat.mip_bias) |
                       (mat.flags & SA_MAT_CLAMP_U ? SAMPLE_CLAMP_U : 0) |
                       (mat.flags & SA_MAT_CLAMP_V ? SAMPLE_CLAMP_V : 0) |
                       (mat.flags & SA_MAT_FLIP_U ? SAMPLE_FLIP_U : 0) |
                       (mat.flags & SA_MAT_FLIP_V ? SAMPLE_FLIP_V : 0);
        state.blend = blended ? 1 : 0;
        state.src = blended ? mat.src : static_cast<uint8_t>(SA_BLEND_ONE);
        state.dst = blended ? mat.dst : static_cast<uint8_t>(SA_BLEND_ZERO);
        state.depth = shade.depth;
        state.depth_write = shade.flags & SA_SHADE_NO_DEPTH_WRITE ? 0 : 1;
        state.cull = mat.flags & SA_MAT_CULL ? 1 : 0;
        uint32_t alpha = static_cast<uint32_t>(mat.alpha) << 24;
        bool palette_plain = want_palette && !white &&
                             !(mat.flags & (SA_MAT_CONSTANT | SA_MAT_UNLIT | SA_MAT_ENV));

        /* an opaque meshset's triangles share its state, so they join one
         * batch as add would join them a triangle at a time: the last batch
         * where it holds this state and ends where the list does, else a new
         * one */
        if (!blended && head.corners >= 3 &&
            (batches_.empty() ||
             memcmp(&batches_.back().state, &state, sizeof state) != 0 ||
             batches_.back().first + batches_.back().count != vertices_.size())) {
            Batch fresh;

            fresh.state = state;
            fresh.first = static_cast<uint32_t>(vertices_.size());
            batches_.push_back(fresh);
        }
        uint32_t run_first = static_cast<uint32_t>(vertices_.size());
        const uint32_t corner_count = head.corners - head.corners % 3;

        /* Make each meshset's whole span before gathering its corners.
         * Blended corners go directly into the sort's triangle records;
         * opaque corners already have their final output order. */
        /* how this meshset's corners take their colors, worked once for
         * them all, as the chain of the shade's mode and the material's
         * flags gave it for each corner. a draw with lights lights a point
         * once for each material; one with no lights, or an unlit material,
         * takes the material's color */
        const bool unlit = (mat.flags & SA_MAT_UNLIT) != 0;
        const CornerColor color =
            shade.mode == SA_SHADE_LIGHTS
                ? (lights == nullptr || unlit ? CORNER_DIFFUSE : CORNER_LIT)
            : shade.mode == SA_SHADE_LINEAR && unlit ? CORNER_DIFFUSE
            : shade.mode != SA_SHADE_PALETTE           ? CORNER_SCALED
            : (mat.flags & SA_MAT_CONSTANT)            ? CORNER_CONSTANT
            : blended && (unlit || white)              ? CORNER_ALPHA_WHITE
            : blended                                  ? CORNER_ALPHA
            : white                                    ? CORNER_WHITE
                                                       : CORNER_PLAIN;
        const bool texel_offset = shade.mode == SA_SHADE_PALETTE && unlit &&
                                  (mat.flags & SA_MAT_TEXTURE) != 0;
        const bool env = (mat.flags & SA_MAT_ENV) != 0;
        const uint32_t diffuse = mat.diffuse;
        const uint32_t lit_mark = head.material + 1U;
        const uint32_t constant_base = alpha | (tint & 0xffffff);
        uint32_t blend_first = static_cast<uint32_t>(blend_list_.size());
        bool dense_blend_z = false;
#ifdef SA_3DS
        uint16_t blend_state_idx = blended ? add_blend_state(state) : 0;
        uint32_t pool_first = 0;
        const bool pool_persistent = (key != 0) && ((d.instance & SA_INSTANCE_SCENE) != 0);
        const uint32_t tri_n = corner_count / 3;
        constexpr uint32_t COMPACT_MAX_TRIS = 64;
        constexpr uint32_t RUN_MAX_TRIS = 32;
        const bool try_compact = blended && tri_n >= 2 && tri_n <= COMPACT_MAX_TRIS;
        const bool try_runs = blended && tri_n > COMPACT_MAX_TRIS;
        float tri_z_buf[COMPACT_MAX_TRIS];
        float z_min = INFINITY, z_max = -INFINITY, z_sum = 0.0F;
        float cx_sum = 0.0F, cy_sum = 0.0F, cz_sum = 0.0F;
        uint32_t run_start = 0, run_count = 0;
        float run_z_min = 0.0F, run_z_max = 0.0F, run_z_sum = 0.0F;
        float run_cx = 0.0F, run_cy = 0.0F, run_cz = 0.0F;
        auto flush_blend_run = [&]() {
            if (run_count == 0) {
                return;
            }
            const float inv_r = 1.0F / static_cast<float>(run_count);

            if (pool_persistent && run_count > 1) {
                blend_pool_centers_[pool_first + run_start] =
                    BlendCenter{run_cx * inv_r, run_cy * inv_r, run_cz * inv_r};
            }
            blend_list_.push_back(BlendTriangle{
                pool_persistent ? (pool_first + run_start)
                                : ((pool_first + run_start) | BLEND_POOL_FRAME_BIT),
                run_z_sum * inv_r, blend_state_idx, static_cast<uint16_t>(run_count)});
            run_count = 0;
        };
#endif

        if (blended) {
#ifdef SA_3DS
            if (!try_compact && !try_runs) {
                blend_list_.resize(blend_list_.size() + tri_n);
            }
            if (pool_persistent) {
                pool_first = static_cast<uint32_t>(blend_pool_verts_.size());
                blend_pool_verts_.resize(pool_first + tri_n);
                blend_pool_centers_.resize(pool_first + tri_n);
            } else {
                pool_first = static_cast<uint32_t>(blend_frame_verts_.size());
                blend_frame_verts_.resize(pool_first + tri_n);
            }
            blend_tri_total_ += tri_n;
#else
            blend_list_.resize(blend_list_.size() + corner_count / 3);
#endif
            if (points > 0 && points <= corner_count / 2) {
                if (!have_point_z) {
                    if (point_z_.size() < points) {
                        point_z_.resize(points);
                    }
                    const float *wpts = world_.data();
                    float *pz = point_z_.data();

                    for (uint32_t pi = 0; pi < points; pi++) {
                        pz[pi] = view_z(&wpts[pi * 3]);
                    }
                    have_point_z = true;
                }
                dense_blend_z = true;
            }
        } else {
            vertices_.resize(vertices_.size() + corner_count);
        }
        for (uint32_t c = 0; c + 2 < head.corners; c += 3) {
#ifdef SA_3DS
            Vertex *tri = blended ? (pool_persistent
                                         ? blend_pool_verts_[pool_first + c / 3].corners
                                         : blend_frame_verts_[pool_first + c / 3].corners)
                                  : vertices_.data() + run_first + c;
#else
            Vertex *tri = blended ? blend_list_[blend_first + c / 3].corners
                                  : vertices_.data() + run_first + c;
#endif

            if (palette_plain) {
                if (blended) {
                    palette_triangle<true>(tri, corners + c,
                                           uv != nullptr ? uv + c * 2 : nullptr,
                                           world_.data(), base_.data(), offset_.data(), alpha);
                } else {
                    palette_triangle<false>(tri, corners + c,
                                            uv != nullptr ? uv + c * 2 : nullptr,
                                            world_.data(), base_.data(), offset_.data());
                }
            } else if (color == CORNER_SCALED && !env && !want_palette) {
                /* Hoisted inline fast path for SA_SHADE_RAMP / SA_SHADE_LINEAR
                 * triangles: avoids per-corner switch, cross-TU ninja_scaled()
                 * call, and unused base_/offset_ reads. */
                const float *__restrict wp = world_.data();
                const float *__restrict ip = intensity_.data();
                const uint32_t d_a = diffuse & 0xff000000U;
                const uint32_t d_r = (diffuse >> 16) & 0xffU;
                const uint32_t d_g = (diffuse >> 8) & 0xffU;
                const uint32_t d_b = diffuse & 0xffU;

                for (int k = 0; k < 3; k++) {
                    uint32_t i = corners[c + k];
                    Vertex &out = tri[k];
                    float inten = ip[i];
                    float held = inten > 0.0F ? (inten < 1.0F ? inten : 1.0F) : 0.0F;
                    uint32_t sc = static_cast<uint32_t>(held * 255.0F);
                    uint32_t vr = d_r * sc;
                    uint32_t vg = d_g * sc;
                    uint32_t vb = d_b * sc;
                    uint32_t sr = (vr + 1U + (vr >> 8)) >> 8;
                    uint32_t sg = (vg + 1U + (vg >> 8)) >> 8;
                    uint32_t sb = (vb + 1U + (vb >> 8)) >> 8;

                    out.at[0] = wp[i * 3 + 0];
                    out.at[1] = wp[i * 3 + 1];
                    out.at[2] = wp[i * 3 + 2];
                    out.base = d_a | (sb << 16) | (sg << 8) | sr;
#ifndef SA_3DS
                    out.offset = 0;
#endif
                    if (uv != nullptr) {
                        out.uv[0] = uv[(c + k) * 2];
                        out.uv[1] = uv[(c + k) * 2 + 1];
                    } else {
                        out.uv[0] = 0.0F;
                        out.uv[1] = 0.0F;
                    }
                }
            } else {
                for (int k = 0; k < 3; k++) {
                    uint32_t i = corners[c + k];
                    Vertex &out = tri[k];
                    uint32_t b = base_[i];
                    uint32_t o = offset_[i];

                    memcpy(out.at, &world_[i * 3], sizeof out.at);
                    switch (color) {
                    case CORNER_LIT:
                        /* a point is lit once for each material, as
                         * njModel.c's lit_key keeps it */
                        if (lit_[i] != lit_mark) {
                            ninja_lit(*lights, mat, &world_[i * 3],
                                      &normal_[i * 3], base_[i], offset_[i]);
                            lit_[i] = lit_mark;
                        }
                        b = base_[i];
                        o = offset_[i];
                        break;
                    case CORNER_DIFFUSE:
                        b = diffuse;
                        o = 0;
                        break;
                    case CORNER_SCALED:
                        b = ninja_scaled(diffuse, intensity_[i]);
                        o = 0;
                        break;
                    case CORNER_CONSTANT:
                        b = constant_base;
                        break;
                    case CORNER_ALPHA_WHITE:
                        b = alpha | 0xffffff;
                        break;
                    case CORNER_ALPHA:
                        b = alpha | (b & 0xffffff);
                        break;
                    case CORNER_WHITE:
                        b |= 0xffffff;
                        break;
                    case CORNER_PLAIN:
                        break;
                    }
#ifndef SA_3DS
                    if (texel_offset) {
                        uint32_t word = SA_PALETTES * SA_PALETTE_ENTRIES * 2 + i;
                        o = word < WORDS ? rgba(words[word]) : 0;
                    }
                    out.offset = want_palette ? o : rgba(o);
#else
                    (void)texel_offset;
                    (void)o;
#endif
                    out.base = want_palette ? b : rgba(b);
                    if (env) {
                        out.uv[0] = env_[i * 2];
                        out.uv[1] = env_[i * 2 + 1];
                    } else if (uv != nullptr) {
                        out.uv[0] = uv[(c + k) * 2];
                        out.uv[1] = uv[(c + k) * 2 + 1];
                    } else {
                        out.uv[0] = 0.0F;
                        out.uv[1] = 0.0F;
                    }
                }
            }
#ifdef SA_3DS
            if (baking_ && !blended) {
                bake_points_.push_back(corners[c]);
                bake_points_.push_back(corners[c + 1]);
                bake_points_.push_back(corners[c + 2]);
            }
#endif
            if (blended) {
                const uint32_t ti = c / 3;
                float tz;

                if (dense_blend_z) {
                    const float *pz = point_z_.data();

                    tz = (pz[corners[c]] + pz[corners[c + 1]] + pz[corners[c + 2]]) *
                         (1.0F / 3.0F);
                } else {
                    tz = (view_z(tri[0].at) + view_z(tri[1].at) + view_z(tri[2].at)) *
                         (1.0F / 3.0F);
                }
#ifdef SA_3DS
                float tx = 0.0F, ty = 0.0F, tzc = 0.0F;

                if (pool_persistent) {
                    const uint32_t pidx = pool_first + ti;
                    const float third = 1.0F / 3.0F;

                    tx = (tri[0].at[0] + tri[1].at[0] + tri[2].at[0]) * third;
                    ty = (tri[0].at[1] + tri[1].at[1] + tri[2].at[1]) * third;
                    tzc = (tri[0].at[2] + tri[1].at[2] + tri[2].at[2]) * third;
                    blend_pool_centers_[pidx] = BlendCenter{tx, ty, tzc};
                    if (try_compact) {
                        cx_sum += tx;
                        cy_sum += ty;
                        cz_sum += tzc;
                    }
                }
                if (try_compact) {
                    tri_z_buf[ti] = tz;
                    if (tz < z_min) {
                        z_min = tz;
                    }
                    if (tz > z_max) {
                        z_max = tz;
                    }
                    z_sum += tz;
                } else if (try_runs) {
                    if (run_count == 0) {
                        run_start = ti;
                        run_count = 1;
                        run_z_min = run_z_max = run_z_sum = tz;
                        run_cx = tx;
                        run_cy = ty;
                        run_cz = tzc;
                    } else {
                        const float nz_min = tz < run_z_min ? tz : run_z_min;
                        const float nz_max = tz > run_z_max ? tz : run_z_max;
                        const float nz_sum = run_z_sum + tz;
                        const float nz_span = nz_max - nz_min;
                        const float nz_avg = nz_sum / static_cast<float>(run_count + 1);

                        if (run_count < RUN_MAX_TRIS &&
                            (nz_span <= 2.5F ||
                             (fabsf(nz_avg) > 40.0F && nz_span <= 0.06F * fabsf(nz_avg)))) {
                            run_count++;
                            run_z_min = nz_min;
                            run_z_max = nz_max;
                            run_z_sum = nz_sum;
                            run_cx += tx;
                            run_cy += ty;
                            run_cz += tzc;
                        } else {
                            flush_blend_run();
                            run_start = ti;
                            run_count = 1;
                            run_z_min = run_z_max = run_z_sum = tz;
                            run_cx = tx;
                            run_cy = ty;
                            run_cz = tzc;
                        }
                    }
                } else {
                    BlendTriangle &t = blend_list_[blend_first + ti];

                    t.pool_idx = pool_persistent
                                     ? (pool_first + ti)
                                     : ((pool_first + ti) | BLEND_POOL_FRAME_BIT);
                    t.own_z = tz;
                    t.state_idx = blend_state_idx;
                    t.count = 1;
                }
#else
                BlendTriangle &t = blend_list_[blend_first + ti];

                t.state = state;
                t.draw_z = draw_z;
                t.screen = false;
                t.own_z = tz;
#endif
            }
            triangle_count_++;
        }
#ifdef SA_3DS
        if (try_runs) {
            flush_blend_run();
        } else if (try_compact) {
            const float inv_n = 1.0F / static_cast<float>(tri_n);
            const float z_avg = z_sum * inv_n;
            const float z_span = z_max - z_min;

            if (z_span <= 14.0F || z_span <= 0.12F * fabsf(z_avg)) {
                /* Compact blended meshset: emit ONE BlendSpan so all tri_n
                 * triangles stay contiguous in one draw call. */
                if (pool_persistent) {
                    blend_pool_centers_[pool_first] =
                        BlendCenter{cx_sum * inv_n, cy_sum * inv_n, cz_sum * inv_n};
                }
                blend_list_.push_back(BlendTriangle{
                    pool_persistent ? pool_first : (pool_first | BLEND_POOL_FRAME_BIT),
                    z_avg, blend_state_idx, static_cast<uint16_t>(tri_n)});
            } else {
                /* Depth-spanning meshset: coalesce consecutive co-depth strip
                 * triangles into tight local runs while preserving front-to-back
                 * sorting across depth jumps. */
                for (uint32_t ti = 0; ti < tri_n; ti++) {
                    const float tz = tri_z_buf[ti];
                    float tx = 0.0F, ty = 0.0F, tzc = 0.0F;

                    if (pool_persistent) {
                        const BlendCenter &c0 = blend_pool_centers_[pool_first + ti];
                        tx = c0.x;
                        ty = c0.y;
                        tzc = c0.z;
                    }
                    if (run_count == 0) {
                        run_start = ti;
                        run_count = 1;
                        run_z_min = run_z_max = run_z_sum = tz;
                        run_cx = tx;
                        run_cy = ty;
                        run_cz = tzc;
                    } else {
                        const float nz_min = tz < run_z_min ? tz : run_z_min;
                        const float nz_max = tz > run_z_max ? tz : run_z_max;
                        const float nz_sum = run_z_sum + tz;
                        const float nz_span = nz_max - nz_min;
                        const float nz_avg = nz_sum / static_cast<float>(run_count + 1);

                        if (run_count < RUN_MAX_TRIS &&
                            (nz_span <= 2.5F ||
                             (fabsf(nz_avg) > 40.0F && nz_span <= 0.06F * fabsf(nz_avg)))) {
                            run_count++;
                            run_z_min = nz_min;
                            run_z_max = nz_max;
                            run_z_sum = nz_sum;
                            run_cx += tx;
                            run_cy += ty;
                            run_cz += tzc;
                        } else {
                            flush_blend_run();
                            run_start = ti;
                            run_count = 1;
                            run_z_min = run_z_max = run_z_sum = tz;
                            run_cx = tx;
                            run_cy = ty;
                            run_cz = tzc;
                        }
                    }
                }
                flush_blend_run();
            }
        }
#endif
        if (!blended && corner_count != 0) {
            batches_.back().count += corner_count;
        }
        if (key != 0 && !blended && vertices_.size() > run_first) {
            runs_.push_back(Run{state, run_first,
                                static_cast<uint32_t>(vertices_.size()) - run_first});
        }
    }
    if (key != 0) {
        placing.run_count = static_cast<uint32_t>(runs_.size()) - placing.runs;
        placing.blend_count = static_cast<uint32_t>(blend_list_.size()) - placing.blends;
#ifdef SA_3DS
        placing.blend_tris = blend_tri_total_ - placing.blend_tris;
#endif
        placing.triangles = triangle_count_ - placing.triangles;
        placings_.push_back(placing);
        keys_.add(key, static_cast<uint32_t>(placings_.size() - 1));
    }
}

void Scene::sprite(const sa_sprite &s, uint32_t texture, uint32_t view)
{
    const Lens *lens = s.flags & SA_SPRITE_SCREEN ? nullptr : carried(view);

    if (lens == nullptr) {
        placed(s, texture);
        return;
    }
    sa_sprite there = s;

    carry_matrix(lens->carry, s.object_to_world, there.object_to_world);
    placed(there, texture);
}

void Scene::placed(const sa_sprite &s, uint32_t texture)
{
    const float *w = s.object_to_world;
    const float *v = look();
    bool blended = (s.flags & SA_SPRITE_ALPHA) != 0;
    State state;
    float x[2] = {s.corner[0][0], s.corner[1][0]};
    float y[2] = {s.corner[0][1], s.corner[1][1]};
    float u[2] = {s.uv[0][0], s.uv[1][0]};
    float t[2] = {s.uv[0][1], s.uv[1][1]};
    float sine = sinf(s.angle);
    float cosine = cosf(s.angle);
    Vertex quad[4];

    if (s.flags & SA_SPRITE_HFLIP) {
        float swap = u[0];
        u[0] = u[1];
        u[1] = swap;
    }
    if (s.flags & SA_SPRITE_VFLIP) {
        float swap = t[0];
        t[0] = t[1];
        t[1] = swap;
    }
    state.flags = (texture != 0 ? BATCH_TEXTURE : 0) |
                  (blended ? 0 : BATCH_OPAQUE) |
                  static_cast<uint32_t>(s.fog & 3) << BATCH_FOG_SHIFT;
    state.texture = texture;
    state.sample = sample_of(s.filter, ADJUST_ONE);
    state.blend = blended ? 1 : 0;
    state.src = blended ? s.src : static_cast<uint8_t>(SA_BLEND_ONE);
    state.dst = blended ? s.dst : static_cast<uint8_t>(SA_BLEND_ZERO);
    state.depth = s.depth;
    float world[3];
    for (int j = 0; j < 3; j++) {
        world[j] = w[j * 4] * s.at[0] + w[j * 4 + 1] * s.at[1] +
                   w[j * 4 + 2] * s.at[2] + w[j * 4 + 3];
    }
    float view[3];
    for (int j = 0; j < 3; j++) {
        view[j] = v[j * 4] * world[0] + v[j * 4 + 1] * world[1] +
                  v[j * 4 + 2] * world[2] + v[j * 4 + 3];
    }
    bool screen = (s.flags & SA_SPRITE_SCREEN) != 0;
    bool facing = !screen && (s.flags & SA_SPRITE_SCALE) != 0;
    /* njDrawSprite2D's depth, with bias as Ninja's pri: 1/z is 1 where pri
     * is over -1, else -1/pri */
    float screen_z = 1.0F > -s.bias ? 1.0F : -s.bias;
    if (screen) {
        state.flags |= BATCH_SCREEN;
#ifdef SA_3DS
        if (s.flags & SA_SPRITE_HUD) {
            state.flags |= BATCH_SPRITE_2D;
        }
#endif
    }
    if (facing) {
        /* Ninja sends a facing sprite whole, or drops it where its z lies
         * outside the view's clips */
        float z = view[2] + s.bias;
        float far = picture_.view.far_z;
        if (!(z >= picture_.view.near_z) || (far > 0.0F && z > far)) {
            return;
        }
        state.flags |= BATCH_SCREEN;
#ifdef SA_3DS
        state.flags |= BATCH_FACING;
#endif
    }
    /* the corners in the order engine/sa1/sprites.c's sprite_corners gives
     * them */
    for (int k = 0; k < 4; k++) {
        float cx = x[k >> 1] * s.scale[0];
        float cy = y[k & 1] * s.scale[1];
        float rx = cx;
        float ry = cy;
        Vertex &out = quad[k];

        if (s.flags & SA_SPRITE_ANGLE) {
            rx = cx * cosine - cy * sine;
            ry = cx * sine + cy * cosine;
        }
        if (screen) {
            /* the turned corner's pixel, placed on the screen by the
             * matrix's first two rows */
            float px = s.at[0] + rx;
            float py = s.at[1] + ry;
            out.at[0] = w[0] * px + w[1] * py + w[3];
            out.at[1] = w[4] * px + w[5] * py + w[7];
            out.at[2] = screen_z;
        } else if (facing) {
            /* Ninja scales the corner by the screen's distance over z, and x
             * by the picture's aspect too. focal over z is that scale, as
             * Ninja's y aspect is 1 */
            out.at[0] = picture_.view.focal[0] * view[0] / view[2] +
                        picture_.view.center[0] +
                        rx * (picture_.view.focal[0] / view[2]);
            out.at[1] = picture_.view.focal[1] * view[1] / view[2] +
                        picture_.view.center[1] +
                        ry * (picture_.view.focal[1] / view[2]);
            out.at[2] = view[2] + s.bias;
        } else {
            float p[3] = {s.at[0] + rx, s.at[1] + ry, s.at[2]};
            for (int j = 0; j < 3; j++) {
                out.at[j] = w[j * 4] * p[0] + w[j * 4 + 1] * p[1] +
                            w[j * 4 + 2] * p[2] + w[j * 4 + 3];
            }
        }
        out.uv[0] = u[k >> 1];
        out.uv[1] = t[k & 1];
        out.base = rgba(s.flags & SA_SPRITE_COLOR ? s.color : 0xffffffff);
#ifndef SA_3DS
        out.offset = 0;
#endif
    }
    Vertex tris[6] = {quad[0], quad[1], quad[2], quad[2], quad[1], quad[3]};
    if (blended) {
        float z = screen ? screen_z : facing ? view[2] + s.bias : view[2];
#ifdef SA_3DS
        uint16_t sidx = add_blend_state(state);
        uint16_t cnt = static_cast<uint16_t>(2U | (screen ? BLEND_SCREEN_BIT : 0U));

        blend_list_.push_back(BlendTriangle{push_frame_blend_quad(tris), z, sidx, cnt});
        blend_tri_total_ += 2;
#else
        blend_list_.push_back(
            BlendTriangle{state, {tris[0], tris[1], tris[2]}, z, z, screen});
        blend_list_.push_back(
            BlendTriangle{state, {tris[3], tris[4], tris[5]}, z, z, screen});
#endif
    } else {
        add(vertices_, batches_, state, tris, 6);
    }
    triangle_count_ += 2;
}

void Scene::triangles(const sa_triangles &t, const sa_point *points,
                      uint32_t texture, uint32_t view)
{
    const Lens *lens = t.flags & SA_TRIANGLES_SCREEN ? nullptr : carried(view);

    if (lens == nullptr) {
        placed(t, points, texture);
        return;
    }
    sa_triangles there = t;

    carry_matrix(lens->carry, t.object_to_world, there.object_to_world);
    placed(there, points, texture);
}

void Scene::placed(const sa_triangles &t, const sa_point *points,
                   uint32_t texture)
{
    const float *w = t.object_to_world;
    bool blended = (t.flags & SA_TRIANGLES_BLEND) != 0;
    bool screen = (t.flags & SA_TRIANGLES_SCREEN) != 0;
    uint32_t tex = t.flags & SA_TRIANGLES_TEXTURE ? texture : 0;
    State state;

    state.flags = (tex != 0 ? BATCH_TEXTURE : 0) |
                  (blended ? 0 : BATCH_OPAQUE) | (screen ? BATCH_SCREEN : 0) |
                  static_cast<uint32_t>(t.fog & 3) << BATCH_FOG_SHIFT;
    state.texture = tex;
    state.sample = sample_of(t.filter, ADJUST_ONE);
    state.blend = blended ? 1 : 0;
    state.src = blended ? t.src : static_cast<uint8_t>(SA_BLEND_ONE);
    state.dst = blended ? t.dst : static_cast<uint8_t>(SA_BLEND_ZERO);
    state.depth = t.depth;
    if (t.form == SA_TRIANGLES_LINES) {
        lines(t, points, state);
        return;
    }
    for (uint32_t i = 0; i < t.count; i++) {
        uint32_t corner[3];
        triangle_corners(t.form, i, corner);
        Vertex tri[3];
        for (int k = 0; k < 3; k++) {
            const sa_point &p = points[corner[k]];
            Vertex &out = tri[k];
            for (int j = 0; j < 3; j++) {
                out.at[j] = screen
                                ? p.at[j]
                                : w[j * 4] * p.at[0] + w[j * 4 + 1] * p.at[1] +
                                      w[j * 4 + 2] * p.at[2] + w[j * 4 + 3];
            }
            out.uv[0] = p.uv[0];
            out.uv[1] = p.uv[1];
            out.base = rgba(p.color);
#ifndef SA_3DS
            out.offset = 0;
#endif
        }
        if (blended) {
            float z = screen
                          ? (tri[0].at[2] + tri[1].at[2] + tri[2].at[2]) / 3.0F
                          : (view_z(tri[0].at) + view_z(tri[1].at) +
                             view_z(tri[2].at)) /
                                3.0F;
#ifdef SA_3DS
            uint16_t sidx = add_blend_state(state);
            uint16_t cnt = static_cast<uint16_t>(1U | (screen ? BLEND_SCREEN_BIT : 0U));

            blend_list_.push_back(BlendTriangle{push_frame_blend_verts(tri), z, sidx, cnt});
            blend_tri_total_++;
#else
            blend_list_.push_back(
                BlendTriangle{state, {tri[0], tri[1], tri[2]}, z, z, screen});
#endif
        } else {
            add(vertices_, batches_, state, tri, 3);
        }
        triangle_count_++;
    }
}

/* njDrawLine3D's lines, as Ninja sends them. a line's strip reaches
 * LINE_SIDE pixels to one side and twice that to the other */
void Scene::lines(const sa_triangles &t, const sa_point *points,
                  const State &state)
{
    constexpr float LINE_SIDE = 0.525F;
    const float *w = t.object_to_world;
    const float *v = look();
    const float near = picture_.view.near_z;
    bool blended = (t.flags & SA_TRIANGLES_BLEND) != 0;

    for (uint32_t i = 0; i < t.count; i++) {
        float view[2][3];
        float uv[2][2];
        uint32_t color[2];
        for (int k = 0; k < 2; k++) {
            const sa_point &p = points[2 * i + k];
            float world[3];
            for (int j = 0; j < 3; j++) {
                world[j] = w[j * 4] * p.at[0] + w[j * 4 + 1] * p.at[1] +
                           w[j * 4 + 2] * p.at[2] + w[j * 4 + 3];
            }
            for (int j = 0; j < 3; j++) {
                view[k][j] = v[j * 4] * world[0] + v[j * 4 + 1] * world[1] +
                             v[j * 4 + 2] * world[2] + v[j * 4 + 3];
            }
            uv[k][0] = p.uv[0];
            uv[k][1] = p.uv[1];
            color[k] = p.color;
        }
        if (view[0][2] < near && view[1][2] < near) {
            continue;
        }
        for (int k = 0; k < 2; k++) {
            if (view[k][2] < near) {
                /* the line's other end, which lies past the plane */
                const float *kept = view[1 - k];
                float f = (near - kept[2]) / (view[k][2] - kept[2]);
                for (int j = 0; j < 3; j++) {
                    view[k][j] = kept[j] + (view[k][j] - kept[j]) * f;
                }
                uv[k][0] = uv[1 - k][0] + (uv[k][0] - uv[1 - k][0]) * f;
                uv[k][1] = uv[1 - k][1] + (uv[k][1] - uv[1 - k][1]) * f;
            }
        }
        float x[2];
        float y[2];
        for (int k = 0; k < 2; k++) {
            x[k] = picture_.view.focal[0] * view[k][0] / view[k][2] +
                   picture_.view.center[0];
            y[k] = picture_.view.focal[1] * view[k][1] / view[k][2] +
                   picture_.view.center[1];
        }
        float dx = x[0] - x[1];
        float dy = y[0] - y[1];
        float length = sqrtf(dx * dx + dy * dy);
        if (!(length > 0.0F)) {
            continue;
        }
        float side[2] = {dy / length * LINE_SIDE, -dx / length * LINE_SIDE};
        Vertex strip[4];
        for (int c = 0; c < 4; c++) {
            int k = c & 1;
            float reach = c < 2 ? -1.0F : 2.0F;
            Vertex &out = strip[c];
            out.at[0] = x[k] + side[0] * reach;
            out.at[1] = y[k] + side[1] * reach;
            out.at[2] = view[k][2];
            out.uv[0] = uv[k][0];
            out.uv[1] = uv[k][1];
            out.base = rgba(color[k]);
#ifndef SA_3DS
            out.offset = 0;
#endif
        }
        State screen = state;
        screen.flags |= BATCH_SCREEN;
        Vertex tris[6] = {strip[0], strip[1], strip[2],
                          strip[1], strip[2], strip[3]};
        if (blended) {
            float z = (view[0][2] + view[1][2]) / 2.0F;
#ifdef SA_3DS
            uint16_t sidx = add_blend_state(screen);
            blend_list_.push_back(BlendTriangle{push_frame_blend_quad(tris), z, sidx, 2});
            blend_tri_total_ += 2;
#else
            blend_list_.push_back(BlendTriangle{
                screen, {tris[0], tris[1], tris[2]}, z, z, false});
            blend_list_.push_back(BlendTriangle{
                screen, {tris[3], tris[4], tris[5]}, z, z, false});
#endif
        } else {
            add(vertices_, batches_, screen, tris, 6);
        }
        triangle_count_ += 2;
    }
}

#ifdef SA_3DS
/* the most a picture held, for sizing the scene's lists: vertices before
 * and after the blend list joins them, blend triangles, batches and
 * triangles (engine/3ds/main.c's report reads and clears them) */
extern "C" uint32_t sa3ds_scene_peaks[5];
uint32_t sa3ds_scene_peaks[5];
static void peak(uint32_t i, size_t n)
{
    if (n > sa3ds_scene_peaks[i]) {
        sa3ds_scene_peaks[i] = static_cast<uint32_t>(n);
    }
}
#endif

#ifdef SA_3DS
void Scene::finish_sort_only()
{
    peak(0, vertices_.size());
    peak(2, blend_tri_total_);
    peak(4, triangle_count_);
    peak(1, vertices_.size() + 3 * blend_tri_total_);
    peak(3, batches_.size());

    bool by_own = blend_ == SA_PC_BLEND_TRIANGLE || blend_ == SA_PC_BLEND_DRAW;
    const size_t n = blend_list_.size();

    blend_keys_.resize(n);
    if (n == 0) {
        return;
    }
    if (n < 256) {
        for (uint32_t i = 0; i < n; i++) {
            const BlendTriangle &t = blend_list_[i];
            const bool scr = (t.count & BLEND_SCREEN_BIT) != 0;
            float z = scr || by_own ? t.own_z : 0.0F;

            blend_keys_[i] =
                blend_order_key(z == z ? z : -INFINITY, i, scr, t.state_idx);
        }
        std::sort(blend_keys_.begin(), blend_keys_.end());
        return;
    }
    /* Partition 3D (!screen) triangles from screen triangles: screen triangles
     * always sort after 3D (bit 63 == 1), and 3D triangles have bits 31..44
     * constant due to 14-bit depth bucketing, so only TWO 9-bit radix passes
     * (bits 45..53 and 54..62) are needed instead of four! */
    uint32_t c0[512] = {}, c1[512] = {};
    uint64_t *keys = blend_keys_.data();
    const BlendTriangle *bl = blend_list_.data();
    size_t n3d = 0;

    screen_keys_.clear();
    for (uint32_t i = 0; i < n; i++) {
        const BlendTriangle &t = bl[i];
        const bool scr = (t.count & BLEND_SCREEN_BIT) != 0;
        float z = scr || by_own ? t.own_z : 0.0F;
        uint64_t k = blend_order_key(z == z ? z : -INFINITY, i, scr);

        if (scr) {
            screen_keys_.push_back(k);
        } else {
            keys[n3d++] = k;
            uint32_t hi = static_cast<uint32_t>(k >> 32);

            c0[(hi >> 13) & 0x1ffU]++;
            c1[(hi >> 22) & 0x1ffU]++;
        }
    }
    if (n3d > 1) {
        blend_scratch_.resize(n3d);
        uint64_t *src = blend_keys_.data();
        uint64_t *dst = blend_scratch_.data();

        auto prefix_needed = [&](uint32_t *counts, uint32_t buckets) -> bool {
            uint32_t sum = 0;

            for (uint32_t b = 0; b < buckets; b++) {
                uint32_t count = counts[b];

                if (count == n3d) {
                    return false;
                }
                counts[b] = sum;
                sum += count;
            }
            return true;
        };
        if (prefix_needed(c0, 512)) {
            for (size_t i = 0; i < n3d; i++) {
                uint64_t k = src[i];
                uint32_t d = (static_cast<uint32_t>(k >> 32) >> 13) & 0x1ffU;

                dst[c0[d]++] = k;
            }
            std::swap(src, dst);
        }
        if (prefix_needed(c1, 512)) {
            for (size_t i = 0; i < n3d; i++) {
                uint64_t k = src[i];
                uint32_t d = (static_cast<uint32_t>(k >> 32) >> 22) & 0x1ffU;

                dst[c1[d]++] = k;
            }
            std::swap(src, dst);
        }
        if (src != blend_keys_.data()) {
            memcpy(blend_keys_.data(), src, n3d * sizeof(uint64_t));
        }
    }
    if (!screen_keys_.empty()) {
        std::sort(screen_keys_.begin(), screen_keys_.end());
        memcpy(blend_keys_.data() + n3d, screen_keys_.data(),
               screen_keys_.size() * sizeof(uint64_t));
    }
}
#endif

void Scene::finish()
{
#ifdef SA_3DS
    peak(0, vertices_.size());
    peak(2, blend_list_.size());
    peak(4, triangle_count_);
    struct After {
        Scene &s;
        ~After()
        {
            peak(1, s.vertices_.size());
            peak(3, s.batches_.size());
        }
    } after{*this};
#endif
    /* the PowerVR's lists in order: opaque, then blend. a host's sort goes
     * from the farthest, and keeps the draws' order in a tie */
    if (blend_ == SA_PC_BLEND_PIXEL) {
        for (const BlendTriangle &t : blend_list_) {
#ifdef SA_3DS
            const uint32_t tri_cnt = t.count & 0x7fffU;
            const BlendVerts *vc = (t.pool_idx & BLEND_POOL_FRAME_BIT)
                                       ? &blend_frame_verts_[t.pool_idx & 0x7fffffffU]
                                       : &blend_pool_verts_[t.pool_idx];
            for (uint32_t ti = 0; ti < tri_cnt; ti++) {
                add(vertices_, batches_, blend_states_[t.state_idx], vc[ti].corners, 3);
            }
#else
            add(vertices_, batches_, t.state, t.corners, 3);
#endif
        }
        if (!reuse_) {
            blend_list_.clear();
        }
        return;
    }
#ifndef SA_3DS
    bool by_draw = blend_ == SA_PC_BLEND_DRAW;
    bool by_own = blend_ == SA_PC_BLEND_TRIANGLE;
#else
    bool by_own = blend_ == SA_PC_BLEND_TRIANGLE || blend_ == SA_PC_BLEND_DRAW;
#endif

    /* each triangle's key: a screen's triangle sorts by its own z, and
     * another by its draw's or its own as the blend says, or keeps its
     * place. a tie keeps the draws' order, the triangle's place deciding, as
     * a stable sort of the triangles does. the keys sort as plain numbers
     * (blend_order_key), where a comparison of floats took the drawing's
     * core 2 ms a vsync at Ice Cap's 2,000 triangles */
    static_assert(MOST_TRIANGLES < 0x80000000U,
                  "a blend key needs a bit beyond the triangle index");
    const size_t n = blend_list_.size();

    blend_keys_.resize(n);
    if (n < 256) {
        for (uint32_t i = 0; i < n; i++) {
            const BlendTriangle &t = blend_list_[i];
#ifdef SA_3DS
            const bool scr = (t.count & BLEND_SCREEN_BIT) != 0;
            float z = scr || by_own ? t.own_z : 0.0F;
            blend_keys_[i] = blend_order_key(z == z ? z : -INFINITY, i, scr);
#else
            float z = t.screen ? t.own_z : by_draw ? t.draw_z : by_own ? t.own_z : 0.0F;

            /* a z that is no number would leave the order no order at all */
            blend_keys_[i] = blend_order_key(z == z ? z : -INFINITY, i, t.screen);
#endif
        }
        std::sort(blend_keys_.begin(), blend_keys_.end());
    } else {
        /* Bits 0..30 are the strictly increasing insertion index, so four stable
         * radix passes over the high 33 bits (9 + 8 + 8 + 8) produce the exact
         * unsigned order of std::sort in O(n) time. Fuse all four histograms
         * into the key generation loop and use 32-bit word ops for ARM11. */
        uint32_t c0[512] = {}, c1[256] = {}, c2[256] = {}, c3[256] = {};
        uint64_t *keys = blend_keys_.data();
        const BlendTriangle *bl = blend_list_.data();

        for (uint32_t i = 0; i < n; i++) {
            const BlendTriangle &t = bl[i];
#ifdef SA_3DS
            const bool scr = (t.count & BLEND_SCREEN_BIT) != 0;
            float z = scr || by_own ? t.own_z : 0.0F;
            uint64_t k = blend_order_key(z == z ? z : -INFINITY, i, scr);
#else
            float z = t.screen ? t.own_z : by_draw ? t.draw_z : by_own ? t.own_z : 0.0F;
            uint64_t k = blend_order_key(z == z ? z : -INFINITY, i, t.screen);
#endif

            keys[i] = k;
            uint32_t lo = static_cast<uint32_t>(k);
            uint32_t hi = static_cast<uint32_t>(k >> 32);

            c0[((hi << 1) | (lo >> 31)) & 0x1ffU]++;
            c1[(hi >> 8) & 0xffU]++;
            c2[(hi >> 16) & 0xffU]++;
            c3[hi >> 24]++;
        }
        blend_scratch_.resize(n);
        uint64_t *src = blend_keys_.data();
        uint64_t *dst = blend_scratch_.data();

        auto prefix_needed = [&](uint32_t *counts, uint32_t buckets) -> bool {
            uint32_t sum = 0;

            for (uint32_t b = 0; b < buckets; b++) {
                uint32_t count = counts[b];

                if (count == n) {
                    return false;
                }
                counts[b] = sum;
                sum += count;
            }
            return true;
        };
        if (prefix_needed(c0, 512)) {
            for (size_t i = 0; i < n; i++) {
                uint64_t k = src[i];
                uint32_t d = ((static_cast<uint32_t>(k >> 32) << 1) |
                              (static_cast<uint32_t>(k) >> 31)) &
                             0x1ffU;

                dst[c0[d]++] = k;
            }
            std::swap(src, dst);
        }
        if (prefix_needed(c1, 256)) {
            for (size_t i = 0; i < n; i++) {
                uint64_t k = src[i];
                uint32_t d = (static_cast<uint32_t>(k >> 32) >> 8) & 0xffU;

                dst[c1[d]++] = k;
            }
            std::swap(src, dst);
        }
        if (prefix_needed(c2, 256)) {
            for (size_t i = 0; i < n; i++) {
                uint64_t k = src[i];
                uint32_t d = (static_cast<uint32_t>(k >> 32) >> 16) & 0xffU;

                dst[c2[d]++] = k;
            }
            std::swap(src, dst);
        }
        if (prefix_needed(c3, 256)) {
            for (size_t i = 0; i < n; i++) {
                uint64_t k = src[i];
                uint32_t d = static_cast<uint32_t>(k >> 32) >> 24;

                dst[c3[d]++] = k;
            }
            std::swap(src, dst);
        }
        if (src != blend_keys_.data()) {
            memcpy(blend_keys_.data(), src, n * sizeof(uint64_t));
        }
    }
    /* add's work for each triangle in turn, its room made once and the
     * states compared word by word: a triangle joins the last batch where
     * that holds its state and ends where the list does */
    size_t out_at = vertices_.size();

#ifdef SA_3DS
    vertices_.resize(out_at + 3 * blend_tri_total_);
#else
    vertices_.resize(out_at + 3 * n);
#endif
    Vertex *out_v = vertices_.data() + out_at;
    const BlendTriangle *blends = blend_list_.data();
    const uint64_t *sorted_keys = blend_keys_.data();

    if (n != 0) {
        State cur_state{};
        uint32_t cur_first = 0;
        uint32_t cur_count = 0;
        bool have_cur = false;

        if (!batches_.empty() &&
            batches_.back().first + batches_.back().count == out_at) {
            cur_state = batches_.back().state;
            cur_first = batches_.back().first;
            cur_count = batches_.back().count;
            batches_.pop_back();
            have_cur = true;
        }
        for (size_t i = 0; i < n; i++) {
            const BlendTriangle &t = blends[static_cast<uint32_t>(sorted_keys[i]) & 0x7fffffffU];
#ifdef SA_3DS
            const State &ts = blend_states_[t.state_idx];
#else
            const State &ts = t.state;
#endif

            if (!have_cur || !same_state(cur_state, ts)) {
                if (have_cur) {
                    Batch b;

                    b.state = cur_state;
                    b.first = cur_first;
                    b.count = cur_count;
                    batches_.push_back(b);
                }
                cur_state = ts;
                cur_first = static_cast<uint32_t>(out_at);
                cur_count = 0;
                have_cur = true;
            }
#ifdef SA_3DS
            const uint32_t tri_cnt = t.count & 0x7fffU;
            const BlendVerts *vc = (t.pool_idx & BLEND_POOL_FRAME_BIT)
                                       ? &blend_frame_verts_[t.pool_idx & 0x7fffffffU]
                                       : &blend_pool_verts_[t.pool_idx];
            memcpy(out_v, vc, tri_cnt * sizeof(BlendVerts));
            out_v += tri_cnt * 3;
            out_at += tri_cnt * 3;
            cur_count += tri_cnt * 3;
#else
            memcpy(out_v, t.corners, 3 * sizeof(Vertex));
            out_v += 3;
            out_at += 3;
            cur_count += 3;
#endif
        }
        if (have_cur) {
            Batch b;

            b.state = cur_state;
            b.first = cur_first;
            b.count = cur_count;
            batches_.push_back(b);
        }
    }
    /* under reuse, the next picture's begin() keeps it for its replays */
    if (!reuse_) {
        blend_list_.clear();
    }
}

void Scene::uniform(PictureUniform &u) const
{
    u = PictureUniform{};
    memcpy(u.view, look(), sizeof u.view);
    u.project[0] = picture_.view.focal[0];
    u.project[1] = picture_.view.focal[1];
    u.project[2] = picture_.view.center[0];
    u.project[3] = picture_.view.center[1];
    u.fog_color[0] = ((fog_.color >> 16) & 0xff) / 255.0F;
    u.fog_color[1] = ((fog_.color >> 8) & 0xff) / 255.0F;
    u.fog_color[2] = (fog_.color & 0xff) / 255.0F;
    u.fog_color[3] = 1.0F;
    u.fog[0] = fog_.density;
    u.fog[1] = picture_.view.near_z;
    /* an entry's two alphas, a float each */
    static_assert(sizeof(PictureUniform::table) / sizeof(float) ==
                      2 * (sizeof(sa_fog::table) / sizeof(uint16_t)),
                  "PictureUniform's table");
    for (size_t i = 0; i < std::size(fog_.table); i++) {
        u.table[i * 2] = static_cast<float>(fog_.table[i] >> 8);
        u.table[i * 2 + 1] = static_cast<float>(fog_.table[i] & 0xff);
    }
}

} // namespace pc
