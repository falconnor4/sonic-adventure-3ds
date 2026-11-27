#ifndef SA3DS_TASK_PROFILE_H
#define SA3DS_TASK_PROFILE_H

struct task;
extern int sa3ds_task_profile;
extern unsigned long sa3ds_task_profile_from, sa3ds_task_profile_until;
typedef void (*sa3ds_task_callback)(struct task *);

/* Route each callback through present_run/present_draw exactly once. */
void sa3ds_profile_task_run(struct task *task, sa3ds_task_callback callback,
                            int drawing);

/* Call after ordinary interval logging; an active callback defers the report. */
void sa3ds_profile_task_report(void);

#endif
