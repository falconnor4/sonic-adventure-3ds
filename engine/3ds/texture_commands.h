#ifndef SA3DS_TEXTURE_COMMANDS_H
#define SA3DS_TEXTURE_COMMANDS_H
#include <3ds.h>
#include <citro3d.h>

/* A backend-owned 2D texture keeps its address and immutable binding words.
 * Sampling changes only param; a replacement texture prepares a new packet. */
struct sa3ds_texture_commands {
    const void *data = nullptr;
    u32 words[8]{};
};
static inline sa3ds_texture_commands sa3ds_make_texture_commands(const C3D_Tex &tex)
{
    sa3ds_texture_commands out;
    out.data = tex.data;
    out.words[0] = tex.border;
    out.words[1] = GPUCMD_HEADER(1, 15, GPUREG_TEXUNIT0_BORDER_COLOR) | (4U << 20);
    out.words[2] = tex.dim;
    out.words[3] = tex.param;
    out.words[4] = tex.lodParam;
    out.words[5] = osConvertVirtToPhys(tex.data) >> 3;
    out.words[6] = tex.fmt;
    out.words[7] = GPUCMD_HEADER(0, 15, GPUREG_TEXUNIT0_TYPE);
    return out;
}
extern "C" {
extern const C3D_Tex *sa3ds_bound_texture;
extern const sa3ds_texture_commands *sa3ds_bound_texture_commands;
}
#endif
