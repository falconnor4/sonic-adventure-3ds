/* citro3d normally scans both uniform tables before every draw. Inside the
 * backend's batch loop, only placement/eye changes write uniforms. The first
 * ordinary draw flushes shader constants, and those changes use the normal
 * path. BoolUnifsDirty also catches shader loads and suspend/restore, whose
 * private constant tables must still be uploaded. Audited against:
 * github.com/devkitPro/citro3d/blob/v1.7.1/source/uniforms.c */
#include <stdio.h>
#include <3ds.h>
#include <citro3d.h>

extern "C" {
int sa3ds_uniforms_unchanged;
void __real_C3D_UpdateUniforms(GPU_SHADER_TYPE type);

void __wrap_C3D_UpdateUniforms(GPU_SHADER_TYPE type)
{
    static bool checked[2], disabled[2];
    if (sa3ds_uniforms_unchanged && static_cast<unsigned>(type) < 2 &&
        !C3D_BoolUnifsDirty[type] && !disabled[type]) {
        if (checked[type]) {
            return;
        }
        /* Check the first proposed omission against the installed library.
         * A nonempty update keeps this shader on the ordinary path. */
        u32 before = gpuCmdBufOffset;
        __real_C3D_UpdateUniforms(type);
        checked[type] = true;
        disabled[type] = gpuCmdBufOffset != before;
        fprintf(stderr, "engine: shader %u clean-uniform check %s\n",
                static_cast<unsigned>(type), disabled[type] ? "differs, using citro3d" : "matched");
        return;
    }
    __real_C3D_UpdateUniforms(type);
}
}
