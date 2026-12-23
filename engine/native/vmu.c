/* a VMU running a mini-game from its flash (vmu.h). the CPU is Sanyo's
 * LC86K as Marcus Comstedt's pages describe it (mc.pp.se/dc/vms: cpu.html,
 * sfr.html, fw.html, flashmem.html). where they leave a behaviour open,
 * the flags of ADD and SUB, BE's carry when not less, DIV by 0, the base
 * timer's bits, the interrupts' order and the state the firmware leaves a
 * game in, this follows libevmu (github.com/gyrovorbis/libevmu, MIT), read
 * for its behaviour, not its code.
 *
 * no BIOS image: a game calls the firmware by NOT1 EXT,0 and a JMPF to its
 * entry. that JMPF, with EXT's bit 0 clear, does the call here and resumes
 * the game at the entry's exit, EXT's bit 0 set again: 0x100 and 0x108 write
 * 128 bytes of flash, 0x110 verifies them, 0x120 reads them, 0x130 keeps the
 * clock's half seconds, and 0x1F0 leaves the game. their data lie in the
 * game's RAM bank, 0x7D to 0x7F the flash address and 0x80 to 0xFF the
 * bytes. */
#include <string.h>

#include "vmu.h"

/* the SFRs, as offsets from 0x100 */
enum {
    ACC = 0x00, PSW = 0x01, B = 0x02, C = 0x03, TRL = 0x04, TRH = 0x05, SP = 0x06,
    PCON = 0x07, IE = 0x08, IP = 0x09, EXT = 0x0d, OCR = 0x0e,
    T0CON = 0x10, T0PRR = 0x11, T0L = 0x12, T0LR = 0x13, T0H = 0x14, T0HR = 0x15,
    T1CNT = 0x18, T1LC = 0x1a, T1L = 0x1b, T1HC = 0x1c, T1H = 0x1d,
    MCR = 0x20, STAD = 0x22, XBNK = 0x25, VCCR = 0x27,
    P1 = 0x44, P1DDR = 0x45, P1FCR = 0x46, P3 = 0x4c, P3DDR = 0x4d, P3INT = 0x4e,
    P7 = 0x5c, ISL = 0x5f, VSEL = 0x63, VRMAD1 = 0x64, VRMAD2 = 0x65, VTRBF = 0x66,
    BTCR = 0x7f
};

enum { PSW_CY = 0x80, PSW_AC = 0x40, PSW_OV = 0x04, PSW_RAMBK = 0x02 };

/* the oscillators, in Hz: the quartz, the RC (libevmu's reference) and the
 * ceramic one a docked VMU has */
#define QUARTZ_HZ 32768.0
#define RC_HZ 879236.0
#define CF_HZ 5000000.0

static uint8_t parity(uint8_t x)
{
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return x & 1;
}

static uint32_t wram_at(const struct vmu *v)
{
    return (uint32_t)(v->sfr[VRMAD2] & 1) << 8 | v->sfr[VRMAD1];
}

static void wram_step(struct vmu *v)
{
    if (v->sfr[VSEL] & 0x10) {
        uint32_t at = (wram_at(v) + 1) & 0x1ff;

        v->sfr[VRMAD1] = (uint8_t)at;
        v->sfr[VRMAD2] = (uint8_t)((v->sfr[VRMAD2] & ~1) | (at >> 8));
    }
}

static uint8_t sfr_read(struct vmu *v, uint32_t at)
{
    uint8_t x;

    switch (at) {
    case PSW:
        return (uint8_t)((v->sfr[PSW] & ~1) | parity(v->sfr[ACC]));
    case T0L:
        return v->t0l;
    case T0LR:
        return v->t0lr;
    case T0H:
        return v->t0h;
    case T0HR:
        return v->t0hr;
    case T1L:
        return v->t1l;
    case T1H:
        return v->t1h;
    case P3:
        /* held reads 0 */
        return (uint8_t)~v->buttons;
    case P7:
        /* the battery holds, and no pad powers it, so the game stays */
        return 0xf2;
    case VTRBF:
        x = v->wram[wram_at(v)];
        wram_step(v);
        return x;
    default:
        return v->sfr[at];
    }
}

