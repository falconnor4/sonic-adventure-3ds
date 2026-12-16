#include "task_profile.h"

#include <stdint.h>
#include <stdio.h>

#include "load_stats.h"

#define TASK_PROFILE_ROWS 256
#define TASK_PROFILE_DEPTH 32

extern unsigned long native_vsyncs;
extern int sa3ds_task_profile;
unsigned long sa3ds_task_profile_from = 600, sa3ds_task_profile_until = 1200;
extern uint64_t sa3ds_ticks_capture[4];
extern void present_run(struct task *, sa3ds_task_callback);
extern void present_draw(struct task *, sa3ds_task_callback);

struct row {
    uintptr_t callback;
    uint64_t inclusive, exclusive, outside_capture, maximum;
    uint32_t calls;
    uint8_t drawing, used;
};

struct capture_snapshot {
    uint64_t model, sprite, triangle;
};

struct scope {
    uintptr_t callback;
    uint64_t child_ticks, child_capture;
    uint8_t drawing, valid;
};

static struct row rows[TASK_PROFILE_ROWS];
static struct scope scopes[TASK_PROFILE_DEPTH];
static unsigned depth;
static uint32_t row_overflow, depth_overflow, cross_vsync_discard;
static int report_pending, report_written;

static struct capture_snapshot capture_now(void)
{
    struct capture_snapshot snapshot = {sa3ds_ticks_capture[0],
                                         sa3ds_ticks_capture[2],
                                         sa3ds_ticks_capture[3]};
    return snapshot;
}

static void invoke(struct task *task, sa3ds_task_callback callback,
                   int drawing)
{
    if (drawing)
        present_draw(task, callback);
    else
        present_run(task, callback);
}

static struct row *find_row(uintptr_t callback, int drawing)
{
    uintptr_t key = callback ^ (drawing ? (uintptr_t)0x9e3779b9U : 0);
    unsigned start = (unsigned)((key * (uintptr_t)2654435761U) &
                                (TASK_PROFILE_ROWS - 1));
    unsigned probe;
    for (probe = 0; probe < TASK_PROFILE_ROWS; ++probe) {
        struct row *row = &rows[(start + probe) & (TASK_PROFILE_ROWS - 1)];
        if (!row->used) {
            row->used = 1;
            row->callback = callback;
            row->drawing = drawing != 0;
            return row;
        }
        if (row->callback == callback && row->drawing == (drawing != 0))
            return row;
    }
    ++row_overflow;
    return NULL;
}

void sa3ds_profile_task_run(struct task *task, sa3ds_task_callback callback,
                            int drawing)
{
    struct scope *scope;
    struct capture_snapshot capture_began, capture_ended;
    uint64_t began, elapsed, capture_delta = 0, child_elapsed;
    unsigned long vsync;

    /* Do not read the clock on the disabled path or outside the sample window. */
    if (!sa3ds_profile || !sa3ds_task_profile ||
        native_vsyncs < sa3ds_task_profile_from ||
        native_vsyncs >= sa3ds_task_profile_until ||
        depth >= TASK_PROFILE_DEPTH) {
        if (depth != 0) {
            unsigned i;
            for (i = 0; i < depth; ++i)
                scopes[i].valid = 0;
        }
        if (depth >= TASK_PROFILE_DEPTH)
            ++depth_overflow;
        invoke(task, callback, drawing);
        return;
    }

    vsync = native_vsyncs;
    began = sa3ds_profile_tick();
    capture_began = capture_now();
    scope = &scopes[depth++];
    scope->callback = (uintptr_t)callback;
    scope->drawing = drawing != 0;
    scope->child_ticks = 0;
    scope->child_capture = 0;
    scope->valid = 1;

    invoke(task, callback, drawing);

    elapsed = sa3ds_profile_tick() - began;
    capture_ended = capture_now();
    --depth;
    if (native_vsyncs != vsync) {
        ++cross_vsync_discard;
        scope->valid = 0;
    }
    if (capture_ended.model < capture_began.model ||
        capture_ended.sprite < capture_began.sprite ||
        capture_ended.triangle < capture_began.triangle) {
        scope->valid = 0;
    } else {
        capture_delta = (capture_ended.model - capture_began.model) +
                        (capture_ended.sprite - capture_began.sprite) +
                        (capture_ended.triangle - capture_began.triangle);
    }
    if (scope->valid) {
        uint64_t exclusive = elapsed > scope->child_ticks
                                 ? elapsed - scope->child_ticks : 0;
        uint64_t own_capture = capture_delta > scope->child_capture
                                   ? capture_delta - scope->child_capture : 0;
        uint64_t outside = exclusive > own_capture
                               ? exclusive - own_capture : 0;
        struct row *row = find_row(scope->callback, scope->drawing);
        if (row != NULL) {
            row->inclusive += elapsed;
            row->exclusive += exclusive;
            row->outside_capture += outside;
            if (exclusive > row->maximum)
                row->maximum = exclusive;
            ++row->calls;
        }
    }
    if (report_pending && depth == 0)
        sa3ds_profile_task_report();
    /* Parent exclusive time must not absorb this scope's lookup/report work. */
    child_elapsed = sa3ds_profile_tick() - began;
    if (depth != 0) {
        scopes[depth - 1].child_ticks += child_elapsed;
        if (scope->valid)
            scopes[depth - 1].child_capture += capture_delta;
        else
            scopes[depth - 1].valid = 0;
    }
}

void sa3ds_profile_task_report(void)
{
    FILE *file;
    unsigned i;
    if (report_written || !sa3ds_profile || !sa3ds_task_profile ||
        native_vsyncs < sa3ds_task_profile_until)
        return;
    if (depth != 0) {
        report_pending = 1;
        return;
    }
    report_pending = 0;
    report_written = 1;
    file = fopen("sdmc:/sa3ds/task-profile.csv", "w");
    if (file == NULL)
        return;
    fputs("kind,callback,calls,inclusive_ticks,exclusive_ticks,"
          "outside_capture_ticks,max_exclusive_ticks\n", file);
    for (i = 0; i < TASK_PROFILE_ROWS; ++i) {
        const struct row *row = &rows[i];
        if (row->used)
            fprintf(file, "%s,0x%08lx,%lu,%llu,%llu,%llu,%llu\n",
                    row->drawing ? "draw" : "step",
                    (unsigned long)row->callback,
                    (unsigned long)row->calls,
                    (unsigned long long)row->inclusive,
                    (unsigned long long)row->exclusive,
                    (unsigned long long)row->outside_capture,
                    (unsigned long long)row->maximum);
    }
    fprintf(file, "# from_vsync,%lu\n# until_vsync,%lu\n",
            sa3ds_task_profile_from, sa3ds_task_profile_until);
    fprintf(file, "# row_overflow,%lu\n# depth_overflow,%lu\n"
                  "# cross_vsync_discard,%lu\n",
            (unsigned long)row_overflow, (unsigned long)depth_overflow,
            (unsigned long)cross_vsync_discard);
    fclose(file);
}
