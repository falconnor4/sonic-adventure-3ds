/* the scene turns a picture's draws into what the raster takes. it lights
 * each point as the game lights it and places it in world space, on the
 * host. it batches the triangles by state.
 *
 * the raster looks through one view, the home. a draw under the home's view
 * goes as it is given. a draw under another view is carried by the home's
 * inverse times its own view. its shade's light and its sa_lights go with
 * it. the home then shows it where its own view would. every draw is
 * projected as the picture's own view projects */
#ifndef ENGINE_PC_SCENE_H
#define ENGINE_PC_SCENE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <unordered_map>
#include <vector>

#include "raster.h"
#include "sa_engine.h"
#include "sa_pc.h"

namespace pc {

/* SA_FORMAT_MESH's bytes, read in place */
struct MeshView {
    const float *points = nullptr;
    const float *normals = nullptr; /* null where it has none */
    const uint8_t *sets = nullptr; /* the first sa_meshset */
    uint32_t count = 0; /* points */
    uint32_t meshsets = 0;
    uint32_t materials = 0; /* a draw's list must be this long */
    uint32_t triangles = 0;
#ifdef SA_3DS
    /* mesh_view checked every immutable position component within +/-2^20.
     * Manual or mutable views leave this false. Fills ARM's alignment gap. */
    uint16_t bounded_points = 0;
    /* Stored UVs lie strictly inside (-256,256), or are absent. Environment
     * maps generate other UVs and do not inherit this proof. */
    uint16_t bounded_uv = 0;
#endif
    /* the mesh's own number among those its host made, which a host that
     * keeps a mesh's bytes for as long as the number lives gives it, else 0.
     * reuse matches draws by it */
    uint64_t serial = 0;
};
/* read bytes as a mesh. it returns false where they hold no whole one, or a
 * count or corner is invalid */
bool mesh_view(const void *bytes, uint32_t size, MeshView &view);
/* where a meshset's uv lie under SA_MESHSET_UV, from its head. a uint16_t
 * for each corner follows the head, padded to 4 bytes */
inline uint32_t meshset_uv_at(const sa_meshset &head)
{
    return static_cast<uint32_t>(sizeof head) + ((head.corners * 2 + 3) & ~3U);
}
/* a meshset's size, from its head to the next's. SA_MESHSET_UV adds two
 * floats a corner */
inline uint32_t meshset_bytes(const sa_meshset &head)
{
    uint32_t bytes = meshset_uv_at(head);

    return head.flags & SA_MESHSET_UV ? bytes + (head.corners * 8) : bytes;
}

/* the inverse of a 3 by 4 matrix by rows. it returns false where m has none */
bool affine_inverse(const float *m, double *out);
/* a times b. each is read with a last row of 0 0 0 1 */
void affine_product(const double *a, const double *b, double *out);

/* a picture between two the game drew adds at most one view for each slot
 * of World's lenses_. a row holds a slot for each view id. two rows are for
 * the older and the newer pictures' unpaired draws. a row for each view id is
 * for the paired draws whose older end lay under it */
constexpr uint32_t LENS_UNPAIRED_ROWS = 2;
constexpr uint32_t LENS_ROWS = LENS_UNPAIRED_ROWS + SA_VIEWS + 1;
constexpr uint32_t LENSES = (SA_VIEWS + 1) * LENS_ROWS;

#ifdef SA_3DS
/* the backend's resident area, a ring of size corners in GPU memory. upload
 * writes count corners from slot, in a draw's own space, and returns false
 * where it can't */
/* a resident corner: the point in its draw's own space, its texture
 * coordinate and its normal times LIT_NORMAL_SCALE, which the backend's
 * shader lights by the palette. 28 bytes: the resident area shares the
 * Old 3DS's linear memory with the textures */
constexpr float LIT_NORMAL_SCALE = 16384.0F;
struct LitCorner {
    float at[3];
    float uv[2];
    int16_t normal[4]; /* the fourth pads to a word */
};
struct ResidentHost {
    void *context = nullptr;
    uint32_t size = 0;
    bool (*upload)(void *context, uint32_t slot, const LitCorner *corners, uint32_t count) = nullptr;
};
#endif

/* a triangle of the blend list. draw_z is its draw's depth and own_z is its
 * own, for finish()'s sort. the sort puts screen triangles over the rest,
 * ordered by own_z */
#ifdef SA_3DS
struct BlendVerts {
    Vertex corners[3];
};

struct BlendCenter {
    float x, y, z;
};
#endif

struct BlendTriangle {
#ifdef SA_3DS
    uint32_t pool_idx;
    float own_z;
    uint16_t state_idx;
    uint16_t count; /* bits 0..14: contiguous tri count at pool_idx; bit 15: screen */
#else
    State state;
    Vertex corners[3];
    float draw_z;
    float own_z;
    bool screen;
#endif
};

/* a blend triangle's place in the order finish draws them, as a number
 * that sorts in that order: the screen's after the rest, within each the
 * greater z first, and in a tie the lesser index. -0 counts as +0; a z
 * that is no number must already be taken as -infinity */
inline uint64_t blend_order_key(float z, uint32_t at, bool screen, uint16_t state_idx = 0)
{
    (void)state_idx;
    float zero_folded = z == 0.0F ? 0.0F : z;
    uint32_t bits;

    memcpy(&bits, &zero_folded, sizeof bits);
#ifdef SA_3DS
    /* Group triangles within ~0.2% relative depth (14 mantissa bits, e.g.
     * ~0.1 units at z=50) so same-draw blended triangles stay contiguous in
     * draw order instead of interleaving into 1-triangle batches. */
    if (!screen) {
        bits &= ~0x3fffU;
    }
#endif
    /* the floats' order as unsigned numbers, then turned: the greater z the
     * lesser number */
    uint32_t ascending = bits & 0x80000000U ? ~bits : bits | 0x80000000U;

    return static_cast<uint64_t>(screen ? 1 : 0) << 63 |
           static_cast<uint64_t>(~ascending) << 31 | (at & 0x7fffffffU);
}

class Scene {
public:
    /* take blend, an SA_PC_BLEND_*, and room for the most a picture holds */
    void open(uint32_t blend);
    /* a picture opens under its own view, view 0, which is its home */
    void begin(const sa_picture &picture);
    /* add a further view of the picture's, of which the scene reads the
     * matrix alone. it returns the view's index, from 1 */
    uint32_t view(const sa_view &view);
    /* take view index for the home, ahead of the picture's first draw */
    void home(uint32_t index) { home_ = index; }
    /* whether a draw under view index can go into view home's space. it can
     * where they share a matrix or home's has an inverse */
    bool carries(uint32_t home, uint32_t index) const;
    void fog(const sa_fog &fog) { fog_ = fog; }
    void palettes(const uint32_t *words);
    /* words whose key a host knows, as palettes_key gave it for the same
     * words before, so no hash goes over them again */
    void palettes(const uint32_t *words, uint64_t key);
    uint64_t palettes_key() const { return palettes_key_; }
    /* keep each picture's placed draws, and give a draw that matches one of
     * the last picture's in all it reads that one's corners again, rather
     * than place and light its points anew. a host turns it on before its
     * first picture */
    void reuse(bool on) { reuse_ = on; }
    /* the points placed anew and taken again since the last call */
    void reuse_counts(uint64_t &worked, uint64_t &reused)
    {
        worked = worked_points_;
        reused = reused_points_;
        worked_points_ = reused_points_ = 0;
    }
    /* whether the scene has room for this many triangles more */
    bool room(uint32_t triangles) const;
    /* textures[i] is materials[i]'s raster texture, 0 for white. lights
     * are an SA_SHADE_LIGHTS shade's, and null elsewhere. view is the
     * scene's index of the draw's view, and d.view goes unread. a draw whose
     * view carries() refuses goes as it is given */
    void draw(const sa_draw &d, const MeshView &mesh,
              const sa_material *materials, const uint32_t *textures,
              const sa_shade &shade, const sa_lights *lights = nullptr,
              uint32_t view = 0);
    void sprite(const sa_sprite &s, uint32_t texture, uint32_t view = 0);
    void triangles(const sa_triangles &t, const sa_point *points,
                   uint32_t texture, uint32_t view = 0);
    /* put the blend list after the opaque, as the PowerVR does, in the order
     * open()'s blend asks */
    void finish();
#ifdef SA_3DS
    /* Sort blend_keys_ without copying blend_list_ into vertices_; the 3DS
     * backend reads blend_list() in blend_keys() order directly into linear
     * corner memory in one pass. */
    void finish_sort_only();
    static constexpr uint32_t BLEND_POOL_FRAME_BIT = 0x80000000U;
    static constexpr uint16_t BLEND_SCREEN_BIT = 0x8000U;
    const std::vector<BlendTriangle> &blend_list() const { return blend_list_; }
    const std::vector<BlendVerts> &blend_verts() const { return blend_pool_verts_; }
    const std::vector<BlendVerts> &blend_frame_verts() const { return blend_frame_verts_; }
    const std::vector<State> &blend_states() const { return blend_states_; }
    const std::vector<uint64_t> &blend_keys() const { return blend_keys_; }
#endif
    void uniform(PictureUniform &out) const;

