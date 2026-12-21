#ifndef PACHA_ABI_JOB_H
#define PACHA_ABI_JOB_H
#include "base.h"

enum { PACHA_INITIAL_JOB = 5, PACHA_INITIAL_FACTORY = 6 };

enum pacha_job_state { PACHA_JOB_ACTIVE = 1, PACHA_JOB_TERMINATING, PACHA_JOB_TERMINATED };

struct pacha_job_info {
    uint32_t state;
    int32_t reason;
    uint64_t tasks, children; /* 直下の未終了Taskと未完了の子Jobだけを数える。 */
};
#endif
