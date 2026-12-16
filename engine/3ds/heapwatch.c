/* the heap's large allocations, for fitting the game in less memory: built
 * with SA3DS_HEAPWATCH=1, the link wraps malloc and its kin, and this keeps
 * each allocation of HEAPWATCH_LEAST bytes or more with the address of the
 * code that asked for it. the ten-second report (main.c) logs those still
 * held, which addr2line on build/3ds/sa3ds.elf names */
#ifdef SA3DS_HEAPWATCH
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <malloc.h>

void native_log(const char *format, ...);
void sa3ds_heap_high(void);

#define HEAPWATCH_LEAST (128U << 10)
#define HEAPWATCH_MOST 256
#define HEAPWATCH_LOUD (256U << 10)

struct watched {
    void *at;
    size_t bytes;
    void *caller;
};
static struct watched watched[HEAPWATCH_MOST];

/* the bytes the heap holds, kept by each call, and the most it has held:
 * each new high by HEAPWATCH_STEP logs the call that made it, so a peak
 * made of many small blocks still names its makers */
#define HEAPWATCH_STEP (256U << 10)
static size_t held, held_logged;
/* operator new's caller, while new is in malloc, to name in malloc's place */
static void *new_caller;

static void tally(void *at, int sign, size_t bytes, void *caller)
{
    if (!at) {
        return;
    }
    size_t usable = malloc_usable_size(at);

    if (sign > 0) {
        held += usable;
        if (held >= held_logged + HEAPWATCH_STEP) {
            held_logged = held;
            /* the words on the stack that point into the code: the calls
             * that led here, for addr2line, as no frame pointers chain them */
            extern char __text_start[] __attribute__((weak)), __etext[] __attribute__((weak));
            uintptr_t lo = 0x100000, hi = __etext ? (uintptr_t)__etext : 0x1000000;
            uintptr_t *sp = (uintptr_t *)__builtin_frame_address(0), found[8];
            int n = 0;

            for (int i = 0; i < 512 && n < 8; i++) {
                if (sp[i] >= lo && sp[i] < hi && (sp[i] & 1) == 0 && (sp[i] & 3) == 0) {
                    found[n++] = sp[i];
                }
            }
            native_log("sa3ds: heapwatch high %lu after %lu bytes from %p, stack %x %x %x %x %x %x %x %x",
                       (unsigned long)held, (unsigned long)bytes, new_caller ? new_caller : caller,
                       n > 0 ? found[0] : 0, n > 1 ? found[1] : 0, n > 2 ? found[2] : 0,
                       n > 3 ? found[3] : 0, n > 4 ? found[4] : 0, n > 5 ? found[5] : 0,
                       n > 6 ? found[6] : 0, n > 7 ? found[7] : 0);
            sa3ds_heap_high();
        }
    } else {
        held -= usable;
    }
}

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void *__real_memalign(size_t, size_t);
void __real_free(void *);
void *__real__Znwj(size_t);
void *__real__Znaj(size_t);

static void forget(void *at)
{
    if (!at) {
        return;
    }
    for (int i = 0; i < HEAPWATCH_MOST; i++) {
        if (watched[i].at == at) {
            watched[i].at = NULL;
            return;
        }
    }
}

static void keep(void *at, size_t bytes, void *caller)
{
    if (!at || bytes < HEAPWATCH_LEAST) {
        return;
    }
    /* operator new's malloc comes first: new's own call then names the
     * caller in its place, so a block is kept once */
    for (int i = 0; i < HEAPWATCH_MOST; i++) {
        if (watched[i].at == at) {
            watched[i] = (struct watched){at, bytes, caller};
            return;
        }
    }
    for (int i = 0; i < HEAPWATCH_MOST; i++) {
        if (!watched[i].at) {
            watched[i] = (struct watched){at, bytes, caller};
            break;
        }
    }
    /* a large block logs as it comes, so a load that runs the heap out
     * shows what it was taking */
    if (bytes >= HEAPWATCH_LOUD) {
        struct mallinfo m = mallinfo();

        native_log("sa3ds: heapwatch took %lu bytes from %p, %lu in use",
                   (unsigned long)bytes, caller, (unsigned long)m.uordblks);
    }
}

/* an allocation the heap refused: its size, its maker and the code on the
 * stack. a C++ new refused this way aborts after, with no fault to catch */
static void refused(size_t bytes, void *caller)
{
    struct mallinfo m = mallinfo();
    uintptr_t *sp = (uintptr_t *)__builtin_frame_address(0), found[8] = {0};
    int n = 0;

    for (int i = 0; i < 512 && n < 8; i++) {
        if (sp[i] >= 0x100000 && sp[i] < 0x1000000 && (sp[i] & 3) == 0) {
            found[n++] = sp[i];
        }
    }
    native_log("sa3ds: heapwatch refused %lu bytes from %p; %lu in use, %lu free in the heap's "
               "reach of %lu, stack %x %x %x %x %x %x %x %x",
               (unsigned long)bytes, new_caller ? new_caller : caller,
               (unsigned long)m.uordblks, (unsigned long)m.fordblks, (unsigned long)m.arena,
               found[0], found[1], found[2], found[3], found[4], found[5], found[6], found[7]);
}

void *__wrap_malloc(size_t bytes)
{
    void *at = __real_malloc(bytes);

    if (!at && bytes) {
        refused(bytes, __builtin_return_address(0));
    }

    tally(at, 1, bytes, __builtin_return_address(0));

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

void *__wrap_calloc(size_t count, size_t size)
{
    void *at = __real_calloc(count, size);

    if (!at && count * size) {
        refused(count * size, __builtin_return_address(0));
    }

    tally(at, 1, count * size, __builtin_return_address(0));

    keep(at, count * size, __builtin_return_address(0));
    return at;
}

void *__wrap_realloc(void *old, size_t bytes)
{
    size_t was = old ? malloc_usable_size(old) : 0;
    void *at = __real_realloc(old, bytes);

    if (!at && bytes) {
        refused(bytes, __builtin_return_address(0));
    }

    if (at) {
        held -= was;
        tally(at, 1, bytes, __builtin_return_address(0));
    }

    if (at) {
        forget(old);
        keep(at, bytes, __builtin_return_address(0));
    }
    return at;
}

void *__wrap_memalign(size_t align, size_t bytes)
{
    void *at = __real_memalign(align, bytes);

    if (!at && bytes) {
        refused(bytes, __builtin_return_address(0));
    }

    tally(at, 1, bytes, __builtin_return_address(0));

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

/* C++'s operator new and new[], whose caller names the container */
void *__wrap__Znwj(size_t bytes)
{
    new_caller = __builtin_return_address(0);
    void *at = __real__Znwj(bytes);
    new_caller = NULL;

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

void *__wrap__Znaj(size_t bytes)
{
    new_caller = __builtin_return_address(0);
    void *at = __real__Znaj(bytes);
    new_caller = NULL;

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

void __wrap_free(void *at)
{
    tally(at, -1, 0, NULL);
    forget(at);
    __real_free(at);
}

void sa3ds_heapwatch_report(void)
{
    size_t total = 0;

    for (int i = 0; i < HEAPWATCH_MOST; i++) {
        if (watched[i].at) {
            native_log("sa3ds: heapwatch %8lu bytes from %p", (unsigned long)watched[i].bytes,
                       watched[i].caller);
            total += watched[i].bytes;
        }
    }
    native_log("sa3ds: heapwatch %lu bytes held in large allocations", (unsigned long)total);
}
#endif