    const std::vector<Vertex> &vertices() const { return vertices_; }
    const std::vector<Batch> &batches() const { return batches_; }
    bool sorted() const { return blend_ == SA_PC_BLEND_PIXEL; }
    uint32_t clear_color() const { return picture_.back[0]; }
    uint32_t triangle_count() const { return triangle_count_; }
    bool has_palettes() const { return palettes_ != nullptr; }
    /* diagnostic identity and camera of the scene that the raster takes */
    const sa_picture &picture() const { return picture_; }
    const float *world_to_view() const { return look(); }
#ifdef SA_3DS
    /* keep an opaque palette draw's corners resident in host's area, in the
     * draw's own space, and give the batches that name them and its matrix
     * in place of placed corners. null turns it off */
    void resident(const ResidentHost *host);
    /* Per-texture alpha classification (index = texture - 1):
     * 0 = translucent (must blend-sort), 1 = all alpha 255, 2 = binary 0/255. */
    static constexpr uint8_t TEX_ALPHA_TRANSLUCENT = 0;
    static constexpr uint8_t TEX_ALPHA_OPAQUE = 1;
    static constexpr uint8_t TEX_ALPHA_CUTOUT = 2;
    void texture_alphas(const uint8_t *kinds, size_t count)
    {
        tex_alphas_ = kinds;
        tex_alpha_count_ = count;
    }
    /* a resident batch's matrix, its object to world, 3 rows of 4 */
    const float *resident_world(uint16_t index) const { return resident_worlds_[index].m; }
    /* its light in its own space, and its palette, as light.w */
    const float *resident_light(uint16_t index) const { return resident_worlds_[index].light; }
    /* primary color RGBA and ramp parameters (-diffuse, ambient, is_ramp, 0) for BATCH_WHITE */
    const float *resident_matclr(uint16_t index) const { return resident_worlds_[index].matclr; }
    const float *resident_ramp(uint16_t index) const { return resident_worlds_[index].ramp; }
    /* the draws given resident, the corners uploaded and the draws that went
     * as placed corners as the area couldn't take them, since the last call */
    /* the resident entries held, and the bytes their batches and the bake's
     * lists take */
    void resident_sizes(uint32_t &entries, uint32_t &bytes) const
    {
        size_t b = bake_vertices_.capacity() * sizeof(Vertex) +
                   bake_lit_.capacity() * sizeof(LitCorner) +
                   bake_points_.capacity() * 4 + bake_batches_.capacity() * sizeof(Batch);

        for (const auto &e : residents_) {
            b += sizeof e + e.second.batches.capacity() * sizeof(Batch) + 16;
        }
        entries = static_cast<uint32_t>(residents_.size());
        bytes = static_cast<uint32_t>(b);
    }
    void resident_counts(uint64_t &draws, uint64_t &uploaded, uint64_t &refused,
                         uint64_t &span)
    {
        draws = resident_draws_;
        uploaded = resident_uploaded_;
        refused = resident_refused_;
        span = resident_span_most_;
        resident_draws_ = resident_uploaded_ = resident_refused_ = 0;
        resident_span_most_ = 0;
    }
#endif

private:
    void points_room(uint32_t points, bool intensity = false,
                     bool normal = false, bool env = false);
    /* a view of the picture's, and what carries a draw under it into the
     * home's space. same is set where the views share a matrix or the home
     * has no inverse. a draw then goes as it is given. else carry is the
     * home's inverse times the view, and turn turns a light as a normal
     * does */
    struct Lens {
        sa_view view;
        uint32_t home; /* the home carry and turn were made for, or NONE */
        bool same;
        double carry[12];
        double turn[9];
    };
    static constexpr uint32_t NONE = UINT32_MAX;

