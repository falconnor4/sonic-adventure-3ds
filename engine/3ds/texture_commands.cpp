/* citro3d 1.7.1 source/texture.c, C3Di_SetTex: a 2D unit-zero binding is
 * eight command words. Keep context dirty flags and texture-cache handling
 * in citro3d; only the binding's serialization uses the retained packet. */
#include <stdio.h>
#include <string.h>
#include "texture_commands.h"
extern "C" {
const C3D_Tex *sa3ds_bound_texture;
const sa3ds_texture_commands *sa3ds_bound_texture_commands;
void __real_C3Di_SetTex(int unit, C3D_Tex *tex);
void __wrap_C3Di_SetTex(int unit, C3D_Tex *tex)
{
    static bool checked, disabled;
    const sa3ds_texture_commands *p = sa3ds_bound_texture_commands;
    if (disabled || unit != 0 || tex != sa3ds_bound_texture || p == nullptr ||
        C3D_TexGetType(tex) != GPU_TEX_2D || tex->data != p->data ||
        tex->border != p->words[0] || tex->dim != p->words[2] ||
        tex->param != p->words[3] || tex->lodParam != p->words[4] ||
        static_cast<u32>(tex->fmt) != p->words[6]) {
        __real_C3Di_SetTex(unit, tex);
        return;
    }
    if (!checked) {
        u32 before = gpuCmdBufOffset;
        __real_C3Di_SetTex(unit, tex);
        checked = true;
        disabled = gpuCmdBufOffset != before + 8 ||
                   memcmp(gpuCmdBuf + before, p->words, sizeof p->words) != 0;
        fprintf(stderr, "engine: texture bind packet %s\n",
                disabled ? "differs, using citro3d" : "matched, bulk binding enabled");
        return;
    }
    GPUCMD_AddRawCommands(p->words, 8);
}
}
