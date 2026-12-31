/* a capture's records, given to the runtime one at a time. the client
 * holds each resource's bytes until its SA_EVENT_RETIRED */
#include "client.h"

#include <string.h>

#include <algorithm>

#include "basic.h"
#include "png.h"
#ifdef SA_3DS
#include <malloc.h>

#include "load_stats.h"
#include "texels.h"
extern "C" const char *native_disc_extra;
extern "C" int native_text_english;

/* a texture's load's step, which the 3DS's watchdog reports (front.c) */
extern "C" volatile int sa3ds_texture_step;
#endif

namespace pc {

/* lend bytes to a new resource. it returns SA_NULL where the runtime
 * refuses it */
sa_handle Client::make(uint32_t kind, uint32_t format,
                       std::vector<uint8_t> &&bytes)
{
    sa_resource_desc desc{};
    sa_handle handle = SA_NULL;

    desc.kind = kind;
    desc.format = format;
    desc.bytes = static_cast<uint32_t>(bytes.size());
    desc.data = bytes.data();
    sa_result result = sa_resource_create(engine, &desc, &handle);
    if (result != SA_OK) {
        failures["sa_resource_create gave " + std::to_string(result)]++;
        return SA_NULL;
    }
    totals.created++;
#ifdef SA_3DS
    /* the 3DS's backend copies a texture into the GPU's memory as it is
     * made, and reads none of its bytes after: they go now, and the handle's
     * retirement finds an empty loan */
    if (kind == SA_KIND_TEXTURE) {
        bytes = std::vector<uint8_t>();
    }
#endif
    held += static_cast<uint32_t>(bytes.size());
    totals.held_most = std::max(totals.held_most, held);
    lent[handle] = std::move(bytes);
    totals.lent_most =
        std::max(totals.lent_most, static_cast<uint32_t>(lent.size()));
    return handle;
}

void Client::release(sa_handle &handle)
{
    if (handle == SA_NULL) {
        return;
    }
    sa_result result = sa_resource_release(engine, handle);

    if (result != SA_OK) {
        failures["sa_resource_release gave " + std::to_string(result)]++;
    }
    totals.released++;
#ifndef SA_3DS
    stale.push_back(handle);
#endif
    handle = SA_NULL;
}

/* the runtime refuses a list that names a released texture, so each list
 * naming texture goes with it */
void Client::clear_caches()
{
    for (MeshSlot &s : mesh_cache) {
        s.id = SA_CAP_NONE;
        s.mesh = nullptr;
    }
    for (HandleSlot &s : mat_cache) {
        s.id = SA_CAP_NONE;
        s.handle = SA_NULL;
    }
    for (HandleSlot &s : tex_cache) {
        s.id = SA_CAP_NONE;
        s.handle = SA_NULL;
    }
}

void Client::release_lists_of(uint32_t texture)
{
    for (auto &entry : names.material_lists) {
        MaterialList &list = entry.second;

        if (list.handle == SA_NULL) {
            continue;
        }
        for (const sa_cap_material &m : list.materials) {
            if (m.texture == texture) {
                release(list.handle);
                HandleSlot &slot = mat_cache[entry.first & (MAT_CACHE_SIZE - 1)];
                if (slot.id == entry.first) {
                    slot.id = SA_CAP_NONE;
                    slot.handle = SA_NULL;
                }
                break;
            }
        }
    }
}

void Client::evict()
{
    clear_caches();
    for (auto &entry : names.material_lists) {
        release(entry.second.handle);
    }
    for (auto &entry : names.textures) {
        release(entry.second.handle);
        entry.second.tried = false;
    }
    for (auto &entry : names.meshes) {
        release(entry.second.handle);
        entry.second.tried = false;
    }
}

/* a mesh undrawn for over MESH_KEEP pictures is released. a later draw
 * makes it again from its bytes. the meshes lent stay bounded where a
 * capture frees none. end ages them every AGE_EVERY pictures */
constexpr uint32_t MESH_KEEP = 30;
constexpr uint32_t AGE_EVERY = 16;

void Client::age_meshes()
{
    for (auto &entry : names.meshes) {
        Mesh &m = entry.second;

        if (m.handle != SA_NULL && picture.picture - m.drawn > MESH_KEEP) {
            release(m.handle);
            m.tried = false;
            MeshSlot &slot = mesh_cache[entry.first & (MESH_CACHE_SIZE - 1)];
            if (slot.id == entry.first) {
                slot.id = SA_CAP_NONE;
                slot.mesh = nullptr;
            }
        }
    }
}

/* take what the engine reports. a retired resource's bytes go back */
void Client::events()
{
    sa_event event;

    while (sa_event_poll(engine, &event) == SA_OK) {
        if (event.kind == SA_EVENT_RETIRED) {
            auto found = lent.find(event.handle);

            if (found == lent.end()) {
                failures["a retirement of nothing lent"]++;
                continue;
            }
            held -= static_cast<uint32_t>(found->second.size());
            lent.erase(found);
            totals.retired++;
        } else if (event.kind == SA_EVENT_PRESENTED) {
            totals.presented++;
        } else if (event.kind == SA_EVENT_QUIT) {
            quit = true;
        }
    }
}

bool Client::mesh(uint32_t id, Mesh *&out)
{
    MeshSlot &slot = mesh_cache[id & (MESH_CACHE_SIZE - 1)];
    const uint32_t gen = names.meshes.rehash_gen();

    if (slot.id == id && slot.gen == gen && slot.mesh != nullptr && slot.mesh->tried) {
        out = slot.mesh;
        return out->ok;
    }
    auto found = names.meshes.find(id);

    if (found == names.meshes.end()) {
        return false;
    }
    Mesh &m = found->second;

    out = &m;
    if (m.tried) {
        if (m.ok) {
            slot.id = id;
            slot.gen = gen;
            slot.mesh = &m;
        }
        return m.ok;
    }
    m.tried = true;
    if (m.bytes.empty()) {
        failures["a mesh whose record holds no model"]++;
        return false;
    }
    std::vector<uint8_t> bytes;
    std::string why;

    m.ok = ninja_to_mesh_bytes(m.bytes, SA_CAP_INLINE_BASE, 0, bytes, why);
    if (!m.ok) {
        failures[why]++;
        return false;
    }
    m.handle = make(SA_KIND_MESH, SA_FORMAT_MESH, std::move(bytes));
    m.ok = m.handle != SA_NULL;
    if (m.ok) {
        slot.id = id;
        slot.gen = gen;
        slot.mesh = &m;
    }
    return m.ok;
}

sa_handle Client::texture(uint32_t id)
{
    HandleSlot &slot = tex_cache[id & (TEX_CACHE_SIZE - 1)];

    if (slot.id == id && slot.handle != SA_NULL) {
        return slot.handle;
    }
    auto found = names.textures.find(id);

    if (found == names.textures.end()) {
        return SA_NULL;
    }
    TextureRecord &t = found->second;
#ifdef SA_3DS
    /* a texture of the disc's index comes ready from the pack: no PVM to
     * read and decompress, no PVR to decode and no texels to convert */
    if (!t.tried && t.texels.empty() && gpu_pack != nullptr) {
        int place = pvrs.find(t.global_index, t.name, t.file);
        bool in_pack = place >= 0 && static_cast<size_t>(place) < gpu_bytes.size() &&
                       ((gpu_bytes[place] & 0x80000000u) != 0 ||
                        gpu_bytes[place] >= sizeof(sa_gpu_texels));

        if (in_pack) {
            uint64_t began = sa3ds_tick();

            t.handle = packed_texture(place);
            /* If the texture existed in the pack and GPU allocation failed
             * (SA_ERR_FULL), mark tried so we don't cascade into pvrs.load()
             * and allocate 4-7 MB of PVM/RGBA on the Old 3DS heap. */
            t.tried = true;
            sa3ds_load.textures += sa3ds_tick() - began;
            sa3ds_load.textures_made++;
        }
    }
#endif
    if (!t.tried) {
        Image image;
        std::string why;

        t.tried = true;
        if (!t.texels.empty()
                ? pvr_decode(t.texels, 0, image, why)
                : pvrs.load(disc, t.global_index, t.name, t.file, image, why)) {
            std::vector<uint8_t> bytes(sizeof(sa_pixels) + image.rgba.size());
            sa_pixels size{image.width, image.height};

            memcpy(bytes.data(), &size, sizeof size);
            memcpy(bytes.data() + sizeof size, image.rgba.data(),
                   image.rgba.size());
            t.handle =
                make(SA_KIND_TEXTURE, SA_FORMAT_PIXELS, std::move(bytes));
            if (!textures_out.empty()) {
                png_write(textures_out + "/" + t.name + ".png", image.width,
                          image.height, image.rgba);
            }
        } else {
            failures[why]++;
        }
#ifdef SA_3DS
        std::vector<uint8_t>().swap(t.texels);
#endif
    }
    if (t.handle != SA_NULL) {
        slot.id = id;
        slot.handle = t.handle;
    }
    return t.handle;
}

sa_handle Client::materials(uint32_t id)
{
    HandleSlot &slot = mat_cache[id & (MAT_CACHE_SIZE - 1)];

    if (slot.id == id && slot.handle != SA_NULL) {
        return slot.handle;
    }
    auto found = names.material_lists.find(id);

    if (found == names.material_lists.end()) {
        return SA_NULL;
    }
    MaterialList &list = found->second;
    if (list.handle != SA_NULL) {
        slot.id = id;
        slot.handle = list.handle;
        return list.handle;
    }
    std::vector<uint8_t> bytes(list.materials.size() * sizeof(sa_material));

    for (size_t i = 0; i < list.materials.size(); i++) {
        const sa_cap_material &c = list.materials[i];
        sa_material m{};

        m.texture = c.flags & SA_MAT_TEXTURE ? texture(c.texture) : SA_NULL;
        if ((c.flags & SA_MAT_TEXTURE) && m.texture == SA_NULL) {
            counts.untextured++;
        }
        m.specular = c.specular;
        m.flags = c.flags;
        m.alpha = c.alpha;
        m.filter = c.filter;
        m.src = c.src;
        m.dst = c.dst;
        m.mip_bias = c.mip_bias;
        m.exponent = c.exponent;
        m.diffuse = c.diffuse;
        memcpy(bytes.data() + i * sizeof m, &m, sizeof m);
    }
    list.handle = make(SA_KIND_MATERIAL, SA_FORMAT_MATERIALS, std::move(bytes));
    if (list.handle != SA_NULL) {
        slot.id = id;
        slot.handle = list.handle;
    }
    return list.handle;
}

void Client::shade(uint32_t id)
{
    if (id == last_shade_id) {
        return;
    }
    bool novel = true;

    if (shade_seen_count <= 256 && shades_given.empty()) {
        for (uint32_t i = 0; i < shade_seen_count; i++) {
            if (shade_seen[i] == id) {
                novel = false;
                break;
            }
        }
        if (novel) {
            if (shade_seen_count < 256) {
                shade_seen[shade_seen_count++] = id;
            } else {
                for (uint32_t i = 0; i < shade_seen_count; i++) {
                    shades_given.insert(shade_seen[i]);
                }
                shades_given.insert(id);
            }
        }
    } else {
        novel = shades_given.insert(id).second;
    }
    last_shade_id = id;
    if (novel) {
        auto found = names.shades.find(id);

        if (found == names.shades.end()) {
            failures["a draw whose shade has no record"]++;
            return;
        }
        if (found->second.mode == SA_SHADE_LIGHTS) {
            auto lights = names.lights.find(id);

            if (lights == names.lights.end()) {
                failures["a shade of lights with no lights"]++;
                return;
            }
            if (sa_present_lights(engine, &lights->second) != SA_OK) {
                failures["lights the runtime refused"]++;
                return;
            }
        }
        sa_present_shade(engine, &found->second);
    }
}

/* each handle released since the last picture goes in a draw or sprite
 * the runtime must refuse. the draw's other names are ones the runtime
 * takes, so only the dead handle can be refused. its shade is SA_CAP_NONE,
 * which no record names. a list's draw takes an empty mesh from the
 * picture's arena. a mesh's draw takes a live list, and goes untried where
 * the client holds none. a list goes untried where a texture was released
 * too. the runtime refuses a list that names a dead texture, whatever
 * became of the list */
void Client::try_stale()
{
    sa_mesh empty{};
    sa_shade shade{};
    uint32_t payload = SA_NO_PAYLOAD;
    sa_handle list = SA_NULL;
    bool texture_went = false;

    if (stale.empty()) {
        return;
    }
    for (sa_handle handle : stale) {
        texture_went =
            texture_went || SA_HANDLE_KIND(handle) == SA_KIND_TEXTURE;
    }
    sa_present_copy(engine, &empty, sizeof empty, &payload);
    shade.head = {SA_REC_SHADE, sizeof shade};
    shade.shade = SA_CAP_NONE;
    shade.mode = SA_SHADE_RAMP;
    sa_present_shade(engine, &shade);
    for (const auto &entry : names.material_lists) {
        if (entry.second.handle != SA_NULL) {
            list = entry.second.handle;
            break;
        }
    }
    for (sa_handle handle : stale) {
        sa_draw d{};
        sa_sprite s{};
        sa_result result;

        d.head = {SA_REC_DRAW, sizeof d};
        d.shade = shade.shade;
        if (SA_HANDLE_KIND(handle) == SA_KIND_MESH) {
            if (list == SA_NULL) {
                continue;
            }
            d.mesh = handle;
            d.materials = list;
            d.payload = SA_NO_PAYLOAD;
            result = sa_present_draw(engine, &d, 1);
        } else if (SA_HANDLE_KIND(handle) == SA_KIND_MATERIAL) {
            if (texture_went) {
                continue;
            }
            d.materials = handle;
            d.payload = payload;
            result = sa_present_draw(engine, &d, 1);
        } else {
            s.head = {SA_REC_SPRITE, sizeof s};
            s.texture = handle;
            result = sa_present_sprite(engine, &s, 1);
        }
        if (result == SA_ERR_HANDLE) {
            totals.stale_refused++;
        } else {
            totals.stale_taken++;
        }
    }
    stale.clear();
}

/* give d as a part of the open scene, its shade first where the scene
 * hasn't had it. age_meshes counts its mesh as drawn by the latest picture */
void Client::part(const sa_draw &d)
{
#ifdef SA_3DS
    /* sa_scene_part() is a no-op on 3DS: defer material/texture pre-warming
     * until SA_CAP_SCENE_END so textures are streamed in ascending
     * textures.gpu file-offset order instead of random RomFS seeks. */
    scene_mat_preload.push_back(d.materials);
    return;
#endif
    Mesh *m = nullptr;

    if (!mesh(d.mesh, m)) {
        scenes.unmade++;
        return;
    }
    m->drawn = picture.picture;
    sa_draw out = d;

    out.mesh = m->handle;
    out.flags |= SA_DRAW_WRITTEN;
    out.materials = materials(d.materials);
    auto shade = names.shades.find(d.shade);

    if (shade != names.shades.end() && scene_shades.insert(d.shade).second &&
        sa_scene_shade(engine, &shade->second) != SA_OK) {
        scenes.refused++;
    }
    if (sa_scene_part(engine, &out, 1) == SA_OK) {
        scenes.parts++;
    } else {
        scenes.refused++;
    }
}

void Client::draw(const sa_draw &d)
{
    Mesh *m = nullptr;

    counts.draws++;
#ifndef SA_3DS
    /* only a task's serial, with neither bit set, can name a dead task */
    if ((d.instance & (SA_INSTANCE_UNOWNED | SA_INSTANCE_SCENE)) == 0 &&
        d.instance <= newest && alive.count(d.instance) == 0) {
        counts.dead++;
    }
#endif
    if (!mesh(d.mesh, m)) {
        counts.unmade++;
        return;
    }
    m->drawn = picture.picture;
    sa_draw out = d;

    out.mesh = m->handle;
    out.flags |= SA_DRAW_WRITTEN;
    out.materials = materials(d.materials);
    out.payload = SA_NO_PAYLOAD;
    shade(d.shade);
    if (sa_present_draw(engine, &out, 1) != SA_OK) {
        counts.refused++;
    }
}

void Client::sprite(const sa_sprite &s)
{
    sa_sprite out = s;

    counts.sprites++;
    out.head.kind = SA_REC_SPRITE;
    out.texture = texture(s.texture);
    if (out.texture == SA_NULL) {
        counts.untextured++;
    }
    if (sa_present_sprite(engine, &out, 1) != SA_OK) {
        counts.refused++;
    }
}

void Client::triangles(const sa_triangles &t, const uint8_t *points)
{
    sa_triangles out = t;
    uint32_t n = sa_triangles_points(t.form, t.count);

    /* a list of no points draws nothing, and the engine would refuse it.
     * the readout writes one for each line it has nothing to print on */
    if (n == 0) {
        return;
    }
    tri_scratch.resize(n);
    memcpy(tri_scratch.data(), points, n * sizeof(sa_point));
    out.head.kind = SA_REC_TRIANGLES;
    out.texture = t.flags & SA_TRIANGLES_TEXTURE ? texture(t.texture) : SA_NULL;
    if ((t.flags & SA_TRIANGLES_TEXTURE) && out.texture == SA_NULL) {
        counts.untextured++;
    }
    if (sa_present_triangles(engine, &out, tri_scratch.data()) != SA_OK) {
        counts.refused++;
    }
}

void Client::load(const sa_cap_life &life)
{
    if (life.kind == SA_KIND_TEXTURE) {
        texture(life.id);
    } else {
        Mesh *m = nullptr;

        mesh(life.id, m);
    }
}

/* no later record names what a free names, so its name goes with it */
void Client::free_one(const sa_cap_life &life)
{
    if (life.kind == SA_KIND_TEXTURE) {
        HandleSlot &tslot = tex_cache[life.id & (TEX_CACHE_SIZE - 1)];
        if (tslot.id == life.id) {
            tslot.id = SA_CAP_NONE;
            tslot.handle = SA_NULL;
        }
        auto found = names.textures.find(life.id);

        if (found != names.textures.end()) {
            release_lists_of(life.id);
            release(found->second.handle);
            names.textures.erase(found);
        }
    } else if (life.kind == SA_KIND_MATERIAL) {
        HandleSlot &mslot = mat_cache[life.id & (MAT_CACHE_SIZE - 1)];
        if (mslot.id == life.id) {
            mslot.id = SA_CAP_NONE;
            mslot.handle = SA_NULL;
        }
        auto found = names.material_lists.find(life.id);

        if (found != names.material_lists.end()) {
            release(found->second.handle);
            names.material_lists.erase(found);
        }
    } else if (life.kind == SA_CAP_MATERIAL) {
        names.materials.erase(life.id);
    } else if (life.kind == SA_REC_SHADE) {
        names.shades.erase(life.id);
        names.lights.erase(life.id);
    } else {
        MeshSlot &slot = mesh_cache[life.id & (MESH_CACHE_SIZE - 1)];
        if (slot.id == life.id) {
            slot.id = SA_CAP_NONE;
            slot.mesh = nullptr;
        }
        auto found = names.meshes.find(life.id);

        if (found != names.meshes.end()) {
            release(found->second.handle);
            names.meshes.erase(found);
        }
    }
#ifdef SA_3DS
    /* On 3DS, sa_resource_release retires synchronously: drain retired lent[]
     * buffers immediately so stage-unload SA_CAP_FREE bursts reclaim heap
     * before the next stage's SA_CAP_SCENE allocates. */
    events();
#endif
}

static void most(uint32_t &most, size_t now)
{
    most = std::max(most, static_cast<uint32_t>(now));
}

/* end the engine's open picture. a picture the device refuses stays open
 * and whole, so its end is tried once more. one refused twice stays open,
 * for the next SA_CAP_PICTURE to end first */
sa_result Client::end()
{
    sa_result ended = sa_present_end(engine);

    if (ended == SA_ERR_UNSUPPORTED) {
        ended = sa_present_end(engine);
    }
    unended = ended == SA_ERR_UNSUPPORTED;
    if (ended != SA_OK) {
        return ended;
    }
    totals.refused += counts.refused;
    totals.views_most = std::max(totals.views_most, counts.views);
    totals.views_split += counts.views > 1 ? 1 : 0;
    if (picture.picture % AGE_EVERY == 0) {
        age_meshes();
    }
    events();
    return SA_OK;
}

/* take one record of a capture, with sa_pc_client_record's results */
sa_result Client::record(const uint8_t *body, uint32_t size)
{
    sa_record_head head;

    if (size < sizeof head) {
        return SA_ERR_INVALID;
    }
    memcpy(&head, body, sizeof head);
    if (head.size < sizeof head || head.size > size) {
        return SA_ERR_INVALID;
    }
    /* the fewest bytes each record holds, which a newer capture may follow
     * with more. a picture's record may stop before clear_right, as a
     * draw's may before view */
    uint32_t need = 0;

    switch (head.kind) {
    case SA_CAP_MESH: need = sizeof(sa_cap_mesh); break;
    case SA_CAP_TEXTURE: need = sizeof(sa_cap_texture); break;
    case SA_CAP_TEXELS: need = sizeof(sa_cap_texels); break;
    case SA_CAP_MATERIAL: need = sizeof(sa_cap_material); break;
    case SA_CAP_MATERIALS: need = sizeof(sa_cap_materials); break;
    case SA_CAP_PALETTES: need = sizeof(sa_cap_palettes); break;
    case SA_CAP_PICTURE: need = offsetof(sa_cap_picture, clear_right); break;
    case SA_REC_SHADE: need = sizeof(sa_shade); break;
    case SA_REC_LIGHTS: need = sizeof(sa_lights); break;
    case SA_REC_DRAW: need = offsetof(sa_draw, view); break;
    case SA_REC_VIEW: need = sizeof(sa_picture_view); break;
    case SA_CAP_SPRITE: need = sizeof(sa_sprite); break;
    case SA_CAP_TRIANGLES: need = sizeof(sa_triangles); break;
    case SA_CAP_LOAD: need = sizeof(sa_cap_life); break;
    case SA_CAP_FREE: need = sizeof(sa_cap_life); break;
    case SA_CAP_END: need = sizeof(sa_cap_end); break;
    case SA_CAP_SCENE: need = sizeof(sa_scene); break;
    case SA_CAP_SCENE_END: need = sizeof(sa_cap_scene_end); break;
    case SA_CAP_SCENE_ENDED: need = sizeof(sa_scene); break;
    case SA_CAP_SCENE_LIGHTING: need = sizeof(sa_lighting); break;
    case SA_REC_TASK_CREATE: need = sizeof(sa_task_create); break;
    case SA_REC_TASK_DESTROY: need = sizeof(sa_task_destroy); break;
    default: break;
    }
    if (head.size < need) {
        return SA_ERR_INVALID;
    }
    switch (head.kind) {
    case SA_CAP_MESH: {
        sa_cap_mesh m;
        memcpy(&m, body, sizeof m);
        uint32_t old_gen = names.meshes.rehash_gen();
        Mesh &mesh = names.meshes[m.mesh];
        if (names.meshes.rehash_gen() != old_gen) {
            clear_caches();
        }
        if (m.format == SA_MESH_NINJA_INLINE) {
            mesh.bytes.assign(body + sizeof m, body + head.size);
        }
        MeshSlot &slot = mesh_cache[m.mesh & (MESH_CACHE_SIZE - 1)];
        if (slot.id == m.mesh) {
            slot.id = SA_CAP_NONE;
            slot.mesh = nullptr;
        }
        most(totals.meshes_most, names.meshes.size());
        break;
    }
    case SA_CAP_TEXTURE: {
        sa_cap_texture t;
        memcpy(&t, body, sizeof t);
        TextureRecord &texture = names.textures[t.texture];
        texture.global_index = t.global_index;
        texture.file = t.file;
        texture.name.assign(t.name, strnlen(t.name, sizeof t.name));
        texture.texels.clear();
        HandleSlot &tslot = tex_cache[t.texture & (TEX_CACHE_SIZE - 1)];
        if (tslot.id == t.texture) {
            tslot.id = SA_CAP_NONE;
            tslot.handle = SA_NULL;
        }
        most(totals.textures_most, names.textures.size());
        break;
    }
    case SA_CAP_TEXELS: {
        sa_cap_texels t;
        memcpy(&t, body, sizeof t);
        std::vector<uint8_t> &texels = names.textures[t.texture].texels;
        texels.insert(texels.end(), body + sizeof t, body + head.size);
        HandleSlot &tslot = tex_cache[t.texture & (TEX_CACHE_SIZE - 1)];
        if (tslot.id == t.texture) {
            tslot.id = SA_CAP_NONE;
            tslot.handle = SA_NULL;
        }
        break;
    }
    case SA_CAP_MATERIAL: {
        sa_cap_material m;
        memcpy(&m, body, sizeof m);
        names.materials[m.material] = m;
        most(totals.materials_most, names.materials.size());
        break;
    }
    case SA_CAP_MATERIALS: {
        sa_cap_materials m;
        memcpy(&m, body, sizeof m);
        if (head.size < sizeof m + m.count * sizeof(uint32_t)) {
            return SA_ERR_INVALID;
        }
        std::vector<sa_cap_material> &made =
            names.material_lists[m.materials].materials;
        made.assign(m.count, sa_cap_material{});
        for (uint32_t i = 0; i < m.count; i++) {
            uint32_t id;
            memcpy(&id, body + sizeof m + (i * sizeof id), sizeof id);
            auto material = names.materials.find(id);

            if (material != names.materials.end()) {
                made[i] = material->second;
            }
        }
        HandleSlot &mslot = mat_cache[m.materials & (MAT_CACHE_SIZE - 1)];
        if (mslot.id == m.materials) {
            mslot.id = SA_CAP_NONE;
            mslot.handle = SA_NULL;
        }
        most(totals.lists_most, names.material_lists.size());
        break;
    }
    case SA_REC_SHADE: {
        sa_shade s;
        memcpy(&s, body, sizeof s);
        names.shades[s.shade] = s;
        most(totals.shades_most, names.shades.size());
        break;
    }
    case SA_REC_LIGHTS: {
        sa_lights l;
        memcpy(&l, body, sizeof l);
        l.head = {SA_REC_LIGHTS, sizeof l};
        names.lights[l.shade] = l;
        break;
    }
    case SA_CAP_PALETTES: {
        /* the version before ends here, and no later picture names it. one
         * among a picture's draws shades the draws after it */
        Palettes &p = names.palettes;
        const size_t at = offsetof(sa_cap_palettes, words);
        memcpy(&p.id, body + offsetof(sa_cap_palettes, palettes), sizeof p.id);
        p.record.head = {SA_REC_PALETTES, sizeof p.record};
        memcpy(p.record.words, body + at,
               std::min<size_t>(sizeof p.record.words, head.size - at));
        totals.palettes_given++;
        if (in_picture && sa_present_palettes(engine, &p.record) != SA_OK) {
            failures["palettes the runtime refused"]++;
        }
        break;
    }
    case SA_CAP_LOAD: {
        sa_cap_life life;
        memcpy(&life, body, sizeof life);
        load(life);
        break;
    }
    case SA_CAP_FREE: {
        sa_cap_life life;
        memcpy(&life, body, sizeof life);
        free_one(life);
        break;
    }
    case SA_REC_TASK_CREATE: {
        sa_task_create t;
        memcpy(&t, body, sizeof t);
#ifndef SA_3DS
        alive.insert(t.task);
#endif
        newest = std::max(newest, t.task);
        births++;
        break;
    }
    case SA_REC_TASK_DESTROY: {
        sa_task_destroy t;
        memcpy(&t, body, sizeof t);
#ifndef SA_3DS
        alive.erase(t.task);
#endif
        deaths++;
        sa_present_ended(engine, t.task);
        break;
    }
    case SA_CAP_PICTURE: {
        /* a picture the device refused ends before another begins. while
         * the device refuses it, the runtime gets none of the pictures
         * after it */
        if (unended) {
            sa_result ended = end();

            if (ended != SA_OK) {
                return ended;
            }
        }
        picture = sa_cap_picture{};
        memcpy(&picture, body, std::min<size_t>(sizeof picture, head.size));
        in_picture = picture.picture >= from && picture.picture - from < count;
        if (!in_picture) {
            break;
        }
        sa_picture p{};
        sa_fog fog{};
        /* without its other corners, the background is clear alone */
        bool corners = picture.clear_right != 0 || picture.clear_below != 0;

        p.head = {SA_REC_PICTURE, sizeof p};
        p.tick = picture.tick;
        p.flags = static_cast<uint16_t>(picture.flags & SA_PICTURE_CUT);
        p.view = picture.view;
        p.back[0] = picture.clear;
        p.back[1] = corners ? picture.clear_right : picture.clear;
        p.back[2] = corners ? picture.clear_below : picture.clear;
        fog.head = {SA_REC_FOG, sizeof fog};
        fog.color = picture.fog;
        fog.density = picture.fog_density;
        memcpy(fog.table, picture.fog_table, sizeof fog.table);
        counts = Counts{};
        if (!shades_given.empty()) {
            shades_given.clear();
        }
        shade_seen_count = 0;
        last_shade_id = SA_CAP_NONE;
        sa_result begun = sa_present_begin(engine, &p);
        if (begun != SA_OK) {
            /* the engine refuses a picture where its events fill their
             * ring. only a poll empties it, and end polls only once a
             * picture ends */
            events();
            return begun;
        }
        sa_present_fog(engine, &fog);
        if (names.palettes.bytes() == 0 ||
            names.palettes.id != picture.palettes ||
            sa_present_palettes(engine, &names.palettes.record) != SA_OK) {
            failures["a picture whose palettes have no record"]++;
        }
#ifdef SA_3DS
        stale.clear();
#else
        try_stale();
#endif
        break;
    }
    case SA_CAP_SCENE: {
#ifdef SA_3DS
        events();
        scene_mat_preload.clear();
#endif
        sa_scene s;
        memcpy(&s, body, sizeof s);
        s.head = {SA_REC_SCENE, sizeof s};
        in_scene = true;
        scene_shades.clear();
        scenes.begun++;
        if (sa_scene_begin(engine, &s) != SA_OK) {
            scenes.refused++;
        }
        break;
    }
    case SA_CAP_SCENE_LIGHTING: {
        sa_lighting l;
        memcpy(&l, body, sizeof l);
        l.head = {SA_REC_LIGHTING, sizeof l};
        if (sa_scene_lighting(engine, &l) == SA_OK) {
            scenes.lit++;
            scenes.sources += l.count;
        } else {
            scenes.refused++;
        }
        break;
    }
    case SA_CAP_SCENE_END: {
        sa_cap_scene_end e;
        memcpy(&e, body, sizeof e);
#ifdef SA_3DS
        if (!scene_mat_preload.empty()) {
            std::sort(scene_mat_preload.begin(), scene_mat_preload.end());
            scene_mat_preload.erase(
                std::unique(scene_mat_preload.begin(), scene_mat_preload.end()),
                scene_mat_preload.end());
            if (gpu_pack != nullptr) {
                struct TexPreload {
                    uint32_t offset;
                    uint32_t id;
                };
                std::vector<TexPreload> tex_order;
                std::vector<uint32_t> seen_tex;

                for (uint32_t mat_id : scene_mat_preload) {
                    auto found = names.material_lists.find(mat_id);

                    if (found == names.material_lists.end() ||
                        found->second.handle != SA_NULL) {
                        continue;
                    }
                    for (const sa_cap_material &c : found->second.materials) {
                        if (c.flags & SA_MAT_TEXTURE) {
                            seen_tex.push_back(c.texture);
                        }
                    }
                }
                std::sort(seen_tex.begin(), seen_tex.end());
                seen_tex.erase(std::unique(seen_tex.begin(), seen_tex.end()),
                               seen_tex.end());
                tex_order.reserve(seen_tex.size());
                for (uint32_t tid : seen_tex) {
                    auto tfound = names.textures.find(tid);

                    if (tfound == names.textures.end() || tfound->second.tried) {
                        continue;
                    }
                    uint32_t off = UINT32_MAX;

                    if (tfound->second.texels.empty()) {
                        int place = pvrs.find(tfound->second.global_index,
                                              tfound->second.name,
                                              tfound->second.file);

                        if (place >= 0 &&
                            static_cast<size_t>(place) < gpu_offsets.size() &&
                            (gpu_bytes[place] & 0x80000000u) == 0) {
                            off = gpu_offsets[place];
                        }
                    }
                    tex_order.push_back({off, tid});
                }
                std::sort(tex_order.begin(), tex_order.end(),
                          [](const TexPreload &a, const TexPreload &b) {
                              return a.offset < b.offset;
                          });
                for (const TexPreload &tp : tex_order) {
                    (void)texture(tp.id);
                }
            }
            for (uint32_t mat_id : scene_mat_preload) {
                (void)materials(mat_id);
            }
            scene_mat_preload.clear();
            scene_mat_preload.shrink_to_fit();
        }
#endif
        in_scene = false;
        scenes.lost += e.lost;
        if (sa_scene_end(engine) != SA_OK) {
            scenes.refused++;
        }
        break;
    }
    case SA_CAP_SCENE_ENDED: {
        sa_scene s;
        memcpy(&s, body, sizeof s);
        scenes.ended++;
        if (sa_scene_ended(engine, s.scene) != SA_OK) {
            scenes.refused++;
        }
#ifdef SA_3DS
        scene_mat_preload.clear();
        events();
#endif
        break;
    }
    case SA_REC_VIEW:
        if (in_picture) {
            sa_picture_view v;
            memcpy(&v, body, sizeof v);
            v.head = {SA_REC_VIEW, sizeof v};
            counts.views++;
            if (sa_present_view(engine, &v) != SA_OK) {
                counts.refused++;
            }
        }
        break;
    case SA_REC_DRAW:
        /* a draw inside a scene is one of its parts, in a picture or between
         * two. a draw that ends before view takes 0, the picture's own */
        if (in_scene || in_picture) {
            sa_draw d{};
            memcpy(&d, body, std::min<size_t>(sizeof d, head.size));
            if (in_scene) {
                part(d);
            } else {
                draw(d);
            }
        }
        break;
    case SA_CAP_SPRITE:
        if (in_picture) {
            sa_sprite s;
            memcpy(&s, body, sizeof s);
            sprite(s);
        }
        break;
    case SA_CAP_TRIANGLES:
        if (in_picture) {
            sa_triangles t;
            memcpy(&t, body, sizeof t);
            if (head.size < sizeof t + sa_triangles_points(t.form, t.count) *
                                           sizeof(sa_point)) {
                return SA_ERR_INVALID;
            }
            triangles(t, body + sizeof t);
        }
        break;
    case SA_CAP_END: {
        sa_cap_end e;
        memcpy(&e, body, sizeof e);
        if (!in_picture) {
            break;
        }
        in_picture = false;
        counts.lost = e.lost;
        sa_result ended = end();
        if (ended != SA_OK) {
            return ended;
        }
        return quit ? SA_PC_QUIT : SA_PC_ENDED;
    }
    default:
        break;
    }
    return SA_OK;
}

void Client::report()
{
    for (const auto &f : failures) {
        printf("failed %u: %s\n", f.second, f.first.c_str());
    }
    printf("resources made %u, released %u, retired %u, %zu lent, at most %u "
           "at once and %u KB; %u pictures shown; %u draws of a dead handle "
           "refused, %u taken; %u draws, sprites, triangles and views "
           "refused\n",
           totals.created, totals.released, totals.retired, lent.size(),
           totals.lent_most, totals.held_most / 1024, totals.presented,
           totals.stale_refused, totals.stale_taken, totals.refused);
    if (scenes.begun != 0) {
        printf("scenes begun %u, ended %u: %u parts given, %u the capture "
               "lost, %u unmade, %u calls refused; lights given to %u, of "
               "%u sources\n",
               scenes.begun, scenes.ended, scenes.parts, scenes.lost,
               scenes.unmade, scenes.refused, scenes.lit, scenes.sources);
    }
    printf("views given: at most %u to a picture, and two or more to %u "
           "pictures\n",
           totals.views_most, totals.views_split);
    printf("names held: %zu meshes, %zu textures, %zu materials, %zu lists "
           "and %zu shades; at most %u, %u, %u, %u and %u\n",
           names.meshes.size(), names.textures.size(), names.materials.size(),
           names.material_lists.size(), names.shades.size(), totals.meshes_most,
           totals.textures_most, totals.materials_most, totals.lists_most,
           totals.shades_most);
    printf("palettes held: %zu bytes, the last of %u versions given\n",
           names.palettes.bytes(), totals.palettes_given);
}

} // namespace pc