    /* the home's matrix, world to view */
    const float *look() const { return lenses_[home_].view.world_to_view; }
    const Lens *carried(uint32_t index);
    float view_z(const float *p) const;
    void back_plane(const uint32_t back[3]);
    void placed(const sa_draw &d, const MeshView &mesh,
                const sa_material *materials, const uint32_t *textures,
                const sa_shade &shade, const sa_lights *lights);
    void placed(const sa_sprite &s, uint32_t texture);
    void placed(const sa_triangles &t, const sa_point *points,
                uint32_t texture);
    void lines(const sa_triangles &t, const sa_point *points,
               const State &state);

    /* the vertices a picture's list takes at first: fewer go through it
     * where the resident draws take most of a picture's corners. 0 takes
     * START_VERTICES */
    uint32_t start_vertices_ = 0;
#ifdef SA_3DS
    bool resident_draw(const sa_draw &d, const MeshView &mesh,
                       const sa_material *materials, const uint32_t *textures,
                       const sa_shade &shade, const float light[3]);
    /* Paged persistent cache for immutable opaque palette vertex attributes,
     * occupying the tail of resident_host_->size. Never owns shader uniforms,
     * textures, or material state. */
    static constexpr uint32_t RESIDENT_CACHE_SLOTS = 512;
    static constexpr uint32_t RESIDENT_CACHE_PAGES = 512;
    static constexpr uint32_t RESIDENT_CACHE_PAGE = 64;
    static constexpr uint32_t RESIDENT_CACHE_CORNERS =
        RESIDENT_CACHE_PAGES * RESIDENT_CACHE_PAGE;
    struct CacheSpan {
        uint16_t offset = 0;
        uint16_t count = 0;
        uint16_t material = 0;
        uint8_t flags = 0; /* bit 0: env, bit 1: white */
        uint8_t pad = 0;
    };
    struct CacheItem {
        uint64_t serial = 0;
        uint32_t mat_hash = 0;
        uint32_t seen = 0;
        uint16_t page = 0;
        uint16_t count = 0;
        uint8_t has_blend = 0;
        uint8_t pad[3] = {};
        std::vector<CacheSpan> spans;
    };
    bool cache_acquire(CacheItem &item, uint32_t count);
    void cache_release(CacheItem &item);
    bool resident_cached(const sa_draw &d, const MeshView &mesh,
                         const sa_material *materials, const uint32_t *textures,
                         const sa_shade &shade, const float light[3],
                         bool &skip_ring);
    uint16_t add_resident_world(const float m[12], const float light[3], uint8_t palette,
                                const float matclr[4] = nullptr, const float ramp[4] = nullptr);
    /* all a resident draw's corners read: its mesh, tint, materials,
     * textures and shade. its light and palettes go to the shader with each
     * draw, so light and palettes stay 0 */
    struct ResidentKey {
        uint64_t serial;
        uint64_t materials;
        uint64_t palettes;
        int32_t light[3];
        uint32_t tint;
        uint32_t points;
        uint32_t meshsets;
        uint8_t shade[sizeof(sa_shade) - offsetof(sa_shade, ambient)];
    };
    struct ResidentEntry {
        ResidentKey key;
        uint64_t at; /* the ring's corner it starts at, ever rising */
        uint32_t count;
        std::vector<Batch> batches; /* first from the entry's start */
    };
    struct ResidentWorld {
        float m[12];
        float light[4];
        float matclr[4];
        float ramp[4];
    };
    const ResidentHost *resident_host_ = nullptr;
    bool baking_ = false;
    bool skip_opaque_ = false;
    std::unordered_map<uint64_t, ResidentEntry> residents_;
    static constexpr uint32_t RESIDENT_WORLD_HASH_SIZE = 64;
    std::vector<ResidentWorld> resident_worlds_;
    uint16_t resident_world_hash_[RESIDENT_WORLD_HASH_SIZE]{};
    uint64_t resident_at_ = 0; /* the ring's next corner, ever rising */
    /* the earliest corner of an entry the open picture draws: no upload
     * may pass over it */
    uint64_t resident_used_from_ = UINT64_MAX;
    uint64_t resident_last_from_ = UINT64_MAX;
    /* the most of the ring a picture's draws spanned, from the oldest entry
     * it drew to the ring's head, since resident_counts last read it */
    uint64_t resident_span_most_ = 0;
    std::vector<Vertex> bake_vertices_;
    std::vector<uint32_t> bake_points_; /* each baked corner's point */
    std::vector<LitCorner> bake_lit_;
    std::vector<Batch> bake_batches_;
    uint32_t resident_ring_size_ = 0;
    uint32_t cache_clock_ = 0;
    uint32_t cache_next_ = 0;
    uint16_t cache_owners_[RESIDENT_CACHE_PAGES]{};
    CacheItem cache_items_[RESIDENT_CACHE_SLOTS]{};
    uint64_t resident_draws_ = 0, resident_uploaded_ = 0, resident_refused_ = 0;
#endif
    uint32_t blend_ = SA_PC_BLEND_PIXEL;
    sa_picture picture_{};
    std::vector<Lens> lenses_; /* the picture's own, then those given */
    uint32_t home_ = 0;
    float last_view_z_[4]{};
    bool same_view_z_ = false;
    sa_fog fog_{};
    const uint32_t *palettes_ = nullptr;
#ifdef SA_3DS
    const uint32_t *palettes_lut_src_ = nullptr;
    uint64_t palettes_lut_key_ = 0;
    uint32_t palettes_rgba_[8 * 256]{};
#endif
    uint32_t triangle_count_ = 0;
    std::vector<Vertex> vertices_;
    std::vector<Batch> batches_;
    std::vector<BlendTriangle> blend_list_;
#ifdef SA_3DS
    static constexpr uint32_t BLEND_STATE_HASH_SIZE = 256;
    std::vector<State> blend_states_, last_blend_states_;
    uint16_t blend_state_hash_[BLEND_STATE_HASH_SIZE]{};
    std::vector<BlendVerts> blend_pool_verts_;
    std::vector<BlendCenter> blend_pool_centers_;
    std::vector<BlendVerts> blend_frame_verts_, last_blend_frame_verts_;
    uint32_t blend_tri_total_ = 0;
    uint16_t add_blend_state(const State &s);
    uint32_t push_frame_blend_verts(const Vertex v[3])
    {
        uint32_t idx = static_cast<uint32_t>(blend_frame_verts_.size());

        blend_frame_verts_.push_back(BlendVerts{{v[0], v[1], v[2]}});
        return idx | BLEND_POOL_FRAME_BIT;
    }
    uint32_t push_frame_blend_quad(const Vertex v[6])
    {
        uint32_t idx = static_cast<uint32_t>(blend_frame_verts_.size());

        blend_frame_verts_.push_back(BlendVerts{{v[0], v[1], v[2]}});
        blend_frame_verts_.push_back(BlendVerts{{v[3], v[4], v[5]}});
        return idx | BLEND_POOL_FRAME_BIT;
    }
#endif
    /* the blend list's order keys, one a triangle (blend_order_key):
     * finish sorts these as numbers, where a sort of the triangles
     * themselves moved some 130 bytes each, many times over, and took a 3DS
     * a third of its drawing */
    std::vector<uint64_t> blend_keys_;
    std::vector<uint64_t> blend_scratch_;
    std::vector<uint64_t> screen_keys_;
    /* a draw's points as placed() places and lights them. these keep their
     * room from draw to draw */
    std::vector<float> world_;
    std::vector<float> point_z_;
    std::vector<uint8_t> point_mask_;
    std::vector<uint32_t> base_;
    std::vector<uint32_t> offset_;
    std::vector<float> env_;
    std::vector<float> intensity_;
    std::vector<float> normal_; /* in world space, under SA_SHADE_LIGHTS */
    /* the material + 1 a point was lit for, 0 for none yet */
    std::vector<uint32_t> lit_;

