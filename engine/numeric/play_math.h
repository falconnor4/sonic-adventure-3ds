/* play math: the SH-4's operations that play reads (ENGINE.md#numbers). each
 * gives the same bits on every host whatever its FPU's mode, and none fails.
 * a program links one build of math.c: the default build, or the console's
 * with SA_NUMERIC_CONSOLE. the console's build gives the SH-4's bits under
 * the game's FPSCR, H'40001: single precision, rounding toward zero. the
 * default build parts from it in five rules: a denormal operand, a NaN's
 * form, FIPR with FTRV, FSCA and FSRRA. fast.c, linked in math.c's place,
 * gives either build's bits faster.
 *
 * a source outside the library includes this header and no other file of it.
 * the library knows nothing of the engine or of a game. it includes only its
 * own files and the C library's headers. engine/tests/boundary.py holds both
 * rules. engine/mk/play_math.mk names each build's objects for a link */
#ifndef PLAY_MATH_H
#define PLAY_MATH_H

#include <stdint.h>

float sa_fadd(float a, float b);
float sa_fsub(float a, float b); /* a - b */
float sa_fmul(float a, float b);
float sa_fdiv(float a, float b); /* a / b */
float sa_fsqrt(float a);
int32_t sa_fcmp_gt(float a, float b); /* 1 where a > b, else 0 */
int32_t sa_fcmp_eq(float a, float b);
int32_t sa_ftrc(float a);
float sa_float(int32_t i);
float sa_fmac(float f0, float fm, float fn); /* f0 * fm + fn */
/* FIPR FVb,FVa. keep each call's operand order: the console recodes a, so
 * its a . b can differ from b . a even where the default build's are equal */
float sa_fipr(const float a[4], const float b[4]);
/* m holds XMTRX's XF0 to XF15, and out[i] sums m[i + 4j] * v[j] */
void sa_ftrv(const float m[16], const float v[4], float out[4]);
/* out[0] takes the sine and out[1] the cosine of angle's low 16 bits, 65536
 * to a turn. the default build rounds each to nearest, where the console's
 * truncates: its sine of H'4000 is 1.0, and the console's 0.99999994. its
 * sine of H'8000 and cosine of H'4000 are -0, and the console's +0 */
void sa_fsca(uint32_t angle, float out[2]);
float sa_fsrra(float a);

/* SA_NUMERIC_NATIVE_INLINE, which the 3DS's asm2c C takes: FIPR and FTRV as
 * fast.c's SA_NUMERIC_NATIVE computes them, the same sums in the same order,
 * inline in place of a call and a copy through the stack */
#ifdef SA_NUMERIC_NATIVE_INLINE
static inline float sa_fipr_inline(const float a[4], const float b[4])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
}

static inline void sa_ftrv_inline(const float m[16], const float v[4], float out[4])
{
    float o[4];

    for (int i = 0; i < 4; i++) {
        o[i] = m[i] * v[0] + m[4 + i] * v[1] + m[8 + i] * v[2] + m[12 + i] * v[3];
    }
    out[0] = o[0];
    out[1] = o[1];
    out[2] = o[2];
    out[3] = o[3];
}
#define sa_fipr sa_fipr_inline
#define sa_ftrv sa_ftrv_inline
#endif

#endif
