/* the heap's large allocations, for fitting the game in less memory: built
 * with SA3DS_HEAPWATCH=1, the link wraps malloc and its kin, and this keeps
 * each allocation of HEAPWATCH_LEAST bytes or more with the address of the
 * code that asked for it. the ten-second report (main.c) logs those still
 * held, which addr2line on build/3ds/sa3ds.elf names */
#ifdef SA3DS_HEAPWATCH
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

void native_log(const char *format, ...);

#define HEAPWATCH_LEAST (128U << 10)
#define HEAPWATCH_MOST 256

struct watched {
    void *at;
    size_t bytes;
    void *caller;
};
static struct watched watched[HEAPWATCH_MOST];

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
            return;
        }
    }
}

void *__wrap_malloc(size_t bytes)
{
    void *at = __real_malloc(bytes);

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

void *__wrap_calloc(size_t count, size_t size)
{
    void *at = __real_calloc(count, size);

    keep(at, count * size, __builtin_return_address(0));
    return at;
}

void *__wrap_realloc(void *old, size_t bytes)
{
    void *at = __real_realloc(old, bytes);

    if (at) {
        forget(old);
        keep(at, bytes, __builtin_return_address(0));
    }
    return at;
}

void *__wrap_memalign(size_t align, size_t bytes)
{
    void *at = __real_memalign(align, bytes);

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

/* C++'s operator new and new[], whose caller names the container */
void *__wrap__Znwj(size_t bytes)
{
    void *at = __real__Znwj(bytes);

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

void *__wrap__Znaj(size_t bytes)
{
    void *at = __real__Znaj(bytes);

    keep(at, bytes, __builtin_return_address(0));
    return at;
}

void __wrap_free(void *at)
{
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
