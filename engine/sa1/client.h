/* SA1's capture client, which sa_client.h declares. it makes each mesh from
 * its record's bytes, and each texture from its record's texels or the disc */
#ifndef ENGINE_SA1_CLIENT_H
#define ENGINE_SA1_CLIENT_H

#include <stdint.h>
#include <stdio.h>

#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "disc.h"
#include "pvr.h"
#include "sa_capture.h"
#include "sa_client.h"
#include "sa_pc.h"

namespace pc {

/* Open-addressed flat hash table for Client ID/handle maps: eliminates
 * per-node RB-tree heap allocations and pointer-chasing cache misses on
 * ARM11's 16 KB L1D while keeping std::map-compatible iteration and erase. */
template <typename K, typename V>
class FlatMap {
public:
    struct Entry {
        K first{};
        V second{};
    };

    template <bool IsConst>
    class Iter {
    public:
        using Ref = typename std::conditional<IsConst, const Entry &, Entry &>::type;
        using Ptr = typename std::conditional<IsConst, const Entry *, Entry *>::type;

        Iter(FlatMap *map, size_t idx) : map_(map), idx_(idx) { skip(); }
        Iter(const FlatMap *map, size_t idx) : map_(const_cast<FlatMap *>(map)), idx_(idx) { skip(); }

        Ref operator*() const { return map_->entries_[idx_]; }
        Ptr operator->() const { return &map_->entries_[idx_]; }
        Iter &operator++()
        {
            idx_++;
            skip();
            return *this;
        }
        bool operator==(const Iter &o) const { return idx_ == o.idx_; }
        bool operator!=(const Iter &o) const { return idx_ != o.idx_; }
        size_t slot() const { return idx_; }

    private:
        void skip()
        {
            while (map_ != nullptr && idx_ < map_->states_.size() && map_->states_[idx_] != LIVE) {
                idx_++;
            }
        }
        FlatMap *map_ = nullptr;
        size_t idx_ = 0;
    };

    using iterator = Iter<false>;
    using const_iterator = Iter<true>;

    size_t size() const { return live_; }
    bool empty() const { return live_ == 0; }
    size_t capacity() const { return states_.size(); }
    uint32_t rehash_gen() const { return rehash_gen_; }

    iterator begin() { return iterator(this, 0); }
    iterator end() { return iterator(this, states_.size()); }
    const_iterator begin() const { return const_iterator(this, 0); }
    const_iterator end() const { return const_iterator(this, states_.size()); }

    void clear()
    {
        entries_.clear();
        states_.clear();
        live_ = 0;
        tombs_ = 0;
        rehash_gen_++;
    }

    iterator find(K key)
    {
        size_t idx = locate(key);

        return idx < states_.size() ? iterator(this, idx) : end();
    }

    const_iterator find(K key) const
    {
        size_t idx = locate(key);

        return idx < states_.size() ? const_iterator(this, idx) : end();
    }

    V &operator[](K key)
    {
        if (states_.empty() || (live_ + tombs_ + 1) * 10 >= states_.size() * 7) {
            size_t next = states_.empty() ? 32 : (live_ * 2 >= states_.size() ? states_.size() * 2 : states_.size());

            rehash(next);
        }
        const size_t mask = states_.size() - 1;
        size_t idx = hash_key(key) & mask;
        size_t first_tomb = states_.size();

        for (;;) {
            uint8_t st = states_[idx];

            if (st == EMPTY) {
                size_t put = first_tomb < states_.size() ? first_tomb : idx;

                if (states_[put] == TOMB) {
                    tombs_--;
                }
                states_[put] = LIVE;
                entries_[put].first = key;
                entries_[put].second = V{};
                live_++;
                return entries_[put].second;
            }
            if (st == LIVE && entries_[idx].first == key) {
                return entries_[idx].second;
            }
            if (st == TOMB && first_tomb == states_.size()) {
                first_tomb = idx;
            }
            idx = (idx + 1) & mask;
        }
    }

    void erase(iterator it)
    {
        size_t idx = it.slot();

        if (idx < states_.size() && states_[idx] == LIVE) {
            states_[idx] = TOMB;
            entries_[idx].second = V{};
            live_--;
            tombs_++;
        }
    }

    size_t erase(K key)
    {
        size_t idx = locate(key);

        if (idx < states_.size()) {
            states_[idx] = TOMB;
            entries_[idx].second = V{};
            live_--;
            tombs_++;
            return 1;
        }
        return 0;
    }

private:
    static constexpr uint8_t EMPTY = 0;
    static constexpr uint8_t LIVE = 1;
    static constexpr uint8_t TOMB = 2;

    static uint32_t hash_key(K k)
    {
        uint32_t x = static_cast<uint32_t>(k);

        x = (x ^ (x >> 16)) * 0x45d9f3bU;
        return x ^ (x >> 16);
    }

