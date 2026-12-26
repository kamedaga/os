#include "policy.h"
#include "exec.h"
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <sys/prctl.h>

enum {
    NOROOT = 1,
    NO_SETUID_FIXUP = 4,
    KEEP_CAPS = 16,
    KEEP_CAPS_LOCKED = 32,
    NO_AMBIENT_RAISE = 64,
    SECURE_LOCKS = 0xaa,
    SECURE_MASK = 0xff,
};

/* access(2) は実 ID に合わせて検査用の実効集合を選ぶ。
 * 元のスレッドに設定された資格情報は変更しない。 */
uint64_t access_capabilities(const struct file_credentials *ids)
{
    if (ids->caps.securebits & NO_SETUID_FIXUP) {
        return ids->caps.effective;
    }
    return ids->user.real == 0 ? ids->caps.permitted : 0;
}

/* Supervisor 自身が代行する操作で使うビット。VFS 内の判定は
 * kobox2 が登録済みの Linux 資格情報で行う。 */
bool may_use_capability(const struct file_credentials *ids, unsigned cap)
{
    static const char *const permissions[LC_LAST + 1] = {
        [LC_CHOWN] = "chown",
        [LC_DAC_OVERRIDE] = "dac_override",
        [LC_DAC_READ_SEARCH] = "dac_read_search",
        [LC_FOWNER] = "fowner",
        [LC_KILL] = "kill",
        [LC_SETGID] = "setgid",
        [LC_SETUID] = "setuid",
        [LC_SETPCAP] = "setpcap",
        [LC_NET_ADMIN] = "net_admin",
        [LC_IPC_OWNER] = "ipc_owner",
        [LC_SYS_PTRACE] = "sys_ptrace",
        [LC_SYS_ADMIN] = "sys_admin",
        [LC_SYS_RESOURCE] = "sys_resource",
    };
    if (cap > LC_LAST || !permissions[cap] || !capable(ids, cap)) {
        return false;
    }
    const char *subject = ids->security.context;
    const char *kind = cap < 32 ? "capability" : "capability2";
    return policy_check(subject, subject, kind, permissions[cap]) == 0;
}

int set_capabilities(struct file_credentials *ids, uint64_t effective, uint64_t permitted,
                     uint64_t inheritable)
{
    struct linux_caps *c = &ids->caps;
    const char *subject = ids->security.context;
    int error = policy_check(subject, subject, "process", "setcap");
    if (error) {
        return error;
    }

    if (permitted & ~c->permitted) {
        return -EPERM;
    }

    if (effective & ~permitted) {
        return -EPERM;
    }

    /* Bounding を縮めても、すでに Inheritable にあるビットは残せる。 */
    uint64_t added = inheritable & ~c->inheritable;
    if (added & ~c->bounding) {
        return -EPERM;
    }

    if ((added & ~c->permitted) && !may_use_capability(ids, LC_SETPCAP)) {
        return -EPERM;
    }

    c->effective = effective;
    c->permitted = permitted;
    c->inheritable = inheritable;
    c->ambient &= permitted & inheritable;

    return 0;
}

static int ambient(struct linux_caps *c, uint64_t op, uint64_t cap)
{
    if (op == PR_CAP_AMBIENT_CLEAR_ALL) {
        if (cap) {
            return -EINVAL;
        }

        c->ambient = 0;

        return 0;
    }

    if (cap > LC_LAST) {
        return -EINVAL;
    }

    uint64_t bit = LC_BIT(cap);

    switch (op) {
    case PR_CAP_AMBIENT_IS_SET:
        return !!(c->ambient & bit);

    case PR_CAP_AMBIENT_LOWER:
        c->ambient &= ~bit;

        return 0;

    case PR_CAP_AMBIENT_RAISE:
        if (c->securebits & NO_AMBIENT_RAISE) {
            return -EPERM;
        }

        uint64_t eligible = c->permitted & c->inheritable;
        if (!(eligible & bit)) {
            return -EPERM;
        }

        c->ambient |= bit;

        return 0;

    default:
        return -EINVAL;
    }
}

static int set_securebits(struct file_credentials *ids, uint64_t requested)
{
    struct linux_caps *caps = &ids->caps;
    if (!may_use_capability(ids, LC_SETPCAP)) {
        return -EPERM;
    }

    if (requested > SECURE_MASK) {
        return -EPERM;
    }

    /* 各設定のすぐ上のビットがロック。ロック自体も解除できない。 */
    unsigned locks = caps->securebits & SECURE_LOCKS;
    unsigned protected_bits = locks | (locks >> 1);
    unsigned changed = caps->securebits ^ requested;
    if (changed & protected_bits) {
        return -EPERM;
    }

    caps->securebits = requested;

    return 0;
}

