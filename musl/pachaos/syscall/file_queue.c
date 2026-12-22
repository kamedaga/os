#include "file_io.h"
#include "../../../userland/filed/include/filed/direct.h"
#include "../../../userland/filed/include/filed/session.h"
#include <pthread.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <pachaos/files.h>

void pacha_files_init(int port) { __pacha_files_port = port; }

/* libcの初期化中にはサーバーを起こさない。端点のないTaskでは未接続のまま。 */
int __pacha_files_port = -1;

__attribute__((constructor(101))) static void init_files(void)
{
    int saved = errno;
    unsigned long port = getauxval(AT_PACHA_FILED);
    if (port && port <= INT32_MAX) __pacha_files_port = port;
    errno = saved;
}

/* 専用キューでは要求と返信が一組だけ進行する。送信後の失敗は
 * 書き込み済みかもしれないため、別経路で同じ要求を再送しない。 */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct file_direct lane;
static int connected, registered;
static uint64_t sequence;
/* 属性値は一括で送る。通常の読み書きでは従来の窓だけを予約する。 */
enum { ATTRIBUTE_WINDOW = 72 * 1024 };
static unsigned char input[ATTRIBUTE_WINDOW], output[ATTRIBUTE_WINDOW];

void __pacha_files_disconnect(void)
{
    pthread_mutex_lock(&lock);
    if (connected) file_direct_close(&lane);
    connected = 0;
    pthread_mutex_unlock(&lock);
}

static int submit(kb2_fs_request_t *q, const void *payload, size_t bytes, kb2_fs_response_t *reply)
{
    q->sequence = ++sequence;
    if (!connected) {
        int rc = file_direct_open(__pacha_files_port, &lane);
        if (rc) {
            /* キューを確保できない場合も、同じ利用者の通常端点で要求できる。 */
            struct open_file session;
            rc = file_session(__pacha_files_port, &session);
            if (rc) return rc;
            q->generation = 1;
            rc = file_exchange(&session, q, payload, bytes, reply);
            if (!rc)
                memcpy(output + KB2_FILESYSTEM_RESPONSE_SIZE,
                       session.window + KB2_FILESYSTEM_RESPONSE_SIZE, reply->data_length);
            file_close(&session);
            return rc;
        }
        connected = 1;
        if (!registered && !atexit(__pacha_files_disconnect)) registered = 1;
    }
    q->generation = lane.binding.config.generation;
    q->client = lane.binding.client;
    q->credential_generation = lane.binding.credential;
    size_t total = KB2_FILESYSTEM_REQUEST_SIZE + bytes;
    if (kb2_fs_request_encode(input, sizeof input, total, q)) return -EINVAL;
    if (bytes) memcpy(input + KB2_FILESYSTEM_REQUEST_SIZE, payload, bytes);
    size_t used;
    size_t room = q->length > FILE_WINDOW - KB2_FILESYSTEM_RESPONSE_SIZE && q->opcode == KB2_FILESYSTEM_OP_STATX
                      ? sizeof output : FILE_WINDOW;
    int rc = file_direct_call(&lane, input, total, output, room, &used);
    if (rc) return rc;
    if (kb2_fs_response_decode(output, used, reply) || !kb2_fs_response_matches(reply, q))
        return -EPROTO;
    return 0;
}

long __pacha_exchange(kb2_fs_request_t q, const void *payload, size_t bytes, void *dst,
                      size_t capacity)
{
    if (bytes > sizeof input - KB2_FILESYSTEM_REQUEST_SIZE) return -E2BIG;
    pthread_mutex_lock(&lock);
    kb2_fs_response_t reply;
    long rc = submit(&q, payload, bytes, &reply);
    if (!rc) {
        rc = reply.result;
        /* statx と statfs は成功値 0 と固定長の構造体を返す。 */
        int record = (q.opcode == KB2_FILESYSTEM_OP_STATX && !q.mode) || q.opcode == KB2_FILESYSTEM_OP_STATFS;
        if (reply.data_length > capacity ||
            (dst && rc >= 0 && (record ? capacity : (size_t)rc) != reply.data_length))
            rc = -EPROTO;
        else if (rc >= 0 && reply.data_length)
            memcpy(dst, output + KB2_FILESYSTEM_RESPONSE_SIZE, reply.data_length);
    }
    pthread_mutex_unlock(&lock);
    return rc;
}
