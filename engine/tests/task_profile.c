#include <assert.h>
#include <stdint.h>

int sa3ds_profile = 1;
int sa3ds_task_profile = 1;
unsigned long native_vsyncs = 700;
uint64_t sa3ds_ticks_capture[4];
static uint64_t fake_clock;
static unsigned clock_reads, run_calls, draw_calls, simple_calls;

uint64_t sa3ds_tick(void)
{
    ++clock_reads;
    return fake_clock;
}

struct task { int unused; };
typedef void (*callback)(struct task *);
void present_run(struct task *, callback);
void present_draw(struct task *, callback);

#include "../3ds/task_profile.c"

static void child_cb(struct task *task)
{
    (void)task;
    fake_clock += 4;
    sa3ds_ticks_capture[2] += 2;
}

static void root_cb(struct task *task)
{
    fake_clock += 2;
    sa3ds_ticks_capture[0] += 3;
    sa3ds_profile_task_run(task, child_cb, 0);
    fake_clock += 1;
}

static void cross_cb(struct task *task)
{
    (void)task;
    fake_clock += 2;
    ++native_vsyncs;
}

static void simple_cb(struct task *task)
{
    (void)task;
    ++simple_calls;
}

void present_run(struct task *task, callback cb)
{
    ++run_calls;
    ++fake_clock;
    cb(task);
    ++fake_clock;
}

void present_draw(struct task *task, callback cb)
{
    ++draw_calls;
    ++fake_clock;
    cb(task);
    ++fake_clock;
}

int main(void)
{
    struct task task = {0};
    unsigned before_reads;
    struct row *root, *child;

    sa3ds_profile_task_run(&task, root_cb, 0);
    root = find_row((uintptr_t)root_cb, 0);
    child = find_row((uintptr_t)child_cb, 0);
    assert(run_calls == 2);
    assert(root && root->calls == 1 && root->inclusive == 11 &&
           root->exclusive == 5 && root->outside_capture == 2);
    assert(child && child->calls == 1 && child->inclusive == 6 &&
           child->exclusive == 6 && child->outside_capture == 4);

    sa3ds_profile_task_run(&task, cross_cb, 0);
    assert(cross_vsync_discard == 1);
    assert(find_row((uintptr_t)cross_cb, 0)->calls == 0);

    before_reads = clock_reads;
    sa3ds_profile = 0;
    sa3ds_profile_task_run(&task, simple_cb, 1);
    assert(clock_reads == before_reads);
    assert(draw_calls == 1 && simple_calls == 1);
    native_vsyncs = 1200;
    sa3ds_profile_task_report();
    assert(!report_written && !report_pending);
    sa3ds_profile = 1;
    sa3ds_task_profile_from = 1300;
    sa3ds_task_profile_until = 1400;
    before_reads = clock_reads;
    sa3ds_profile_task_run(&task, simple_cb, 0);
    assert(clock_reads == before_reads);
    native_vsyncs = 1300;
    sa3ds_profile_task_run(&task, simple_cb, 0);
    assert(find_row((uintptr_t)simple_cb, 0)->calls == 1);
    return 0;
}
