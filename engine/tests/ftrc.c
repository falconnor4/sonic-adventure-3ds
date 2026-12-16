/* The integer-only FTRC fast path against the retained reference. Cover
 * every exponent and sign at mantissa edges, then seeded binary32 words in
 * every host rounding mode. "every" checks the full binary32 domain once. */
#include "play_math.h"

#include <fenv.h>
#include <stdio.h>
#include <string.h>

int32_t ref_ftrc(float a);

static int check(uint32_t bits)
{
    float value;
    int32_t fast, reference;

    memcpy(&value, &bits, sizeof value);
    fast = sa_ftrc(value);
    reference = ref_ftrc(value);
    if (fast != reference) {
        fprintf(stderr, "FTRC %08x: fast %d, reference %d\n",
                bits, fast, reference);
        return 0;
    }
    return 1;
}

int main(int argc, char **argv)
{
    static const int modes[] = {
        FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD
    };
    static const uint32_t mantissas[] = {
        0, 1, 2, 0x1fffff, 0x200000, 0x3fffff, 0x400000,
        0x400001, 0x7ffffd, 0x7ffffe, 0x7fffff
    };
    uint64_t checked = 0;
    int saved = fegetround();

    if (argc == 2 && strcmp(argv[1], "every") == 0) {
        for (uint64_t bits = 0; bits <= UINT32_MAX; bits++) {
            if (!check((uint32_t)bits)) {
                return 1;
            }
            checked++;
        }
    } else {
        for (unsigned int mode = 0; mode < sizeof modes / sizeof modes[0]; mode++) {
            uint32_t seed = 0x12345678;

            if (fesetround(modes[mode]) != 0) {
                return 2;
            }
            for (uint32_t exponent = 0; exponent < 256; exponent++) {
                for (unsigned int m = 0; m < sizeof mantissas / sizeof mantissas[0]; m++) {
                    for (uint32_t sign = 0; sign < 2; sign++) {
                        if (!check(sign << 31 | exponent << 23 | mantissas[m])) {
                            return 1;
                        }
                        checked++;
                    }
                }
            }
            for (unsigned int i = 0; i < 1000000; i++) {
                seed ^= seed << 13;
                seed ^= seed >> 17;
                seed ^= seed << 5;
                if (!check(seed)) {
                    return 1;
                }
                checked++;
            }
        }
    }
    fesetround(saved);
    printf("FTRC: %llu binary32 inputs match the reference\n",
           (unsigned long long)checked);
    return 0;
}