static void sfr_write(struct vmu *v, uint32_t at, uint8_t x)
{
    switch (at) {
    case T0CON:
        if (!(x & 0x40)) {
            v->t0l = v->t0lr;
        }
        if (!(x & 0x80)) {
            v->t0h = v->t0hr;
        }
        break;
    case T0PRR:
        v->t0_prescale = 256u - x;
        v->t0_phase = 0;
        break;
    case T0L:
        v->t0l = x;
        return;
    case T0LR:
        v->t0lr = x;
        return;
    case T0H:
        v->t0h = x;
        return;
    case T0HR:
        v->t0hr = x;
        return;
    case T1CNT:
        if (!(x & 0x40)) {
            v->t1l = v->t1lr;
        }
        if (!(x & 0x80)) {
            v->t1h = v->t1hr;
        }
        break;
    case T1L:
        v->t1lr = x;
        return;
    case T1H:
        v->t1hr = x;
        return;
    case IE:
    case IP:
    case PCON:
        v->shadow = 1;
        break;
    case VTRBF:
        v->wram[wram_at(v)] = x;
        wram_step(v);
        return;
    case BTCR:
        if (!(x & 0x40)) {
            v->base_count = 0;
        }
        break;
    default:
        break;
    }
    v->sfr[at] = x;
}

static uint8_t *xram_bank(struct vmu *v)
{
    uint8_t bank = v->sfr[XBNK];

    return v->xram[bank > 2 ? 2 : bank];
}

static uint8_t mem_read(struct vmu *v, uint32_t at)
{
    at &= 0x1ff;
    if (at < 0x100) {
        return v->ram[(v->sfr[PSW] & PSW_RAMBK) ? 1 : 0][at];
    }
    if (at < 0x180) {
        return sfr_read(v, at - 0x100);
    }
    return xram_bank(v)[at - 0x180];
}

static void mem_write(struct vmu *v, uint32_t at, uint8_t x)
{
    at &= 0x1ff;
    if (at < 0x100) {
        v->ram[(v->sfr[PSW] & PSW_RAMBK) ? 1 : 0][at] = x;
    } else if (at < 0x180) {
        sfr_write(v, at - 0x100, x);
    } else {
        xram_bank(v)[at - 0x180] = x;
    }
}

/* @Ri's address: the pointer cell IRBK picks, R2 and R3 into the SFRs */
static uint32_t indirect(struct vmu *v, int i)
{
    uint32_t cell = ((v->sfr[PSW] >> 3) & 3) * 4 + (uint32_t)i;

    return mem_read(v, cell) | (i >= 2 ? 0x100u : 0);
}

static uint8_t rom(const struct vmu *v, uint32_t at)
{
    return v->flash[at & 0xffff];
}

static void push(struct vmu *v, uint8_t x)
{
    v->sfr[SP]++;
    v->ram[0][v->sfr[SP]] = x;
}

static uint8_t pop(struct vmu *v)
{
    uint8_t x = v->ram[0][v->sfr[SP]];

    v->sfr[SP]--;
    return x;
}

static void push_pc(struct vmu *v, uint16_t pc)
{
    push(v, (uint8_t)pc);
    push(v, (uint8_t)(pc >> 8));
}

static uint16_t pop_pc(struct vmu *v)
{
    uint16_t high = pop(v);

    return (uint16_t)(high << 8 | pop(v));
}

static void set_flag(struct vmu *v, uint8_t flag, int on)
{
    v->sfr[PSW] = (uint8_t)(on ? v->sfr[PSW] | flag : v->sfr[PSW] & ~flag);
}