    /* reuse's: a draw's key, all placed() reads hashed, and where its
     * corners went: its opaque runs, its blend triangles in blend_list_ and
     * its triangles in all. a picture's ends, past finish(), as the last */
    struct Run {
        State state;
        uint32_t first, count; /* in vertices_ */
    };
    struct Placing {
        uint64_t key;
        uint32_t runs, run_count;
        uint32_t blends, blend_count;
        uint32_t blend_tris;
        uint32_t triangles, points;
        /* the matrix and light its corners were made under */
        float world[12], light[3];
    };
    /* Placings' indices by key, open addressed. a slot holds its index + 1
     * where its stamp is the table's now */
    struct Keys {
        std::vector<uint32_t> slot, stamp;
        uint32_t now = 0;
        void clear() { now++; }
        uint32_t find(uint64_t key, const std::vector<Placing> &in) const;
        void add(uint64_t key, uint32_t index);
    };
    uint64_t key_of(const sa_draw &d, const MeshView &mesh,
                    const sa_material *materials, const uint32_t *textures,
                    const sa_shade &shade, const sa_lights *lights,
                    bool env) const;
    bool replay(uint64_t key, const sa_draw &d, const sa_shade &shade);
    bool reuse_ = false;
    uint64_t palettes_key_ = 0;
    std::vector<Run> runs_, last_runs_;
    std::vector<Placing> placings_, last_placings_;
    std::vector<Vertex> last_vertices_;
    std::vector<BlendTriangle> last_blend_list_;
    Keys keys_, last_keys_;
    uint64_t worked_points_ = 0, reused_points_ = 0;
#ifdef SA_3DS
    const uint8_t *tex_alphas_ = nullptr;
    size_t tex_alpha_count_ = 0;
#endif
};

} // namespace pc

#endif
