/* a large palette mesh followed by smaller meshes that use the optional
 * scratch lists, then the large mesh again. exercise every shading mode,
 * environment mapping and absent normals without any owner data */
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstddef>
#include <new>
#include <vector>
#include "scene.h"
#include "sa_sa1.h"
int main() {
    pc::Scene scene;
    scene.open(SA_PC_BLEND_ORDER);
    std::vector<float> points(8193 * 3), normals(points.size());
    for (size_t i = 0; i < points.size(); ++i) {
        points[i] = float(int(i % 23) - 11) / 8;
        normals[i] = float(int(i % 5) - 2) / 4;
    }
    struct Set { sa_meshset head; uint16_t corners[3]; uint16_t pad; } set{};
    set.head.corners = 3;
    set.corners[0] = 0; set.corners[1] = 64; set.corners[2] = 127;
    pc::MeshView mesh{};
    mesh.points = points.data(); mesh.normals = normals.data();
    mesh.sets = reinterpret_cast<const uint8_t *>(&set);
    mesh.meshsets = mesh.materials = mesh.triangles = 1;
    sa_picture picture{};
    picture.view.world_to_view[0] = picture.view.world_to_view[5] = picture.view.world_to_view[10] = 1;
    sa_draw draw{};
    draw.object_to_world[0] = draw.object_to_world[5] = draw.object_to_world[10] = 1;
    sa_material mat{}; mat.alpha = 255; mat.diffuse = 0xffa08060;
    uint32_t texture = 0;
    sa_lights lights{};
    sa_shade shade{};
    shade.light[0] = 0.3f; shade.light[1] = -0.7f; shade.light[2] = 0.4f;
    shade.ambient = 0.3f; shade.diffuse = 0.7f;
    std::vector<uint32_t> palettes(SA_PALETTES * SA_PALETTE_ENTRIES * 2 + SA_UNLIT_OFFSETS);
    for (size_t i = 0; i < palettes.size(); ++i) palettes[i] = uint32_t(i * 0x112233u) | 0xff000000u;
    unsigned long long hash = 1469598103934665603ULL;
    auto show = [&](uint32_t count, uint8_t mode, bool env, bool normal) {
        mesh.count = count; mesh.normals = normal ? normals.data() : nullptr;
        mat.flags = env ? SA_MAT_ENV : 0; shade.mode = mode;
        scene.begin(picture); scene.palettes(palettes.data());
        scene.draw(draw, mesh, &mat, &texture, shade, mode == SA_SHADE_LIGHTS ? &lights : nullptr);
        scene.finish();
        for (const auto &v : scene.vertices()) {
            const auto *bytes = reinterpret_cast<const unsigned char *>(&v);
            for (size_t i = 0; i < sizeof(v); ++i) { hash ^= bytes[i]; hash *= 1099511628211ULL; }
        }
    };
    show(8193, SA_SHADE_PALETTE, false, true);
    for (int repeat = 0; repeat < 2; ++repeat)
        for (uint8_t mode = SA_SHADE_PALETTE; mode <= SA_SHADE_LIGHTS; ++mode)
            for (bool env : {false, true})
                for (bool normal : {true, false}) show(128, mode, env, normal);
    show(8193, SA_SHADE_PALETTE, false, true);
    /* recorded from the original all-buffers allocation path on this
     * synthetic scene: positions, colors and UVs must all stay unchanged */
    if (hash != 0xeeb020bfcee8f07bULL) {
        std::fprintf(stderr, "scratch-buffer scene changed: %016llx\n", hash);
        return 1;
    }
    /* Palette point colors and material overrides must share RGBA byte
     * order, including the per-point unlit offset and constant tint. */
    {
        pc::MeshView colored = mesh; colored.count = 128;
        sa_draw tinted = draw; tinted.tint = 0x7f123456;
        sa_shade palette = shade; palette.mode = SA_SHADE_PALETTE;
        uint32_t tex = 1;
        for (uint32_t i : {0U, 64U, 127U})
            palettes[SA_PALETTES * SA_PALETTE_ENTRIES * 2 + i] = 0x7f123456;
        for (uint32_t flags : {uint32_t(SA_MAT_CONSTANT), uint32_t(SA_MAT_WHITE),
                              uint32_t(SA_MAT_UNLIT | SA_MAT_TEXTURE | SA_MAT_BLEND),
                              uint32_t(SA_MAT_CONSTANT | SA_MAT_UNLIT | SA_MAT_TEXTURE | SA_MAT_BLEND)}) {
            sa_material material = mat; material.flags = flags; material.alpha = 0x99;
            uint32_t expected = flags & SA_MAT_CONSTANT ? 0x99563412
                                : flags & SA_MAT_WHITE ? 0xffffffff : 0x99ffffff;
            scene.begin(picture); scene.palettes(palettes.data());
            scene.draw(tinted, colored, &material, &tex, palette);
            scene.finish();
            if (scene.vertices().size() != 3) {
                std::fprintf(stderr, "palette material triangle missing\n"); return 1;
            }
            for (const auto &vertex : scene.vertices()) {
                if (vertex.base != expected ||
                    ((flags & SA_MAT_UNLIT) && vertex.offset != 0x7f563412)) {
                    std::fprintf(stderr, "palette material byte order changed\n"); return 1;
                }
            }
        }
    }
    /* Retained blend spans survive vector growth and refresh their view
     * depths. Compare cached frames with a fresh placement of the same
     * opaque and blended draws; three 3000-triangle spans exceed the initial
     * blend capacity. */
    {
        struct Many { sa_meshset head; uint16_t corners[9000]; } many{};
        many.head.corners = 9000;
        for (uint32_t i = 0; i < 9000; i++) many.corners[i] = i % 128;
        pc::MeshView large = mesh;
        large.count = 128; large.serial = 1; large.triangles = 3000;
        large.sets = reinterpret_cast<const uint8_t *>(&many);
        pc::Scene cached, fresh;
        cached.open(SA_PC_BLEND_TRIANGLE); cached.reuse(true);
        fresh.open(SA_PC_BLEND_TRIANGLE);
        for (uint32_t frame = 0; frame < 3; frame++) {
            sa_picture view = picture; view.view.world_to_view[11] = float(frame) / 8;
            cached.begin(view); fresh.begin(view);
            cached.palettes(palettes.data()); fresh.palettes(palettes.data());
            for (uint32_t j = 0; j < 4; j++) {
                sa_draw placed = draw; placed.object_to_world[11] = float(j) / 2;
                sa_material material = mat; material.flags = j ? SA_MAT_BLEND : 0;
                sa_shade palette = shade; palette.mode = SA_SHADE_PALETTE;
                cached.draw(placed, large, &material, &texture, palette);
                fresh.draw(placed, large, &material, &texture, palette);
            }
            cached.finish(); fresh.finish();
            if (cached.vertices().size() != fresh.vertices().size() ||
                cached.batches().size() != fresh.batches().size() ||
                std::memcmp(cached.vertices().data(), fresh.vertices().data(),
                            fresh.vertices().size() * sizeof(pc::Vertex)) != 0 ||
                std::memcmp(cached.batches().data(), fresh.batches().data(),
                            fresh.batches().size() * sizeof(pc::Batch)) != 0) {
                std::fprintf(stderr, "retained blend span changed\n"); return 1;
            }
        }
        uint64_t worked, taken;
        cached.reuse_counts(worked, taken);
        if (taken == 0) {
            std::fprintf(stderr, "retained blend span was not exercised\n"); return 1;
        }
    }
    /* Parsed mesh bounds reject nonfinite and just-outside inputs. The
     * additional state bit must never alter a generated vertex. */
    struct SmallMesh {
        sa_mesh head;
        float points[9];
        Set set;
    } small{};
    small.head.points = 3;
    small.head.meshsets = small.head.materials = 1;
    small.set.head.corners = 3;
    small.set.corners[0] = 0; small.set.corners[1] = 1; small.set.corners[2] = 2;
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    struct PointCase { float value; bool bounded; } point_cases[] = {
        {0.0F, true}, {-0.0F, true}, {0x1p20F, true}, {-0x1p20F, true},
        {std::nextafter(0x1p20F, inf), false},
        {std::nextafter(-0x1p20F, -inf), false},
        {inf, false}, {-inf, false}, {nan, false}
    };
    pc::MeshView parsed;
    for (const auto &c : point_cases) {
        small.points[0] = c.value;
        if (!pc::mesh_view(&small, sizeof small, parsed) || parsed.bounded_points != c.bounded) {
            std::fprintf(stderr, "point bounds changed\n"); return 1;
        }
    }
    small.points[0] = 0x1p20F;
    if (!pc::mesh_view(&small, sizeof small, parsed)) return 1;
    struct MatrixCase { float scale, place; bool bounded; } matrix_cases[] = {
        {1.0F, 0.0F, true}, {0x1p10F, 0x1p30F, true},
        {std::nextafter(0x1p10F, inf), 0.0F, false},
        {1.0F, std::nextafter(0x1p30F, inf), false},
        {nan, 0.0F, false}, {1.0F, inf, false}
    };
    mat.flags = 0; shade.mode = SA_SHADE_LINEAR;
    for (const auto &c : matrix_cases) {
        draw.object_to_world[0] = c.scale; draw.object_to_world[3] = c.place;
        scene.begin(picture);
        scene.draw(draw, parsed, &mat, &texture, shade);
        scene.finish();
        if (scene.batches().size() != 1 ||
            ((scene.batches()[0].state.flags & pc::BATCH_BOUNDED_WORLD) != 0) != c.bounded) {
            std::fprintf(stderr, "world bounds changed\n"); return 1;
        }
        auto proved = scene.vertices();
        if (c.bounded) {
            for (const auto &v : proved) for (float x : v.at) {
                if (!(std::fabs(x) < 0x1p33F)) return 1;
            }
        }
        parsed.bounded_points = false;
        scene.begin(picture);
        scene.draw(draw, parsed, &mat, &texture, shade);
        scene.finish();
        if (proved.size() != scene.vertices().size() ||
            std::memcmp(proved.data(), scene.vertices().data(), proved.size() * sizeof(pc::Vertex)) != 0) {
            std::fprintf(stderr, "bounds metadata changed vertices\n"); return 1;
        }
        parsed.bounded_points = true;
    }
    /* UV proof is strict at +/-256, includes both components of every
     * corner, and never applies to generated environment coordinates. */
    struct UvMesh { SmallMesh mesh; float uv[6]; } uv_mesh{};
    uv_mesh.mesh = small;
    uv_mesh.mesh.set.head.flags = SA_MESHSET_UV;
    struct UvCase { float value; bool bounded; } uv_cases[] = {
        {0.0F, true}, {-0.0F, true},
        {std::nextafter(256.0F, 0.0F), true},
        {std::nextafter(-256.0F, 0.0F), true},
        {256.0F, false}, {-256.0F, false}, {4096.0F, false},
        {inf, false}, {-inf, false}, {nan, false}
    };
    std::memset(draw.object_to_world, 0, sizeof draw.object_to_world);
    draw.object_to_world[0] = draw.object_to_world[5] = draw.object_to_world[10] = 1.0F;
    for (const auto &c : uv_cases) for (int component = 0; component < 6; component++) {
        std::memset(uv_mesh.uv, 0, sizeof uv_mesh.uv);
        uv_mesh.uv[component] = c.value;
        if (!pc::mesh_view(&uv_mesh, sizeof uv_mesh, parsed) || parsed.bounded_uv != c.bounded) {
            std::fprintf(stderr, "UV bounds changed\n"); return 1;
        }
        for (bool env : {false, true}) {
            parsed.bounded_uv = c.bounded;
            mat.flags = env ? SA_MAT_ENV : 0;
            scene.begin(picture);
            scene.draw(draw, parsed, &mat, &texture, shade);
            scene.finish();
            if (scene.batches().size() != 1 ||
                ((scene.batches()[0].state.flags & pc::BATCH_BOUNDED_UV) != 0) != (c.bounded && !env)) {
                std::fprintf(stderr, "UV proof applied to an unproved draw\n"); return 1;
            }
            auto proved = scene.vertices();
            parsed.bounded_uv = false;
            scene.begin(picture);
            scene.draw(draw, parsed, &mat, &texture, shade);
            scene.finish();
            if (proved.size() != scene.vertices().size() ||
                std::memcmp(proved.data(), scene.vertices().data(), proved.size() * sizeof(pc::Vertex)) != 0) {
                std::fprintf(stderr, "UV proof changed vertices\n"); return 1;
            }
        }
    }
    return 0;
}
