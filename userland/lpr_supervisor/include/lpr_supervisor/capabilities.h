#pragma once
#include "../../../filed/include/filed/credentials.h"

/* Linux UAPI のビット番号。PachaOS の FD 権限とは別の集合。 */
enum {
    LC_CHOWN = 0,
    LC_DAC_OVERRIDE = 1,
    LC_DAC_READ_SEARCH = 2,
    LC_FOWNER = 3,
    LC_FSETID = 4,
    LC_KILL = 5,
    LC_SETGID = 6,
    LC_SETUID = 7,
    LC_SETPCAP = 8,
    LC_LINUX_IMMUTABLE = 9,
    LC_NET_ADMIN = 12,
    LC_IPC_OWNER = 15,
    LC_SYS_PTRACE = 19,
    LC_SYS_ADMIN = 21,
    LC_SYS_RESOURCE = 24,
    LC_MKNOD = 27,
    LC_MAC_OVERRIDE = 32,
    LC_LAST = 40
};
#define LC_BIT(n) (UINT64_C(1) << (n))
#define LC_VALID (LC_BIT(LC_LAST + 1) - 1)

static inline int capable(const struct file_credentials *ids, unsigned cap)
{
    return (ids->caps.effective & LC_BIT(cap)) != 0;
}