    size_t locate(K key) const
    {
        if (live_ == 0 || states_.empty()) {
            return states_.size();
        }
        const size_t mask = states_.size() - 1;
        size_t idx = hash_key(key) & mask;

        for (;;) {
            uint8_t st = states_[idx];

            if (st == EMPTY) {
                return states_.size();
            }
            if (st == LIVE && entries_[idx].first == key) {
                return idx;
            }
            idx = (idx + 1) & mask;
        }
    }

    void rehash(size_t new_cap)
    {
        std::vector<Entry> old_entries = std::move(entries_);
        std::vector<uint8_t> old_states = std::move(states_);

        entries_.assign(new_cap, Entry{});
        states_.assign(new_cap, EMPTY);
        live_ = 0;
        tombs_ = 0;
        rehash_gen_++;
        const size_t mask = new_cap - 1;

        for (size_t i = 0; i < old_states.size(); i++) {
            if (old_states[i] != LIVE) {
                continue;
            }
            size_t idx = hash_key(old_entries[i].first) & mask;

            while (states_[idx] == LIVE) {
                idx = (idx + 1) & mask;
            }
            states_[idx] = LIVE;
            entries_[idx] = std::move(old_entries[i]);
            live_++;
        }
    }

    std::vector<Entry> entries_;
    std::vector<uint8_t> states_;
    size_t live_ = 0;
    size_t tombs_ = 0;
    uint32_t rehash_gen_ = 0;
};

struct Mesh {
    std::vector<uint8_t> bytes; /* its model's, as its record holds them */
    uint32_t drawn = 0; /* the picture that last drew it */
    sa_handle handle = SA_NULL;
    bool tried = false;
    bool ok = false;
};

struct TextureRecord {
    uint32_t global_index = 0;
    uint32_t file = 0; /* its file's name id, or 0 for none named */
    std::string name;
    std::vector<uint8_t> texels; /* a PVRT chunk, for one made in memory */
    sa_handle handle = SA_NULL;
    bool tried = false;
};

/* a list copies its materials at its record. a material the capture frees
 * later stays in the list */
struct MaterialList {
    std::vector<sa_cap_material> materials;
    sa_handle handle = SA_NULL;
};

/* the palettes the pictures shade from, as the last SA_CAP_PALETTES record
 * gave them. a version lasts until the next such record, so the client holds
 * one */
struct Palettes {
    sa_palettes record;
    uint32_t id = SA_CAP_NONE; /* the version's, or none before the first */

