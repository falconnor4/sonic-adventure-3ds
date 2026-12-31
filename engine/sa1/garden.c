/* a Chao garden's menu's view of its Chao (garden_view.h): the garden the
 * game stands in, from its stage, and each listed Chao that is no empty
 * record, as chao_get_list keeps them while the garden's task lives */
#include <ninja.h>
#include <shinobi.h>
#include <string.h>

#include "chao/chao.h"
#include "garden_view.h"
#include "stage/stage.h"

void sa1_garden_snapshot(struct sa1_garden_view *view)
{
    struct chao_node *node;
    int garden;

    view->count = 0;
    if (!stage_in_play()) {
        view->garden = -1;
        return;
    }
    if (IN_STAGE(STAGE_ALIFE_SS)) {
        garden = GARDEN_STATION_SQUARE;
    } else if (IN_STAGE(STAGE_ALIFE_EG)) {
        garden = GARDEN_EGG_CARRIER;
    } else if (IN_STAGE(STAGE_ALIFE_MR)) {
        garden = GARDEN_MYSTIC_RUINS;
    } else {
        view->garden = -1;
        return;
    }
    view->garden = (int8_t)garden;
    for (node = chao_get_list(garden); node != NULL && view->count < SA1_GARDEN_VIEW_CHAO;
         node = node->next) {
        const struct chao *chao = node->chao;
        struct sa1_garden_chao *out;
        int i;

        if (chao == NULL || chao->type == CHAO_NOTHING) {
            continue;
        }
        out = &view->chao[view->count++];
        for (i = 0; i < CHAO_NAME_SIZE && chao->name[i] != 0; i++) {
            out->name[i] = chao->name[i] >= 32 && chao->name[i] < 127 ? (char)chao->name[i] : '?';
        }
        out->name[i] = 0;
        out->type = chao->type;
        out->skills[0] = chao->skills.swim;
        out->skills[1] = chao->skills.fly;
        out->skills[2] = chao->skills.run;
        out->skills[3] = chao->skills.power;
        out->hp = chao->hp;
        out->hp_max = chao->hp_max;
        out->age = chao->age;
        out->kind = chao->kind;
        out->agres = chao->agres;
        out->curio = chao->curio;
        out->needs[0] = chao->hunger;
        out->needs[1] = chao->sleep;
        out->needs[2] = chao->tedious;
        out->feelings[0] = chao->pleasure;
        out->feelings[1] = chao->anger;
        out->feelings[2] = chao->sorrow;
        out->feelings[3] = chao->fear;
    }
}
