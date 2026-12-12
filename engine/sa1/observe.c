/* Route diagnostics copy the game's typed values inside its adapter. */
#include "native.h"
#ifdef SA_3DS
#include <stddef.h>
#include <string.h>
#include "system/task.h"
extern struct task_work *player_work[];
extern int game_mode;
extern int16_t stage_current, act_current;
extern NJS_MATRIX _nj_view_matrix_;
int get_character(void);
_Static_assert(sizeof(void *) == 4, "3DS game pointers are 32-bit");
_Static_assert(offsetof(struct task_work, pos) == 32, "task position layout changed");
void sa1_route_observe(struct native_route_observation *out)
{
    const struct task_work *work = player_work[0];

    memset(out, 0, sizeof *out);
    out->game_mode = game_mode;
    out->stage = stage_current;
    out->act = act_current;
    out->character = get_character();
    memcpy(out->view, _nj_view_matrix_, sizeof out->view);
    if (work) {
        out->alive = 1;
        out->mode = work->mode;
        out->flags = (uint16_t)work->flags;
        memcpy(out->position, &work->pos, sizeof out->position);
    }
}
#endif
