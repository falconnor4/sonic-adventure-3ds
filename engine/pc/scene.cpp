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
    for (int k = 0; k < 3; k++) {
        uint32_t i = corners[k];
        Vertex &out = tri[k];

        memcpy(out.at, world + i * 3, sizeof out.at);
        out.base = Blended ? alpha | (base[i] & 0xffffff) : base[i];
        out.offset = offset[i];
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

        if (batches_.empty() || memcmp(&batches_.back().state, &run.state, sizeof run.state) != 0 ||
            batches_.back().first + batches_.back().count != vertices_.size()) {
            Batch fresh;

            fresh.state = run.state;
            fresh.first = static_cast<uint32_t>(vertices_.size());
            batches_.push_back(fresh);
        }
        runs_.push_back(Run{run.state, static_cast<uint32_t>(vertices_.size()), run.count});
        vertices_.insert(vertices_.end(), last_vertices_.begin() + run.first,
                         last_vertices_.begin() + run.first + run.count);
        batches_.back().count += run.count;
    }
    const float *w = d.object_to_world;
    float origin[3] = {w[3], w[7], w[11]};
    float draw_z = view_z(origin);

    now.blends = static_cast<uint32_t>(blend_list_.size());
    /* A placing's blend triangles are contiguous in the retained picture.
     * Copy that span once, then refresh only the depths the current view
     * changes. This avoids a temporary triangle and a vector append each. */
    if (was.blend_count != 0) {
        auto first = last_blend_list_.begin() + was.blends;

        blend_list_.insert(blend_list_.end(), first, first + was.blend_count);
        for (uint32_t i = 0; i < was.blend_count; i++) {
            BlendTriangle &t = blend_list_[now.blends + i];

            t.draw_z = draw_z;
            t.own_z = (view_z(t.corners[0].at) + view_z(t.corners[1].at) + view_z(t.corners[2].at)) /
                      3.0F;
        }
    }
    triangle_count_ += was.triangles;
    reused_points_ += was.points;
    placings_.push_back(now);
    keys_.add(key, static_cast<uint32_t>(placings_.size() - 1));
    return true;
}

