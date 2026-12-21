#ifndef LPR_SUPERVISOR_SESSION_H
#define LPR_SUPERVISOR_SESSION_H
#include <stdint.h>

/* sessiondから監督役への起動契約。PID 1 のFD表には管理用FDを複製しない。 */
enum { LPRS_JOB = 5, LPRS_FACTORY = 6 };
#define LPRS_JOB_RIGHTS (PACHA_R_USE | PACHA_R_WAIT | PACHA_R_CONTROL | PACHA_R_INSPECT)
#define LPRS_HEADER UINT64_C(0x51000000)
#define LPRS_IMAGE (LPRS_HEADER + 4096)

struct lprs_start {
    uint64_t image_bytes;
};
#endif