/* ADD, ADDC, SUB and SUBC on ACC */
static void arith(struct vmu *v, uint8_t b, int subtract, int with_carry)
{
    int a = v->sfr[ACC];
    int c = with_carry && (v->sfr[PSW] & PSW_CY) ? 1 : 0;
    int r, half, sr;

    if (subtract) {
        r = a - b - c;
        half = (a & 15) - (b & 15) - c;
        sr = (int8_t)a - (int8_t)b - c;
        set_flag(v, PSW_CY, r < 0);
        set_flag(v, PSW_AC, half < 0);
    } else {
        r = a + b + c;
        half = (a & 15) + (b & 15) + c;
        sr = (int8_t)a + (int8_t)b + c;
        set_flag(v, PSW_CY, r > 255);
        set_flag(v, PSW_AC, half > 15);
    }
    set_flag(v, PSW_OV, sr < -128 || sr > 127);
    v->sfr[ACC] = (uint8_t)r;
}

/* BE and BNE's compare: CY set where the first is less, else cleared */
static int compare(struct vmu *v, uint8_t a, uint8_t b)
{
    set_flag(v, PSW_CY, a < b);
    return a == b;
}

static void branch(struct vmu *v, int taken, uint8_t r8)
{
    if (taken) {
        v->pc = (uint16_t)(v->pc + (int8_t)r8);
    }
}

/* the firmware's call at entry, with EXT's bit 0 clear: it returns the exit
 * the game resumes at, or 0 where the game leaves */
static uint16_t firmware(struct vmu *v, uint16_t entry)
{
    uint8_t *app = v->ram[1];
    uint32_t at = ((uint32_t)app[0x7d] << 16 | (uint32_t)app[0x7e] << 8 | app[0x7f]) & 0x1ffff;
    int i;

    switch (entry) {
    case 0x100:
    case 0x108:
        /* 128 bytes at a multiple of 128, within the game's own file */
        at &= ~0x7fu;
        if (at + 128 > v->game_bytes) {
            v->sfr[ACC] = 0xff;
        } else {
            memcpy(v->flash + at, app + 0x80, 128);
            v->written = 1;
            v->sfr[ACC] = 0;
        }
        return (uint16_t)(entry + 5);
    case 0x110:
        v->sfr[ACC] = 0;
        for (i = 0; i < 128; i++) {
            uint8_t diff = (uint8_t)(v->flash[(at + i) & 0x1ffff] ^ app[0x80 + i]);

            if (diff) {
                v->sfr[ACC] = diff;
                break;
            }
        }
        return 0x115;
    case 0x120:
        for (i = 0; i < 128; i++) {
            app[0x80 + i] = v->flash[(at + i) & 0x1ffff];
        }
        return 0x125;
    case 0x130: {
        /* the half second, and each second the clock's seconds, minutes and
         * hours in the system's bank */
        uint8_t *sys = v->ram[0];

        sys[0x1e] ^= 1;
        if (sys[0x1e] == 0 && ++sys[0x1d] >= 60) {
            sys[0x1d] = 0;
            if (++sys[0x1c] >= 60) {
                sys[0x1c] = 0;
                if (++sys[0x1b] >= 24) {
                    sys[0x1b] = 0;
                }
            }
        }
        return 0x139;
    }
    default:
        /* 0x1f0, leave the game, and any entry not known */
        v->quit = 1;
        return 0;
    }
}

/* the interrupts the machine raises now, in their order within a level:
 * T0L, the base timer, T0H, T1, then P3 */
static const struct {
    uint16_t vector;
    uint8_t ip_bit;
} sources[5] = {{0x13, 0x01}, {0x1b, 0x02}, {0x23, 0x04}, {0x2b, 0x08}, {0x4b, 0x80}};

static int pending(const struct vmu *v, int source)
{
    uint8_t t0 = v->sfr[T0CON], t1 = v->sfr[T1CNT], bt = v->sfr[BTCR];

    switch (source) {
    case 0:
        return (t0 & 0x03) == 0x03;
    case 1:
        return (bt & 0x03) == 0x03 || (bt & 0x0c) == 0x0c;
    case 2:
        return (t0 & 0x0c) == 0x0c;
    case 3:
        return (t1 & 0x03) == 0x03 || (t1 & 0x0c) == 0x0c;
    default:
        return (v->sfr[P3INT] & 0x03) == 0x03;
    }
}

/* take the interrupt the machine raises, where IE lets it and no handler of
 * its level or above runs: it returns the cycles it took, else 0 */