void Scene::begin(const sa_picture &picture)
{
#ifdef SA_3DS
    resident_worlds_.clear();
    /* the GPU may still read the last picture's entries until the backend
     * waits for it, after this picture's uploads: they stay as the open
     * picture's do */
    if (resident_used_from_ != UINT64_MAX) {
        resident_span_most_ = std::max(resident_span_most_, resident_at_ - resident_used_from_);
    }
    resident_last_from_ = resident_used_from_;
    resident_used_from_ = UINT64_MAX;
    /* forget entries the ring has passed over, now and then */
    if (resident_host_ != nullptr && residents_.size() > 4096) {
        for (auto at = residents_.begin(); at != residents_.end();) {
            at = resident_at_ > at->second.at + resident_host_->size ? residents_.erase(at)
                                                                      : std::next(at);
        }
    }
#endif
    if (reuse_) {
        /* the picture past keeps its draws for this one to take */
        std::swap(last_vertices_, vertices_);
        std::swap(last_blend_list_, blend_list_);
        std::swap(last_runs_, runs_);
        std::swap(last_placings_, placings_);
        std::swap(last_keys_, keys_);
        runs_.clear();
        placings_.clear();
        keys_.clear();
        uint32_t start = start_vertices_ != 0 ? start_vertices_ : START_VERTICES;

        if (vertices_.capacity() < start) {
            vertices_.reserve(start);
        }
        if (blend_list_.capacity() < START_BLENDS) {
            blend_list_.reserve(START_BLENDS);
        }
    }
    picture_ = picture;
    lenses_.clear();
    view(picture.view);
    home_ = 0;
    fog_ = sa_fog{};
    palettes_ = nullptr;
    triangle_count_ = 0;
    vertices_.clear();
    batches_.clear();
    blend_list_.clear();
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
    Vertex quad[6] = {{{0.0F, 0.0F, z}, {0.0F, 0.0F}, rgba(back[0]), 0},
                      {{width, 0.0F, z}, {0.0F, 0.0F}, rgba(back[1]), 0},
                      {{0.0F, height, z}, {0.0F, 0.0F}, rgba(back[2]), 0},
                      {{width, 0.0F, z}, {0.0F, 0.0F}, rgba(back[1]), 0},
                      {{0.0F, height, z}, {0.0F, 0.0F}, rgba(back[2]), 0},
                      {{width, height, z}, {0.0F, 0.0F}, rgba(corner), 0}};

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
/* the resident draws take most of a picture's corners, so its own vertex
 * lists start smaller: with them, Emerald Coast's busiest picture held 22194
 * vertices with its blend list (Azahar's Old 3DS mode). a list still grows
 * where a picture needs more */
constexpr uint32_t RESIDENT_START_VERTICES = 1U << 15;

void Scene::resident(const ResidentHost *host)
{
    resident_host_ = host;
    start_vertices_ = host != nullptr ? RESIDENT_START_VERTICES : 0;
    std::vector<Vertex>().swap(vertices_);
    std::vector<Vertex>().swap(last_vertices_);
    vertices_.reserve(start_vertices_ != 0 ? start_vertices_ : START_VERTICES);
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
    const uint8_t *scan = mesh.sets;

    for (uint32_t set = 0; set < mesh.meshsets; set++) {
        sa_meshset head;

        memcpy(&head, scan, sizeof head);
        /* the shader gives each point its palette's color: a constant or
         * white material's corners take others */
        if (materials[head.material].flags &
            (SA_MAT_BLEND | SA_MAT_CONSTANT | SA_MAT_WHITE)) {
            return false;
        }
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
    const uint32_t size = resident_host_->size;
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
        static const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        sa_draw there = d;
        sa_shade lit = shade;
        uint32_t triangles = triangle_count_;

        memcpy(there.object_to_world, identity, sizeof identity);
        memcpy(lit.light, light, sizeof lit.light);
        bake_vertices_.clear();
        bake_batches_.clear();
        bake_points_.clear();
        std::swap(vertices_, bake_vertices_);
        std::swap(batches_, bake_batches_);
        baking_ = true;
        placed(there, mesh, materials, textures, lit, nullptr);
        baking_ = false;
        std::swap(vertices_, bake_vertices_);
        std::swap(batches_, bake_batches_);
        triangle_count_ = triangles;
        uint32_t count = static_cast<uint32_t>(bake_vertices_.size());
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
        if (bake_points_.size() != count) {
            resident_refused_++;
            if (aged == nullptr) {
                return false;
            }
            entry = aged;
            goto drawn;
        }
        bake_lit_.resize(count);
        for (uint32_t i = 0; i < count; i++) {
            const Vertex &v = bake_vertices_[i];
            const float *n = &mesh.normals[bake_points_[i] * 3];
            LitCorner &out = bake_lit_[i];

            memcpy(out.at, v.at, sizeof out.at);
            memcpy(out.uv, v.uv, sizeof out.uv);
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
    ResidentWorld world;
    uint32_t slot = static_cast<uint32_t>(entry->at % size);

    memcpy(world.m, d.object_to_world, sizeof world.m);
    memcpy(world.light, light, 3 * sizeof(float));
    world.light[3] = static_cast<float>(shade.palette & 7);
    resident_worlds_.push_back(world);
    for (const Batch &made : entry->batches) {
        Batch out = made;

        out.state.flags |= BATCH_RESIDENT;
        out.state.reserved = static_cast<uint16_t>(resident_worlds_.size() - 1);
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
    /* Each row has three products at most 2^16 * 2^4, plus a translation
     * at most 2^22: 7 * 2^20 at most, short of 2^23 even with float
     * rounding. Less a camera within +/-2^23 (backend.cpp), a corner stays
     * short of the 2^24 the GPU's guard takes. Replayed runs retain the
     * proof for the vertices they actually reuse. */
    bool bounded_world = mesh.bounded_points;
    for (int i = 0; i < 12 && bounded_world; i++) {
        bounded_world = fabsf(w[i]) <= (i % 4 == 3 ? 0x1p22F : 0x1p4F);
    }
#endif
    uint32_t points = mesh.count;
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
        const uint8_t *scan = mesh.sets;

        for (uint32_t set = 0; set < mesh.meshsets && !want_env; set++) {
            sa_meshset head;

            memcpy(&head, scan, sizeof head);
            want_env = (materials[head.material].flags & SA_MAT_ENV) != 0;
            scan += meshset_bytes(head);
        }
    }
#ifdef SA_3DS
    /* an opaque palette draw goes resident, its colors made by the shader
     * from its light, whichever way it turns, and an env map's uv too */
    if (resident_host_ != nullptr && !baking_ && want_palette &&
        mesh.serial != 0 &&
        resident_draw(d, mesh, materials, textures, shade, light)) {
        return;
    }
    bool baking = baking_;
#else
    bool baking = false;
#endif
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
        placing.triangles = triangle_count_;
        placing.points = points;
    }
    worked_points_ += points;
    points_room(points, want_intensity, want_normal, want_env);

    for (uint32_t i = 0; i < points; i++) {
        const float *p = &mesh.points[i * 3];

        for (int j = 0; j < 3; j++) {
            world_[i * 3 + j] = w[j * 4] * p[0] + w[j * 4 + 1] * p[1] +
                                w[j * 4 + 2] * p[2] + w[j * 4 + 3];
        }
        lit_[i] = 0;
        if (mesh.normals == nullptr) {
            base_[i] = 0xffffffff;
            offset_[i] = 0;
            if (want_intensity) {
                intensity_[i] = 1.0F;
            }
            if (want_normal) {
                normal_[i * 3] = normal_[i * 3 + 1] = normal_[i * 3 + 2] = 0.0F;
            }
            continue;
        }
        const float *n = &mesh.normals[i * 3];
        float dot = n[0] * light[0] + n[1] * light[1] + n[2] * light[2];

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
            base_[i] = words != nullptr
                           ? rgba(words[pal * SA_PALETTE_ENTRIES * 2 + entry * 2])
                           : 0;
            offset_[i] = words != nullptr && at < WORDS ? rgba(words[at]) : 0;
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
        bool blended = (mat.flags & SA_MAT_BLEND) != 0;
        State state;
        uint32_t tex = 0;

        white = white || (mat.flags & SA_MAT_WHITE) != 0;
        if (mat.flags & SA_MAT_TEXTURE) {
            tex = textures[head.material];
        }
        state.flags = (tex != 0 ? BATCH_TEXTURE : 0) |
                      (mat.flags & SA_MAT_DECAL ? BATCH_DECAL : 0) |
                      (mat.flags & SA_MAT_OFFSET ? BATCH_OFFSET : 0) |
                      (blended ? 0 : BATCH_OPAQUE) |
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
        if (blended) {
            blend_list_.resize(blend_list_.size() + corner_count / 3);
        } else {
            vertices_.resize(vertices_.size() + corner_count);
        }
        for (uint32_t c = 0; c + 2 < head.corners; c += 3) {
            Vertex *tri = blended ? blend_list_[blend_first + c / 3].corners
                                  : vertices_.data() + run_first + c;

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
                    if (texel_offset) {
                        uint32_t word = SA_PALETTES * SA_PALETTE_ENTRIES * 2 + i;
                        o = word < WORDS ? rgba(words[word]) : 0;
                    }
                    out.base = want_palette ? b : rgba(b);
                    out.offset = want_palette ? o : rgba(o);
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
                BlendTriangle &t = blend_list_[blend_first + c / 3];

                t.state = state;
                t.draw_z = draw_z;
                t.own_z = (view_z(tri[0].at) + view_z(tri[1].at) +
                           view_z(tri[2].at)) / 3.0F;
                t.screen = false;
            }
            triangle_count_++;
        }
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
        out.offset = 0;
    }
    Vertex tris[6] = {quad[0], quad[1], quad[2], quad[2], quad[1], quad[3]};
    if (blended) {
        float z = screen ? screen_z : facing ? view[2] + s.bias : view[2];
        blend_list_.push_back(
            BlendTriangle{state, {tris[0], tris[1], tris[2]}, z, z, screen});
        blend_list_.push_back(
            BlendTriangle{state, {tris[3], tris[4], tris[5]}, z, z, screen});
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
            out.offset = 0;
        }
        if (blended) {
            float z = screen
                          ? (tri[0].at[2] + tri[1].at[2] + tri[2].at[2]) / 3.0F
                          : (view_z(tri[0].at) + view_z(tri[1].at) +
                             view_z(tri[2].at)) /
                                3.0F;
            blend_list_.push_back(
                BlendTriangle{state, {tri[0], tri[1], tri[2]}, z, z, screen});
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
            out.offset = 0;
        }
        State screen = state;
        screen.flags |= BATCH_SCREEN;
        Vertex tris[6] = {strip[0], strip[1], strip[2],
                          strip[1], strip[2], strip[3]};
        if (blended) {
            float z = (view[0][2] + view[1][2]) / 2.0F;
            blend_list_.push_back(BlendTriangle{
                screen, {tris[0], tris[1], tris[2]}, z, z, false});
            blend_list_.push_back(BlendTriangle{
                screen, {tris[3], tris[4], tris[5]}, z, z, false});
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
            add(vertices_, batches_, t.state, t.corners, 3);
        }
        if (!reuse_) {
            blend_list_.clear();
        }
        return;
    }
    bool by_draw = blend_ == SA_PC_BLEND_DRAW;
    bool by_own = blend_ == SA_PC_BLEND_TRIANGLE;

    /* each triangle's key: a screen's triangle sorts by its own z, and
     * another by its draw's or its own as the blend says, or keeps its
     * place. a tie keeps the draws' order, the triangle's place deciding, as
     * a stable sort of the triangles does. the keys sort as plain numbers
     * (blend_order_key), where a comparison of floats took the drawing's
     * core 2 ms a vsync at Ice Cap's 2,000 triangles */
    static_assert(MOST_TRIANGLES < 0x80000000U,
                  "a blend key needs a bit beyond the triangle index");
    blend_keys_.resize(blend_list_.size());
    for (uint32_t i = 0; i < blend_list_.size(); i++) {
        const BlendTriangle &t = blend_list_[i];
        float z = t.screen ? t.own_z : by_draw ? t.draw_z : by_own ? t.own_z : 0.0F;

        /* a z that is no number would leave the order no order at all */
        blend_keys_[i] = blend_order_key(z == z ? z : -INFINITY, i, t.screen);
    }
    std::sort(blend_keys_.begin(), blend_keys_.end());
    /* add's work for each triangle in turn, its room made once and the
     * states compared word by word: a triangle joins the last batch where
     * that holds its state and ends where the list does */
    vertices_.reserve(vertices_.size() + 3 * blend_keys_.size());
    for (uint64_t k : blend_keys_) {
        const BlendTriangle &t = blend_list_[static_cast<uint32_t>(k) & 0x7fffffffU];

        if (batches_.empty() || !same_state(batches_.back().state, t.state) ||
            batches_.back().first + batches_.back().count != vertices_.size()) {
            Batch b;
            b.state = t.state;
            b.first = static_cast<uint32_t>(vertices_.size());
            batches_.push_back(b);
        }
        vertices_.insert(vertices_.end(), t.corners, t.corners + 3);
        batches_.back().count += 3;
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