extern "C" {

#ifdef SA_3DS
namespace pc {

sa_handle Client::packed_texture(int place)
{
    if (place < 0 || static_cast<size_t>(place) >= gpu_bytes.size() ||
        gpu_bytes[place] < sizeof(sa_gpu_texels)) {
        return SA_NULL;
    }
    if (gpu_bytes[place] & 0x80000000u) {
        auto entry = std::lower_bound(ui_entries.begin(), ui_entries.end(), (uint32_t)place,
            [](const auto &e, uint32_t key) { return e.place < key; });
        if (ui_pack != nullptr && entry != ui_entries.end() &&
            entry->place == (uint32_t)place && entry->bytes >= sizeof(sa_gpu_texels)) {
            std::vector<uint8_t> data(entry->bytes);
            if (!fseek(ui_pack, entry->offset, SEEK_SET) &&
                fread(data.data(), 1, data.size(), ui_pack) == data.size()) {
                sa_gpu_texels h;
                memcpy(&h, data.data(), sizeof h);
                if (h.width == texels_side(h.width) && h.height == texels_side(h.height) &&
                    h.format >= TEXELS_RGBA5551 && h.format <= TEXELS_RGBA4 &&
                    sizeof h + texels_bytes(h.width, h.height, h.format) == data.size()) {
                    return make(SA_KIND_TEXTURE, SA_FORMAT_GPU, std::move(data));
                }
            }
        }
        gpu_bytes[place] &= 0x7fffffffu;
        if (gpu_bytes[place] < sizeof(sa_gpu_texels)) {
            return SA_NULL;
        }
    }
    constexpr uint32_t WINDOW = 128U << 10;
    const uint32_t at = gpu_offsets[place], size = gpu_bytes[place];

    sa3ds_texture_step = 1;
    if (at < gpu_window_at || size > gpu_window.size() ||
        at - gpu_window_at > gpu_window.size() - size) {
        gpu_window.resize(std::max(WINDOW, size));
        gpu_window_at = at;
        size_t got = 0;

        if (fseek(gpu_pack, static_cast<long>(at), SEEK_SET) == 0) {
            got = fread(gpu_window.data(), 1, gpu_window.size(), gpu_pack);
        }
        /* the pack's end shortens the window, and a short read empties it */
        gpu_window.resize(got);
        if (got < size) {
            gpu_window.clear();
            gpu_window.shrink_to_fit();
            failures["can't read a texture from textures.gpu"]++;
            sa3ds_texture_step = 0;
            return SA_NULL;
        }
    }
    std::vector<uint8_t> bytes(gpu_window.begin() + (at - gpu_window_at),
                               gpu_window.begin() + (at - gpu_window_at) + size);
    if (gpu_window.capacity() > WINDOW * 2U) {
        gpu_window.clear();
        gpu_window.shrink_to_fit();
    }
    sa3ds_texture_step = 2;
    sa_handle made = make(SA_KIND_TEXTURE, SA_FORMAT_GPU, std::move(bytes));

    sa3ds_texture_step = 0;
    return made;
}

/* the pack's table, where it matches the index's places */
/* Definitive resolves English text from native_disc_extra. UI art is already
 * packed on 3DS, so redirect only the matching Japanese texture places.
 * Keep the base pack's window intact and fall back on any failed read. */
static void open_english_ui(Client &client)
{
    if (!native_text_english || !native_disc_extra || !client.gpu_pack) return;
    std::string path = std::string(native_disc_extra) + "/UI_EN.BIN";
    FILE *in = fopen(path.c_str(), "rb");
    if (!in) return;

    struct Entry { uint32_t file, gbix, offset, bytes; };
    char magic[4];
    uint32_t count;
    if (fread(magic, 1, 4, in) != 4 || memcmp(magic, "SAE1", 4) ||
        fread(&count, 4, 1, in) != 1 || count == 0 || count > 1024) {
        fclose(in);
        return;
    }
    std::vector<Entry> table(count);
    if (fread(table.data(), sizeof(Entry), count, in) != count) {
        fclose(in);
        return;
    }
    for (const auto &e : table) {
        if (e.bytes < 8 || e.bytes > 524296 || e.offset > 0x7ff00000) continue;
        int place = client.pvrs.find(e.gbix, "", e.file);
        if (place >= 0 && client.pvrs.places()[place].global_index == e.gbix)
            client.ui_entries.push_back({(uint32_t)place, e.offset, e.bytes});
    }
    std::sort(client.ui_entries.begin(), client.ui_entries.end(),
              [](const auto &a, const auto &b) { return a.place < b.place; });
    for (const auto &e : client.ui_entries) client.gpu_bytes[e.place] |= 0x80000000u;
    client.ui_pack = in;
    fprintf(stderr, "sa3ds: %u English UI textures mapped of %u\n",
            (unsigned)client.ui_entries.size(), (unsigned)count);
}

static void open_gpu_pack(Client &client)
{
    FILE *in = fopen("romfs:/textures.gpu", "rb");
    char magic[4];
    uint32_t count = 0;

    if (in == nullptr) {
        return;
    }
    if (fread(magic, 1, 4, in) != 4 || memcmp(magic, TEXELS_MAGIC, 4) != 0 ||
        fread(&count, sizeof count, 1, in) != 1 || count != client.pvrs.count()) {
        fclose(in);
        return;
    }
    std::vector<sa_gpu_pack_entry> entries(count);

    if (fread(entries.data(), sizeof(sa_gpu_pack_entry), count, in) != count) {
        fclose(in);
        return;
    }
    client.gpu_offsets.resize(count);
    client.gpu_bytes.resize(count);
    for (uint32_t i = 0; i < count; i++) {
        client.gpu_offsets[i] = entries[i].offset;
        client.gpu_bytes[i] = entries[i].bytes;
    }
    client.gpu_pack = in;
}

} // namespace pc
#endif

#ifdef SA_3DS
static pc::Client *watched_client;

/* heapwatch's (engine/3ds/heapwatch.c) at each new high of the heap: what
 * the meshes hold */
extern "C" void sa3ds_heap_high(void)
{
    if (!watched_client) {
        return;
    }
    size_t named = 0, record = 0, made = 0, lent_bytes = 0, lent_count = 0;

    for (const auto &entry : watched_client->names.meshes) {
        named++;
        record += entry.second.bytes.capacity();
        made += entry.second.handle != SA_NULL;
    }
    for (const auto &entry : watched_client->lent) {
        lent_count++;
        lent_bytes += entry.second.capacity();
    }
    fprintf(stderr, "sa3ds: heapwatch meshes %zu named, %zu record bytes, %zu made; %zu lent "
            "of %zu bytes, %zu stale\n", named, record, made, lent_count, lent_bytes,
            watched_client->stale.size());
}
#endif

sa_pc_client *sa_pc_client_create(sa_engine *engine, const char *const *roots)
{
    auto *made = new pc::Client;
#ifdef SA_3DS
    watched_client = made;
#endif

    made->engine = engine;
    for (; roots != nullptr && *roots != nullptr; roots++) {
        made->disc.add_root(*roots);
    }
#ifdef SA_3DS
    /* the 3DS reads its SD card too slowly to index the disc as it starts:
     * the build indexes it on the host, into the image's RomFS */
    struct mallinfo before_index = mallinfo();
    if (!made->pvrs.read_index("romfs:/textures.idx")) {
        made->pvrs.index(made->disc, "SONICADV");
    }
    made->pvrs.find(1, "", 0);
    fprintf(stderr, "sa3ds: the texture index took %ld bytes of heap for %u places\n",
            (long)(mallinfo().uordblks - before_index.uordblks), made->pvrs.count());
    open_gpu_pack(*made);
    open_english_ui(*made);
#else
    made->pvrs.index(made->disc, "SONICADV");
#endif
    return reinterpret_cast<sa_pc_client *>(made);
}

sa_result sa_pc_client_record(sa_pc_client *client, const void *record)
{
    sa_record_head head;

    if (client == nullptr || record == nullptr) {
        return SA_ERR_INVALID;
    }
    memcpy(&head, record, sizeof head);
    return reinterpret_cast<pc::Client *>(client)->record(
        static_cast<const uint8_t *>(record), head.size);
}

const uint8_t *sa_pc_client_mesh_bytes(sa_pc_client *client, uint32_t mesh,
                                      uint32_t *bytes)
{
    if (bytes == nullptr) {
        return nullptr;
    }
    *bytes = 0;
    if (client == nullptr) {
        return nullptr;
    }
    auto *c = reinterpret_cast<pc::Client *>(client);
    const pc::Client::MeshSlot &slot =
        c->mesh_cache[mesh & (pc::Client::MESH_CACHE_SIZE - 1)];

    if (slot.id == mesh && slot.gen == c->names.meshes.rehash_gen() &&
        slot.mesh != nullptr && !slot.mesh->bytes.empty()) {
        *bytes = static_cast<uint32_t>(slot.mesh->bytes.size());
        return slot.mesh->bytes.data();
    }
    const auto &meshes = c->names.meshes;
    auto found = meshes.find(mesh);

    if (found == meshes.end() || found->second.bytes.empty()) {
        return nullptr;
    }
    *bytes = static_cast<uint32_t>(found->second.bytes.size());
    return found->second.bytes.data();
}

void sa_pc_client_report(sa_pc_client *client)
{
    reinterpret_cast<pc::Client *>(client)->report();
}

sa_result sa_pc_client_destroy(sa_pc_client *client)
{
    if (client == nullptr) {
        return SA_ERR_INVALID;
    }
    auto *c = reinterpret_cast<pc::Client *>(client);
    /* sa_pc_retire refuses with a picture open, so it runs before evict */
    sa_result result = sa_pc_retire(c->engine);

    if (result != SA_OK) {
        return result;
    }
    /* sa_pc_retire queues the SA_EVENT_RETIRED of each release evict makes */
    c->evict();
    result = sa_pc_retire(c->engine);
    c->events();
    /* a byte whose retirement never came is the engine's to read yet */
    if (result == SA_OK && !c->lent.empty()) {
        result = SA_ERR_INVALID;
    }
    if (result == SA_OK) {
#ifdef SA_3DS
        if (c->ui_pack) fclose(c->ui_pack);
        if (c->gpu_pack) fclose(c->gpu_pack);
#endif
        delete c;
    }
    return result;
}

} // extern "C"
