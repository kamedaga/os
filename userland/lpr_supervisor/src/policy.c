#include "policy.h"
#include "../../filed/include/filed/client.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Supervisor のイベントループだけがこの窓を使用する。 */
static struct open_file policy;

static int read_node(unsigned node, const struct file_policy_query *request,
                     void *answer, size_t capacity)
{
    memcpy(policy.window, request, sizeof *request);
    struct file_request q = {.op = FILE_POLICY_QUERY, .flags = node};
    long length = file_call(&policy, q, NULL);
    if (length <= 0) {
        return length ? length : -EIO;
    }
    if ((size_t)length > capacity) {
        return -EOVERFLOW;
    }
    memcpy(answer, policy.window, length);
    return length;
}

static int query(unsigned node, const struct file_policy_query *request,
                 char *answer, size_t capacity)
{
    int length = read_node(node, request, answer, capacity);
    if (length < 0) {
        return length;
    }
    if ((size_t)length == capacity) {
        return answer[length - 1] ? -EOVERFLOW : 0;
    }
    answer[length] = 0;
    return 0;
}

struct policy_status {
    uint32_t version;
    uint32_t sequence;
    uint32_t enforcing;
    uint32_t policyload;
    uint32_t deny_unknown;
};

static int read_status(struct policy_status *status)
{
    int length = read_node(POLICY_STATUS, &(struct file_policy_query){0}, status, sizeof *status);
    if (length != sizeof *status) {
        return length < 0 ? length : -EPROTO;
    }
    return status->sequence & 1 ? -EAGAIN : 0;
}

int policy_sequence(uint32_t *sequence)
{
    struct policy_status status;
    int error = read_status(&status);
    if (!error) {
        *sequence = status.sequence;
    }
    return error;
}

int policy_context(const char *text, char label[FILE_CONTEXT_BYTES])
{
    if (!*text || strnlen(text, FILE_CONTEXT_BYTES) == FILE_CONTEXT_BYTES ||
        strpbrk(text, " \t\r\n")) {
        return -EINVAL;
    }
    struct file_policy_query request = {0};
    strcpy(request.question, text);
    return query(POLICY_CONTEXT, &request, label, FILE_CONTEXT_BYTES);
}

int policy_init(const char *context)
{
    int error = file_session(LPRS_POLICY, &policy);
    if (error) {
        return error;
    }

    char label[FILE_CONTEXT_BYTES];
    error = policy_context(context, label);
    if (error) {
        return error;
    }
    return strcmp(label, context) ? -EINVAL : 0;
}

static int number(unsigned node, const struct file_policy_query *request)
{
    char answer[32];
    int error = query(node, request, answer, sizeof answer);
    if (error) {
        return error;
    }
    char *end;
    long value = strtol(answer, &end, 10);
    if (end == answer || *end || value < 0 || value > 65535) {
        return -EPROTO;
    }
    return value;
}

/* 途中でポリシーが切り替わったら、旧世代の権限番号を
 * 新世代のビットマスクに適用しない。 */
static int decide(struct policy_status status, const char *from, const char *to,
                  struct file_policy_query request)
{
    int index = number(POLICY_CLASS, &request);
    if (index <= 0) {
        return index ? index : -EPROTO;
    }
    int bit = number(POLICY_PERMISSION, &request);
    if (bit <= 0 || bit > 32) {
        return bit < 0 ? bit : -EPROTO;
    }

    snprintf(request.question, sizeof request.question, "%s %s %d", from, to, index);
    char answer[128];
    int error = query(POLICY_ACCESS, &request, answer, sizeof answer);
    if (error) {
        return error;
    }

    /* access は許可、決定済み、監査二種、世代、フラグの順に返す。 */
    char *cursor = answer;
    unsigned fields[6];
    for (int i = 0; i < 6; ++i) {
        char *end;
        fields[i] = strtoul(cursor, &end, i == 4 ? 10 : 16);
        if (end == cursor) {
            return -EPROTO;
        }
        cursor = end;
    }
    struct policy_status latest;
    error = read_status(&latest);
    if (error) {
        return error;
    }
    if (status.sequence != latest.sequence ||
        (latest.policyload && latest.policyload != fields[4])) {
        return -EAGAIN;
    }
    unsigned allowed = fields[0];
    unsigned flags = fields[5];
    if ((allowed & (1u << (bit - 1))) || (flags & 1)) {
        return 0;
    }
    return latest.enforcing ? -EACCES : 0;
}