int capability_control(struct file_credentials *ids, const uint64_t args[5])
{
    struct linux_caps *c = &ids->caps;
    uint64_t value = args[1];

    switch (args[0]) {
    case PR_CAPBSET_READ:
        if (value > LC_LAST) {
            return -EINVAL;
        }

        return !!(c->bounding & LC_BIT(value));

    case PR_CAPBSET_DROP:
        if (!may_use_capability(ids, LC_SETPCAP)) {
            return -EPERM;
        }

        if (value > LC_LAST) {
            return -EINVAL;
        }

        c->bounding &= ~LC_BIT(value);

        return 0;

    case PR_GET_KEEPCAPS:
        return !!(c->securebits & KEEP_CAPS);

    case PR_SET_KEEPCAPS:
        if (value > 1) {
            return -EINVAL;
        }

        if (c->securebits & KEEP_CAPS_LOCKED) {
            return -EPERM;
        }

        if (value) {
            c->securebits |= KEEP_CAPS;
        } else {
            c->securebits &= ~KEEP_CAPS;
        }

        return 0;

    case PR_GET_SECUREBITS:
        return c->securebits;

    case PR_SET_SECUREBITS:
        return set_securebits(ids, value);

    case PR_CAP_AMBIENT:
        if (args[3] || args[4]) {
            return -EINVAL;
        }

        return ambient(c, value, args[2]);

    case PR_GET_NO_NEW_PRIVS:
        if (value || args[2] || args[3] || args[4]) {
            return -EINVAL;
        }

        return c->no_new_privs;

    case PR_SET_NO_NEW_PRIVS:
        if (value != 1 || args[2] || args[3] || args[4]) {
            return -EINVAL;
        }

        c->no_new_privs = 1;

        return 0;

    default:
        return -EINVAL;
    }
}

static bool has_root(struct file_ids u)
{
    return !u.real || !u.effective || !u.saved;
}

void capabilities_after_uid(struct linux_caps *c, struct file_ids old, struct file_ids next,
                            bool fs_only)
{
    if (c->securebits & NO_SETUID_FIXUP) {
        return;
    }

    if (fs_only) {
        const uint64_t files = LC_BIT(LC_CHOWN) | LC_BIT(LC_DAC_OVERRIDE) |
                               LC_BIT(LC_DAC_READ_SEARCH) | LC_BIT(LC_FOWNER) |
                               LC_BIT(LC_FSETID) | LC_BIT(LC_LINUX_IMMUTABLE) |
                               LC_BIT(LC_MKNOD) | LC_BIT(LC_MAC_OVERRIDE);
        if (!old.fs && next.fs) {
            c->effective &= ~files;
        }

        if (old.fs && !next.fs) {
            c->effective |= c->permitted & files;
        }

        return;
    }

    if (has_root(old) && !has_root(next)) {
        if (!(c->securebits & KEEP_CAPS)) {
            c->effective = 0;
            c->permitted = 0;
        }

        c->ambient = 0;
    }

    if (!old.effective && next.effective) {
        c->effective = 0;
    }

    if (old.effective && !next.effective) {
        c->effective = c->permitted;
    }
}

/* 実行ファイルに基づく ID の変更は、必ず Supervisor で確定した値から行う。 */
static void apply_setid(struct file_credentials *ids, const struct fs_exec_attributes *file)
{
    if (file->mode & S_ISUID) {
        ids->user.effective = file->uid;
    }

    /* グループ実行ビットのない setgid は実行時の ID を変えない。 */
    unsigned setgid = S_ISGID | S_IXGRP;
    if ((file->mode & setgid) == setgid) {
        ids->group.effective = file->gid;
    }
}

int exec_credentials(struct file_credentials *next, const struct fs_exec_attributes *file)
{
    struct linux_caps *caps = &next->caps;
    bool honor = file && !file->nosuid && !caps->no_new_privs;
    bool has_caps = honor && file->has_caps;
    unsigned previous_uid = next->user.effective;
    unsigned previous_gid = next->group.effective;

    if (honor) {
        apply_setid(next, file);
    }

    bool changed_uid = previous_uid != next->user.effective;
    bool changed_gid = previous_gid != next->group.effective;
    if (changed_uid || changed_gid || has_caps) {
        caps->ambient = 0;
    }

    uint64_t permitted = caps->ambient;
    bool effective = false;

    if (has_caps) {
        permitted |= file->permitted & caps->bounding;
        permitted |= file->inheritable & caps->inheritable;
        effective = file->effective;

        if (effective && (file->permitted & ~permitted)) {
            return -EPERM;
        }
    }

    /* 一般ユーザーが file capability 付き setuid-root を起動するときは
     * ファイル側が明示した集合を優先する。 */
    bool root = next->user.effective == 0;
    bool limited_root = has_caps && root && next->user.real != 0;
    if (!(caps->securebits & NOROOT) && !limited_root) {
        if (root || next->user.real == 0) {
            permitted |= caps->bounding | caps->inheritable;
        }

        if (root) {
            effective = true;
        }
    }

    if (caps->no_new_privs) {
        permitted &= caps->permitted;
    }

    caps->permitted = permitted;
    caps->effective = effective ? permitted : caps->ambient;
    caps->securebits &= ~KEEP_CAPS;

    /* exec が成功したときにだけ一回限りの指定を消費する。 */
    next->labels = (struct process_labels){0};
    strcpy(next->labels.previous, next->security.context);
    memset(next->security.fscreate, 0, sizeof next->security.fscreate);

    next->user.saved = next->user.effective;
    next->user.fs = next->user.effective;
    next->group.saved = next->group.effective;
    next->group.fs = next->group.effective;

    return 0;
}

void credentials_after_exec(struct file_credentials *ids)
{
    exec_credentials(ids, NULL);
}
