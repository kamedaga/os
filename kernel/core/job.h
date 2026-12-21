#ifndef PACHA_JOB_H
#define PACHA_JOB_H
#include "execution.h"
#include "../../abi/include/pacha/job.h"

struct sys_context;
struct sys_runtime;

/* Taskと子Jobから親への参照だけが寿命を延ばす。逆向きの一覧は編集区間で辿る。 */
struct job {
    struct object object;
    struct charge body;
    struct watch_list watches;
    struct pacha_job_info info;
    struct job *parent, *children, *next, **link;
    struct task *tasks;
};

int job_root(struct sys_runtime *, struct task *, uint32_t fd);
int job_select(struct sys_context *, struct job **);
int job_join(struct job *, struct task *);
void job_leave(struct task *);
bool job_reap(struct job *);
int64_t sys_job(struct sys_context *);
#endif