/* 対話中は同じ端末への照会が続く。成功した判定だけを小さな表に残す。
 * 再利用の前にも必ず Linux の status を読み、照会失敗時は許可しない。 */
struct decision {
    struct policy_status status;
    char source[FILE_CONTEXT_BYTES];
    char target[FILE_CONTEXT_BYTES];
    char kind[48];
    char permission[48];
};

int policy_capsule(const struct file_credentials *ids)
{
    return policy_check(ids->security.context, "system_u:system_r:capsule_t", "fd", "use");
}

int policy_check(const char *from, const char *to, const char *kind, const char *permission)
{
    static struct decision cache[16];
    static unsigned next;
    struct file_policy_query request = {0};
    if (strlen(kind) >= sizeof request.kind || strlen(permission) >= sizeof request.permission ||
        strlen(from) >= FILE_CONTEXT_BYTES || strlen(to) >= FILE_CONTEXT_BYTES) {
        return -EINVAL;
    }

    struct policy_status status;
    int error = read_status(&status);
    if (error) {
        return error;
    }
    for (unsigned i = 0; i < sizeof cache / sizeof cache[0]; ++i) {
        const struct decision *d = &cache[i];
        if (!memcmp(&d->status, &status, sizeof status) &&
            !strcmp(d->source, from) && !strcmp(d->target, to) &&
            !strcmp(d->kind, kind) && !strcmp(d->permission, permission)) {
            return 0;
        }
    }

    strcpy(request.kind, kind);
    strcpy(request.permission, permission);
    error = decide(status, from, to, request);
    if (error) {
        return error;
    }
    struct decision *d = &cache[next++ % (sizeof cache / sizeof cache[0])];
    d->status = status;
    strcpy(d->source, from);
    strcpy(d->target, to);
    strcpy(d->kind, kind);
    strcpy(d->permission, permission);
    return 0;
}

/* 入力を一度だけ取り込み、Linux が解決した正式名を記録する。
 * 空文字列は次回作成時の指定を解除する。 */
static int read_label(int memory, char *label)
{
    char text[FILE_CONTEXT_BYTES];
    const void *view = file_readonly_window(memory, 4096);
    if (!view) {
        return -EFAULT;
    }
    memcpy(text, view, sizeof text);
    file_unmap_window((void *)view, 4096);
    return text[0] ? policy_context(text, label) : 0;
}

int policy_attribute(struct file_credentials *ids, int attr, int memory, bool threaded)
{
    static const char *const permissions[ATTR_COUNT] = {
        [ATTR_CURRENT] = "setcurrent",
        [ATTR_EXEC] = "setexec",
        [ATTR_FSCREATE] = "setfscreate",
        [ATTR_KEYCREATE] = "setkeycreate",
        [ATTR_SOCKCREATE] = "setsockcreate",
    };
    if ((unsigned)attr >= ATTR_COUNT || !permissions[attr]) {
        return -EINVAL;
    }

    char *current = ids->security.context;
    int error = policy_check(current, current, "process", permissions[attr]);
    if (error) {
        return error;
    }
    char label[FILE_CONTEXT_BYTES] = {0};
    error = read_label(memory, label);
    if (error) {
        return error;
    }

    char *target;
    switch (attr) {
    case ATTR_CURRENT:
        if (!*label) {
            return -EINVAL;
        }
        if (threaded && strcmp(label, current)) {
            return -EPERM;
        }
        error = policy_check(current, label, "process", "dyntransition");
        if (error) {
            return error;
        }
        strcpy(ids->labels.previous, current);
        target = current;
        break;
    case ATTR_EXEC:
        target = ids->labels.exec;
        break;
    case ATTR_FSCREATE:
        target = ids->security.fscreate;
        break;
    case ATTR_SOCKCREATE:
        target = ids->labels.sockcreate;
        break;
    case ATTR_KEYCREATE:
        if (*label) {
            error = policy_check(current, label, "key", "create");
            if (error) {
                return error;
            }
        }
        target = ids->labels.keycreate;
        break;
    default:
        return -EINVAL;
    }

    memcpy(target, label, sizeof label);
    return 0;
}
