/* a VMU, the Dreamcast pad's memory unit, as a machine of its own: its Sanyo
 * LC86K CPU running a mini-game from its flash, its 48 by 32 screen and its
 * buttons (vmu.c). no BIOS image: the firmware's calls a game makes are done
 * here, as the game's own file asks them */
#ifndef SA_VMU_H
#define SA_VMU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VMU_FLASH (128 * 1024)
#define VMU_SCREEN_BYTES (48 * 32 / 8)

/* the buttons, as vmu_buttons takes them: 1 for each held */
enum {
    VMU_UP = 1 << 0,
    VMU_DOWN = 1 << 1,
    VMU_LEFT = 1 << 2,
    VMU_RIGHT = 1 << 3,
    VMU_A = 1 << 4,
    VMU_B = 1 << 5,
    VMU_MODE = 1 << 6,
    VMU_SLEEP = 1 << 7
};

struct vmu {
    uint8_t *flash;     /* VMU_FLASH bytes, the caller's */
    uint8_t ram[2][256];
    uint8_t sfr[128];   /* 0x100 to 0x17F */
    uint8_t xram[3][128]; /* 0x180 to 0x1FF in each XBNK bank */
    uint8_t wram[512];
    uint16_t pc;
    uint8_t buttons;    /* held, 1 each */
    /* the timers' counters and reloads, which share their SFRs' addresses */
    uint8_t t0l, t0lr, t0h, t0hr, t1l, t1lr, t1h, t1hr;
    uint32_t t0_prescale, t0_phase;
    uint32_t base_count; /* the base timer's 14 bits */
    uint64_t base_frac;
    /* the interrupts in service: 0 none, else 1 + the level, low 0 high 1 */
    uint8_t active[2];
    uint8_t active_count;
    uint8_t shadow; /* no interrupt before the next instruction */
    uint8_t quit;   /* the game left by the firmware's 0x1F0 */
    uint8_t written; /* the game wrote its flash since vmu_written last read */
    double time_left; /* seconds owed to vmu_run */
    uint32_t game_bytes; /* the game file's length, which writes stay within */
};

/* the machine as the firmware leaves it to start the game at flash 0 */
void vmu_reset(struct vmu *v, uint8_t *flash, uint32_t game_bytes);
/* run the machine for seconds of its time */
void vmu_run(struct vmu *v, double seconds);
void vmu_buttons(struct vmu *v, uint8_t held);
/* the screen: 32 rows from the top of 6 bytes, a row's left pixel in its
 * first byte's high bit, 1 dark; all 0 while the screen is off */
void vmu_screen(const struct vmu *v, uint8_t out[VMU_SCREEN_BYTES]);
/* whether the game wrote its flash since the last call */
int vmu_written(struct vmu *v);

#ifdef __cplusplus
}
#endif

#endif