static int interrupt(struct vmu *v)
{
    int level, source;

    if (v->shadow) {
        v->shadow = 0;
        return 0;
    }
    if (!(v->sfr[IE] & 0x80)) {
        return 0;
    }
    for (level = 1; level >= 0; level--) {
        if (v->active_count > 0 && level <= v->active[v->active_count - 1]) {
            break;
        }
        for (source = 0; source < 5; source++) {
            int its = (v->sfr[IP] & sources[source].ip_bit) ? 1 : 0;

            if (its == level && pending(v, source)) {
                push_pc(v, v->pc);
                v->pc = sources[source].vector;
                v->active[v->active_count++] = (uint8_t)level;
                v->sfr[PCON] &= ~1;
                return 2;
            }
        }
    }
    return 0;
}

static double oscillator(const struct vmu *v)
{
    uint8_t ocr = v->sfr[OCR];

    if ((ocr & 0x30) == 0x20) {
        return QUARTZ_HZ;
    }
    return (ocr & 0x30) == 0 ? RC_HZ : CF_HZ;
}

/* an 8-bit counter's ticks: it counts up from x, and past 255 starts again
 * at reload, raising its flag */
static uint8_t count8(uint8_t x, uint8_t reload, uint32_t ticks, uint8_t *flags, uint8_t flag)
{
    uint32_t at = x + ticks;
    uint32_t span = 256u - reload;

    if (at > 255) {
        at = reload + (at - 256) % span;
        *flags |= flag;
    }
    return (uint8_t)at;
}

/* the timers, for cycles machine cycles of seconds of time */
static void timers(struct vmu *v, uint32_t cycles, double seconds)
{
    uint8_t t0 = v->sfr[T0CON], t1 = v->sfr[T1CNT];

    /* T1 counts machine cycles */
    if (t1 & 0x20) {
        if (t1 & 0x40) {
            uint32_t at = ((uint32_t)v->t1h << 8 | v->t1l) + cycles;
            uint32_t reload = (uint32_t)v->t1hr << 8 | v->t1lr;

            if (at > 0xffff) {
                at = reload + (at - 0x10000) % (0x10000 - reload);
                v->sfr[T1CNT] |= 0x0a;
            }
            v->t1l = (uint8_t)at;
            v->t1h = (uint8_t)(at >> 8);
        }
    } else {
        if (t1 & 0x40) {
            v->t1l = count8(v->t1l, v->t1lr, cycles, &v->sfr[T1CNT], 0x02);
        }
        if (t1 & 0x80) {
            v->t1h = count8(v->t1h, v->t1hr, cycles, &v->sfr[T1CNT], 0x08);
        }
    }
    /* T0 counts its prescaler's ticks */
    if (t0 & 0xc0) {
        uint32_t ticks;

        v->t0_phase += cycles;
        ticks = v->t0_phase / v->t0_prescale;
        v->t0_phase %= v->t0_prescale;
        if (ticks > 0) {
            if (t0 & 0x20) {
                if (t0 & 0x40) {
                    uint32_t at = ((uint32_t)v->t0h << 8 | v->t0l) + ticks;
                    uint32_t reload = (uint32_t)v->t0hr << 8 | v->t0lr;

                    if (at > 0xffff) {
                        at = reload + (at - 0x10000) % (0x10000 - reload);
                        v->sfr[T0CON] |= 0x0a;
                    }
                    v->t0l = (uint8_t)at;
                    v->t0h = (uint8_t)(at >> 8);
                }
            } else {
                if (t0 & 0x40) {
                    v->t0l = count8(v->t0l, v->t0lr, ticks, &v->sfr[T0CON], 0x02);
                }
                if (t0 & 0x80) {
                    v->t0h = count8(v->t0h, v->t0hr, ticks, &v->sfr[T0CON], 0x08);
                }
            }
        }
    }
    /* the base timer counts the quartz's 32768 a second, and raises its
     * INT0 and INT1 flags as it passes each multiple of their periods */
    if (v->sfr[BTCR] & 0x40) {
        static const uint32_t int1[2][4] = {{0x20, 0x80, 0x200, 0x800}, {0x20, 0x80, 0x2, 0x8}};
        uint8_t bt = v->sfr[BTCR];
        uint32_t every0 = (bt & 0x80) ? 0x40 : 0x4000;
        uint32_t every1 = int1[(bt >> 7) & 1][(bt >> 4) & 3];
        uint32_t ticks, before, after;

        v->base_frac += (uint64_t)(seconds * QUARTZ_HZ * 65536.0);
        ticks = (uint32_t)(v->base_frac >> 16);
        v->base_frac &= 0xffff;
        before = v->base_count;
        after = before + ticks;
        if (after / every0 != before / every0) {
            v->sfr[BTCR] |= 0x02;
        }
        if (after / every1 != before / every1) {
            v->sfr[BTCR] |= 0x08;
        }
        v->base_count = after & 0x3fff;
    }
}

