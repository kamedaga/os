#ifndef SESSIOND_BOOT_H
#define SESSIOND_BOOT_H

/* rootはこの枝の外に残り、管理者の障害時にも子孫を終了できる。 */
enum {
    SESSIONS_JOB = 5,
    SESSIONS_POOL = 6,
    SESSIONS_CONTROL = 7,
    PTMX_GRANT = 8,
    FILES_GRANT = 9,
    POLICY_GRANT = 12,
};
#define SESSIONS_JOB_RIGHTS (PACHA_R_DELEGATE | PACHA_R_USE | PACHA_R_CONTROL | \
                             PACHA_R_INSPECT | PACHA_R_WAIT | PACHA_R_TRANSFER)
#endif
