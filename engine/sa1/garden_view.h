/* what a Chao garden's menu shows of its Chao (garden.c): a copy the game's
 * thread makes each frame, for a host to draw from on a thread of its own */
#ifndef SA1_GARDEN_VIEW_H
#define SA1_GARDEN_VIEW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the most a garden's list holds that the view keeps */
#define SA1_GARDEN_VIEW_CHAO 24

struct sa1_garden_chao {
    char name[9]; /* its name's letters a space and up, others '?', and a NUL */
    uint8_t type; /* chao.h's enum chao_type */
    /* swim, fly, run and power, each 0 to 9999 */
    uint16_t skills[4];
    uint16_t hp, hp_max;
    int32_t age;
    /* kind, agres and curio, each -100 to 100 */
    int8_t kind, agres, curio;
    /* hunger, sleep and tedious, then pleasure, anger, sorrow and fear */
    uint8_t needs[3];
    uint8_t feelings[4];
};

struct sa1_garden_view {
    int8_t garden; /* chao.h's enum garden, or -1 outside the gardens */
    uint8_t count;
    struct sa1_garden_chao chao[SA1_GARDEN_VIEW_CHAO];
};

/* the garden the game stands in, and its Chao, into view; its garden -1
 * where it stands in none. the game's thread calls it */
void sa1_garden_snapshot(struct sa1_garden_view *view);

#ifdef __cplusplus
}
#endif

#endif
