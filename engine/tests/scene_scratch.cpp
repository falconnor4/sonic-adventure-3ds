/* a large palette mesh followed by smaller meshes that use the optional
 * scratch lists, then the large mesh again. exercise every shading mode,
 * environment mapping and absent normals without any owner data */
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
    return 0;
}