/* one instruction: it returns its machine cycles */
static int step(struct vmu *v)
{
    uint16_t at = v->pc;
    uint8_t op = rom(v, at), b1 = rom(v, at + 1u), b2 = rom(v, at + 2u);
    uint32_t d9 = (uint32_t)(op & 1) << 8 | b1;
    uint32_t bit_d9 = (uint32_t)((op >> 4) & 1) << 8 | b1;
    uint8_t bit = (uint8_t)(1u << (op & 7));
    int i = op & 3;
    uint8_t x;
    uint32_t r;

    switch (op) {
    case 0x00:
        v->pc = (uint16_t)(at + 1);
        return 1;
    case 0x01: /* BR r8 */
        v->pc = (uint16_t)(at + 2);
        branch(v, 1, b1);
        return 2;
    case 0x02: case 0x03: /* LD d9 */
        v->pc = (uint16_t)(at + 2);
        v->sfr[ACC] = mem_read(v, d9);
        return 1;
    case 0x04: case 0x05: case 0x06: case 0x07: /* LD @Ri */
        v->pc = (uint16_t)(at + 1);
        v->sfr[ACC] = mem_read(v, indirect(v, i));
        return 1;
    case 0x10: /* CALLR r16 */
    case 0x11: /* BRF r16 */
        v->pc = (uint16_t)(at + 3);
        if (op == 0x10) {
            push_pc(v, v->pc);
        }
        v->pc = (uint16_t)(v->pc - 1 + (b1 | b2 << 8));
        return 4;
    case 0x12: case 0x13: /* ST d9 */
        v->pc = (uint16_t)(at + 2);
        mem_write(v, d9, v->sfr[ACC]);
        return 1;
    case 0x14: case 0x15: case 0x16: case 0x17: /* ST @Ri */
        v->pc = (uint16_t)(at + 1);
        mem_write(v, indirect(v, i), v->sfr[ACC]);
        return 1;
    case 0x20: /* CALLF a16 */
        v->pc = (uint16_t)(at + 3);
        push_pc(v, v->pc);
        v->pc = (uint16_t)(b1 << 8 | b2);
        return 2;
    case 0x21: /* JMPF a16, or the firmware's call where EXT's bit 0 is clear */
        v->pc = (uint16_t)(b1 << 8 | b2);
        if (!(v->sfr[EXT] & 1)) {
            uint16_t exit = firmware(v, v->pc);

            v->sfr[EXT] |= 1;
            v->pc = exit;
        }
        return 2;
    case 0x22: case 0x23: /* MOV #i8,d9 */
        v->pc = (uint16_t)(at + 3);
        mem_write(v, d9, b2);
        return 2;
    case 0x24: case 0x25: case 0x26: case 0x27: /* MOV #i8,@Rj */
        v->pc = (uint16_t)(at + 2);
        mem_write(v, indirect(v, i), b1);
        return 1;
    case 0x30: /* MUL */
        v->pc = (uint16_t)(at + 1);
        r = ((uint32_t)v->sfr[ACC] << 8 | v->sfr[C]) * v->sfr[B];
        v->sfr[C] = (uint8_t)r;
        v->sfr[ACC] = (uint8_t)(r >> 8);
        v->sfr[B] = (uint8_t)(r >> 16);
        set_flag(v, PSW_CY, 0);
        set_flag(v, PSW_OV, r > 0xffff);
        return 7;
    case 0x40: /* DIV */
        v->pc = (uint16_t)(at + 1);
        set_flag(v, PSW_CY, 0);
        if (v->sfr[B] == 0) {
            v->sfr[B] = v->sfr[C];
            v->sfr[ACC] = v->sfr[C] = 0xff;
            set_flag(v, PSW_OV, 1);
        } else {
            uint32_t n = (uint32_t)v->sfr[ACC] << 8 | v->sfr[C];
            uint32_t q = n / v->sfr[B];

            v->sfr[B] = (uint8_t)(n % v->sfr[B]);
            v->sfr[ACC] = (uint8_t)(q >> 8);
            v->sfr[C] = (uint8_t)q;
            set_flag(v, PSW_OV, 0);
        }
        return 7;
    case 0x31: /* BE #i8,r8 */
    case 0x41: /* BNE #i8,r8 */
        v->pc = (uint16_t)(at + 3);
        branch(v, compare(v, v->sfr[ACC], b1) == (op == 0x31), b2);
        return 2;
    case 0x32: case 0x33: case 0x42: case 0x43: /* BE, BNE d9,r8 */
        v->pc = (uint16_t)(at + 3);
        branch(v, compare(v, v->sfr[ACC], mem_read(v, d9)) == (op < 0x40), b2);
        return 2;
    case 0x34: case 0x35: case 0x36: case 0x37: /* BE @Rj,#i8,r8 */
    case 0x44: case 0x45: case 0x46: case 0x47: /* BNE @Rj,#i8,r8 */
        v->pc = (uint16_t)(at + 3);
        branch(v, compare(v, mem_read(v, indirect(v, i)), b1) == (op < 0x40), b2);
        return 2;
    case 0x52: case 0x53: /* DBNZ d9,r8 */
        v->pc = (uint16_t)(at + 3);
        x = (uint8_t)(mem_read(v, d9) - 1);
        mem_write(v, d9, x);
        branch(v, x != 0, b2);
        return 2;
    case 0x54: case 0x55: case 0x56: case 0x57: /* DBNZ @Ri,r8 */
        v->pc = (uint16_t)(at + 2);
        r = indirect(v, i);
        x = (uint8_t)(mem_read(v, r) - 1);
        mem_write(v, r, x);
        branch(v, x != 0, b1);
        return 2;
    case 0x60: case 0x61: /* PUSH d9 */
        v->pc = (uint16_t)(at + 2);
        push(v, mem_read(v, d9));
        return 2;
    case 0x62: case 0x63: /* INC d9 */
        v->pc = (uint16_t)(at + 2);
        mem_write(v, d9, (uint8_t)(mem_read(v, d9) + 1));
        return 1;
    case 0x64: case 0x65: case 0x66: case 0x67: /* INC @Ri */
        v->pc = (uint16_t)(at + 1);
        r = indirect(v, i);
        mem_write(v, r, (uint8_t)(mem_read(v, r) + 1));
        return 1;
    case 0x70: case 0x71: /* POP d9 */
        v->pc = (uint16_t)(at + 2);
        mem_write(v, d9, pop(v));
        return 2;
    case 0x72: case 0x73: /* DEC d9 */
        v->pc = (uint16_t)(at + 2);
        mem_write(v, d9, (uint8_t)(mem_read(v, d9) - 1));
        return 1;
    case 0x74: case 0x75: case 0x76: case 0x77: /* DEC @Ri */
        v->pc = (uint16_t)(at + 1);
        r = indirect(v, i);
        mem_write(v, r, (uint8_t)(mem_read(v, r) - 1));
        return 1;
    case 0x80: /* BZ r8 */
    case 0x90: /* BNZ r8 */
        v->pc = (uint16_t)(at + 2);
        branch(v, (v->sfr[ACC] == 0) == (op == 0x80), b1);
        return 2;
    case 0xa0: /* RET */
        v->pc = pop_pc(v);
        return 2;
    case 0xb0: /* RETI */
        v->pc = pop_pc(v);
        if (v->active_count > 0) {
            v->active_count--;
        }
        v->shadow = 1;
        return 2;
    case 0xc0: /* ROR */
        v->pc = (uint16_t)(at + 1);
        x = v->sfr[ACC];
        v->sfr[ACC] = (uint8_t)(x >> 1 | x << 7);
        return 1;
    case 0xd0: /* RORC */
        v->pc = (uint16_t)(at + 1);
        x = v->sfr[ACC];
        v->sfr[ACC] = (uint8_t)(x >> 1 | ((v->sfr[PSW] & PSW_CY) ? 0x80 : 0));
        set_flag(v, PSW_CY, x & 1);
        return 1;
    case 0xe0: /* ROL */
        v->pc = (uint16_t)(at + 1);
        x = v->sfr[ACC];
        v->sfr[ACC] = (uint8_t)(x << 1 | x >> 7);
        return 1;
    case 0xf0: /* ROLC */
        v->pc = (uint16_t)(at + 1);
        x = v->sfr[ACC];
        v->sfr[ACC] = (uint8_t)(x << 1 | ((v->sfr[PSW] & PSW_CY) ? 1 : 0));
        set_flag(v, PSW_CY, x & 0x80);
        return 1;
    case 0xc1: /* LDC */
        v->pc = (uint16_t)(at + 1);
        v->sfr[ACC] = rom(v, ((uint32_t)v->sfr[TRH] << 8 | v->sfr[TRL]) + v->sfr[ACC]);
        return 2;
    case 0xc2: case 0xc3: /* XCH d9 */
        v->pc = (uint16_t)(at + 2);
        x = mem_read(v, d9);
        mem_write(v, d9, v->sfr[ACC]);
        v->sfr[ACC] = x;
        return 1;
    case 0xc4: case 0xc5: case 0xc6: case 0xc7: /* XCH @Ri */
        v->pc = (uint16_t)(at + 1);
        r = indirect(v, i);
        x = mem_read(v, r);
        mem_write(v, r, v->sfr[ACC]);
        v->sfr[ACC] = x;
        return 1;
    default:
        break;
    }
    /* CALL and JMP a12: a11 in bit 4, a10 to a8 in bits 2 to 0 */
    if ((op & 0xe8) == 0x08 || (op & 0xe8) == 0x28) {
        uint16_t target = (uint16_t)(((op & 0x10) << 7) | ((op & 7) << 8) | b1);

        v->pc = (uint16_t)(at + 2);
        if ((op & 0xe8) == 0x08) {
            push_pc(v, v->pc);
        }
        v->pc = (uint16_t)((v->pc & 0xf000) | target);
        return 2;
    }
    /* the bit operations: d8 in bit 4, the bit in bits 2 to 0 */
    if (op & 0x08) {
        switch (op & 0xe0) {
        case 0x40: /* BPC */
        case 0x60: /* BP */
        case 0x80: /* BN */
            v->pc = (uint16_t)(at + 3);
            x = mem_read(v, bit_d9);
            if ((op & 0xe0) == 0x40) {
                if (x & bit) {
                    mem_write(v, bit_d9, (uint8_t)(x & ~bit));
                }
                branch(v, (x & bit) != 0, b2);
            } else {
                branch(v, ((x & bit) != 0) == ((op & 0xe0) == 0x60), b2);
            }
            return 2;
        case 0xa0: /* NOT1 */
        case 0xc0: /* CLR1 */
        case 0xe0: /* SET1 */
            v->pc = (uint16_t)(at + 2);
            x = mem_read(v, bit_d9);
            x = (op & 0xe0) == 0xa0 ? (uint8_t)(x ^ bit)
              : (op & 0xe0) == 0xc0 ? (uint8_t)(x & ~bit) : (uint8_t)(x | bit);
            mem_write(v, bit_d9, x);
            return 1;
        default:
            break;
        }
    }
    /* the ALU's: #i8 at low nibble 1, d9 at 2 and 3, @Ri at 4 to 7 */
    if ((op & 0x0f) >= 1 && (op & 0x0f) <= 7 && op >= 0x80) {
        uint8_t operand;

        if ((op & 0x0f) == 1) {
            v->pc = (uint16_t)(at + 2);
            operand = b1;
        } else if ((op & 0x0f) <= 3) {
            v->pc = (uint16_t)(at + 2);
            operand = mem_read(v, d9);
        } else {
            v->pc = (uint16_t)(at + 1);
            operand = mem_read(v, indirect(v, i));
        }
        switch (op & 0xf0) {
        case 0x80:
            arith(v, operand, 0, 0);
            break;
        case 0x90:
            arith(v, operand, 0, 1);
            break;
        case 0xa0:
            arith(v, operand, 1, 0);
            break;
        case 0xb0:
            arith(v, operand, 1, 1);
            break;
        case 0xd0:
            v->sfr[ACC] |= operand;
            break;
        case 0xe0:
            v->sfr[ACC] &= operand;
            break;
        case 0xf0:
            v->sfr[ACC] ^= operand;
            break;
        default:
            break;
        }
        return 1;
    }
    /* an opcode no table gives: a byte that does nothing */
    v->pc = (uint16_t)(at + 1);
    return 1;
}