    /* the bytes held of the versions given */
    size_t bytes() const { return id != SA_CAP_NONE ? sizeof record : 0; }
};

/* what a capture names, by id, as its records give it */
struct Names {
    FlatMap<uint32_t, Mesh> meshes;
    FlatMap<uint32_t, TextureRecord> textures;
    FlatMap<uint32_t, sa_cap_material> materials;
    FlatMap<uint32_t, MaterialList> material_lists;
    FlatMap<uint32_t, sa_shade> shades;
    FlatMap<uint32_t, sa_lights> lights; /* by the shade they're for */
    Palettes palettes;
};

/* over the open picture */
struct Counts {
    uint32_t draws = 0;
    uint32_t sprites = 0;
    uint32_t lost = 0; /* draws the capture couldn't name */
    uint32_t unmade = 0; /* draws whose mesh wasn't made */
    uint32_t untextured = 0; /* textures named that did not load */
    uint32_t dead = 0; /* draws of an instance whose death came before */
    /* draws, sprites, triangles and views the runtime refused */
    uint32_t refused = 0;
    uint32_t views = 0; /* views given beside the picture's own */
};

/* over a run: the acts' scenes, and what became of their parts */
struct Scenes {
    uint32_t begun = 0;
    uint32_t ended = 0;
    uint32_t parts = 0; /* given, and taken */
    uint32_t lost = 0; /* parts the capture couldn't name or hold */
    uint32_t unmade = 0; /* parts whose mesh wasn't made */
    uint32_t refused = 0; /* calls of a scene's the runtime refused */
    uint32_t lit = 0; /* scenes whose lights were given, and taken */
    uint32_t sources = 0; /* the sources those lights held */
};

/* over a run: what went in through the runtime, and what came back */
struct Totals {
    uint32_t created = 0;
    uint32_t released = 0;
    uint32_t retired = 0; /* releases whose SA_EVENT_RETIRED came */
    uint32_t presented = 0;
    uint32_t stale_refused = 0; /* draws of a dead handle, refused */
    uint32_t stale_taken = 0; /* the same, taken: a fault */
    /* draws, sprites, triangles and views the capture named and the runtime
     * refused */
    uint32_t refused = 0;
    /* views_most is the most views a picture was given. views_split counts
     * the pictures given two or more */
    uint32_t views_most = 0;
    uint32_t views_split = 0;
    uint32_t held_most = 0; /* the most bytes lent at once */
    uint32_t lent_most = 0; /* the most resources lent at once */
    /* the most names of each kind held at once */
    uint32_t meshes_most = 0;
    uint32_t textures_most = 0;
    uint32_t materials_most = 0;
    uint32_t lists_most = 0;
    uint32_t shades_most = 0;
    /* the versions of the palettes given, of which one is held */
    uint32_t palettes_given = 0;
};

class Client {
public:
    Disc disc;
    Textures pvrs;
#ifdef SA_3DS
    /* romfs:/textures.gpu, each place of pvrs's index as the GPU reads it,
     * and its table (engine/3ds/texels.h) */
    FILE *gpu_pack = nullptr;
    FILE *ui_pack = nullptr;
    struct UiEntry { uint32_t place, offset, bytes; };
    std::vector<UiEntry> ui_entries;
    std::vector<uint32_t> gpu_offsets, gpu_bytes;
    /* the pack's bytes read last, from window_at: a PVM's textures lie
     * together in the pack, and one read of the window serves the run of
     * them a stage loads, where a read of each took a request of the file
     * system each */
    std::vector<uint8_t> gpu_window;
    uint32_t gpu_window_at = 0;
    /* a texture of the index from the pack, or SA_NULL where the pack has
     * none of it */
    sa_handle packed_texture(int place);
#endif
    sa_engine *engine = nullptr;
    Names names;
    std::set<uint32_t> alive;
    /* the newest task made: serials rise, so one at or below it not alive is
     * dead */
    uint32_t newest = 0;
    std::map<std::string, uint32_t> failures;
    /* each resource's bytes, lent until its SA_EVENT_RETIRED */
    FlatMap<sa_handle, std::vector<uint8_t>> lent;
    std::vector<sa_handle> stale; /* released, not yet tried by a draw */
    std::set<uint32_t> shades_given; /* in the open picture */
    std::set<uint32_t> scene_shades; /* given to the open scene */
    /* Fast direct-mapped lookup caches to avoid per-draw red-black tree walks. */
    static constexpr uint32_t MESH_CACHE_BITS = 10;
    static constexpr uint32_t MESH_CACHE_SIZE = 1U << MESH_CACHE_BITS;
    static constexpr uint32_t MAT_CACHE_BITS = 10;
    static constexpr uint32_t MAT_CACHE_SIZE = 1U << MAT_CACHE_BITS;
    static constexpr uint32_t TEX_CACHE_BITS = 9;
    static constexpr uint32_t TEX_CACHE_SIZE = 1U << TEX_CACHE_BITS;
    struct MeshSlot {
        uint32_t id = SA_CAP_NONE;
        uint32_t gen = 0;
        Mesh *mesh = nullptr;
    };
    struct HandleSlot {
        uint32_t id = SA_CAP_NONE;
        sa_handle handle = SA_NULL;
    };
    MeshSlot mesh_cache[MESH_CACHE_SIZE];
    HandleSlot mat_cache[MAT_CACHE_SIZE];
    HandleSlot tex_cache[TEX_CACHE_SIZE];
    uint32_t shade_seen[256] = {};
    uint32_t shade_seen_count = 0;
    uint32_t last_shade_id = SA_CAP_NONE;
    std::vector<sa_point> tri_scratch;
#ifdef SA_3DS
    std::vector<uint32_t> scene_mat_preload;
#endif
    void clear_caches();
    bool in_scene = false; /* between SA_CAP_SCENE and SA_CAP_SCENE_END */
    Scenes scenes;
    uint32_t births = 0;
    uint32_t deaths = 0;
    uint32_t held = 0;
    Totals totals;
    Counts counts;
    std::string textures_out; /* where each decoded texture goes, or none */
    sa_cap_picture picture{};
    bool in_picture = false;
    /* the device refused the last picture's end, and it is the engine's
     * open one still */
    bool unended = false;
    bool quit = false; /* the platform asked the game to end */
    uint32_t from = 0;
    uint32_t count = UINT32_MAX;

    sa_result record(const uint8_t *body, uint32_t size);
    sa_result end();
    sa_handle make(uint32_t kind, uint32_t format,
                   std::vector<uint8_t> &&bytes);
    void release(sa_handle &handle);
    void release_lists_of(uint32_t texture);
    void evict();
    void age_meshes();
    void events();
    bool mesh(uint32_t id, Mesh *&out);
    sa_handle texture(uint32_t id);
    sa_handle materials(uint32_t id);
    void shade(uint32_t id);
    void try_stale();
    void draw(const sa_draw &d);
    void part(const sa_draw &d);
    void sprite(const sa_sprite &s);
    void triangles(const sa_triangles &t, const uint8_t *points);
    void load(const sa_cap_life &life);
    void free_one(const sa_cap_life &life);
    void report();
};

} // namespace pc

#endif