void vmu_reset(struct vmu *v, uint8_t *flash, uint32_t game_bytes)
{
    memset(v, 0, sizeof *v);
    v->flash = flash;
    v->game_bytes = game_bytes > VMU_FLASH ? VMU_FLASH : game_bytes;
    v->sfr[SP] = 0x7f;
    v->sfr[PSW] = PSW_RAMBK;
    v->sfr[IE] = 0xff;
    v->sfr[EXT] = 1;
    v->sfr[OCR] = 0xa3;
    v->sfr[BTCR] = 0x41;
    v->sfr[P1FCR] = 0xbf;
    v->sfr[P1DDR] = 0xff;
    v->sfr[P3INT] = 0xfd;
    v->sfr[ISL] = 0xc0;
    v->sfr[VSEL] = 0xfc;
    v->sfr[VCCR] = 0x80;
    v->sfr[MCR] = 0x08;
    v->t0_prescale = 256;
    /* the clock as set: noon, January 1st 2000 */
    v->ram[0][0x17] = 20;
    v->ram[0][0x18] = 0;
    v->ram[0][0x19] = 1;
    v->ram[0][0x1a] = 1;
    v->ram[0][0x1b] = 12;
    v->ram[0][0x31] = 0xff;
    v->pc = 0;
}

void vmu_buttons(struct vmu *v, uint8_t held)
{
    uint8_t pressed = (uint8_t)(held & ~v->buttons);

    v->buttons = held;
    if (pressed && (v->sfr[P3INT] & 0x04)) {
        v->sfr[P3INT] |= 0x02;
        v->sfr[PCON] &= ~2;
    }
}

void vmu_run(struct vmu *v, double seconds)
{
    v->time_left += seconds;
    while (v->time_left > 0.0 && !v->quit) {
        double per = (v->sfr[OCR] & 0x80 ? 6.0 : 12.0) / oscillator(v);
        int cycles;

        if (v->sfr[PCON] & 2) {
            /* HOLD: nothing runs till a button */
            v->time_left = 0.0;
            break;
        }
        cycles = interrupt(v);
        if (cycles == 0) {
            cycles = (v->sfr[PCON] & 1) ? 1 : step(v);
        }
        timers(v, (uint32_t)cycles, cycles * per);
        v->time_left -= cycles * per;
    }
}

void vmu_screen(const struct vmu *v, uint8_t out[VMU_SCREEN_BYTES])
{
    int y, b;

    if (!(v->sfr[VCCR] & 0x80)) {
        memset(out, 0, VMU_SCREEN_BYTES);
        return;
    }
    for (y = 0; y < 32; y++) {
        const uint8_t *bank = v->xram[y / 16];
        int row = y % 16;

        for (b = 0; b < 6; b++) {
            out[y * 6 + b] = bank[(row / 2) * 16 + (row & 1) * 6 + b];
        }
    }
}

int vmu_written(struct vmu *v)
{
    int was = v->written;

    v->written = 0;
    return was;
}
