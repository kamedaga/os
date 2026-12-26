#include "file_io.h"
#include "../../../userland/filed/include/filed/direct.h"
#include "../../../userland/filed/include/filed/session.h"
#include <pthread.h>
#include <fcntl.h>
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

/* 各スレッドが専用の Direct Queue レーンを持つことで、マルチスレッドの
 * ファイル I/O を直列化せずに並行実行する。切断・資格情報切替時のみ
 * rwlock の書込みロックで全レーンを同期して閉じる。 */
struct direct_lane {
    struct direct_lane *next;
    struct file_direct lane;
    int connected;
};

static pthread_rwlock_t lane_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static struct direct_lane *all_lanes;
static _Thread_local struct direct_lane *tls_lane;
static pthread_key_t tls_key;
static int key_ready, registered;
static uint64_t sequence;
/* 属性値と大きな読み取りの応答上限。 */
enum { ATTRIBUTE_WINDOW = 72 * 1024 };

static void destroy_thread_lane(void *ptr)
{
    struct direct_lane *node = ptr;
    if (!node) return;
    pthread_rwlock_wrlock(&lane_rwlock);
    pthread_mutex_lock(&pool_lock);
    struct direct_lane **link = &all_lanes;
    while (*link && *link != node) link = &(*link)->next;
    if (*link == node) *link = node->next;
    int was_connected = node->connected;
    node->connected = 0;
    pthread_mutex_unlock(&pool_lock);
    if (was_connected) file_direct_close(&node->lane);
    pthread_rwlock_unlock(&lane_rwlock);
    free(node);
}

void __pacha_files_disconnect(void)
{
    pthread_rwlock_wrlock(&lane_rwlock);
    pthread_mutex_lock(&pool_lock);
    for (struct direct_lane *n = all_lanes; n; n = n->next) {
        if (n->connected) {
            file_direct_close(&n->lane);
            n->connected = 0;
        }
    }
    pthread_mutex_unlock(&pool_lock);
    pthread_rwlock_unlock(&lane_rwlock);
}

/* clone の間は全レーンの送信・生成・破棄を止める。子から FILE_CLOSE を
 * 送ると親の接続まで失われるので、複製されたローカル参照だけを外す。 */
void __pacha_files_before_clone(void)
{
    pthread_rwlock_wrlock(&lane_rwlock);
}

void __pacha_files_after_clone(void)
{
    pthread_rwlock_unlock(&lane_rwlock);
}

int __pacha_files_child(void)
{
    lane_rwlock = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
    for (struct direct_lane *n = all_lanes; n; n = n->next) {
        if (!n->connected) continue;
        struct file_direct *d = &n->lane;
        struct pacha_range window = {(uintptr_t)d->session.window, d->session.window_size};
        if (ph_storage_queue_close(&d->queue) ||
            pacha_sys_memory_unmap(PACHA_LIBC_SELF, window) ||
            pacha_sys_fd_close(d->session.fd) || pacha_sys_fd_close(d->bell))
            return -EIO;
        n->connected = 0;
    }
    return 0;
}

/* lane_rwlock の rdlock 保持中に呼ぶ。自スレッド専用のレーンを確保・接続する。 */
static struct direct_lane *acquire_lane(void)
{
    struct direct_lane *node = tls_lane;
    if (node && node->connected) return node;

    pthread_mutex_lock(&pool_lock);
    if (!key_ready) {
        if (!pthread_key_create(&tls_key, destroy_thread_lane)) key_ready = 1;
    }
    if (!registered && !atexit(__pacha_files_disconnect)) registered = 1;
    if (!node) {
        node = calloc(1, sizeof *node);
        if (node) {
            node->next = all_lanes;
            all_lanes = node;
            tls_lane = node;
            if (key_ready) (void)pthread_setspecific(tls_key, node);
        }
    }
    pthread_mutex_unlock(&pool_lock);
    if (!node) return NULL;
    if (!node->connected) {
        if (file_direct_open(__pacha_files_port, &node->lane)) return NULL;
        node->connected = 1;
    }
    return node;
}

static int submit(kb2_fs_request_t *q, const void *payload, size_t bytes, void *dst,
                  size_t capacity, kb2_fs_response_t *reply)
{
    int read_data = q->opcode == KB2_FILESYSTEM_OP_READ || q->opcode == KB2_FILESYSTEM_OP_PREAD;
    q->sequence = __atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED);
    pthread_rwlock_rdlock(&lane_rwlock);
    struct direct_lane *node = acquire_lane();
    if (!node) {
        pthread_rwlock_unlock(&lane_rwlock);
        /* キューを確保できない場合も、同じ利用者の通常端点で要求できる。 */
        struct open_file session;
        int rc = file_session(__pacha_files_port, &session);
        if (rc) return rc;
        if (read_data && q->length > FILE_WINDOW - KB2_FILESYSTEM_RESPONSE_SIZE)
            q->length = FILE_WINDOW - KB2_FILESYSTEM_RESPONSE_SIZE;
        q->generation = 1;
        rc = file_exchange(&session, q, payload, bytes, reply);
        if (!rc && reply->data_length) {
            if (reply->data_length > capacity) rc = -EPROTO;
            else if (dst)
                memcpy(dst, session.window + KB2_FILESYSTEM_RESPONSE_SIZE, reply->data_length);
        }
        file_close(&session);
        return rc;
    }
    struct file_direct *lane = &node->lane;
    q->generation = lane->binding.config.generation;
    q->client = lane->binding.client;
    q->credential_generation = lane->binding.credential;
    size_t total = KB2_FILESYSTEM_REQUEST_SIZE + bytes;
    size_t arena = lane->binding.config.arena_bytes;
    if (arena <= total + KB2_FILESYSTEM_RESPONSE_SIZE) {
        pthread_rwlock_unlock(&lane_rwlock);
        return -EINVAL;
    }
    size_t room = arena - total - KB2_FILESYSTEM_RESPONSE_SIZE;
    if (read_data && q->length > room) q->length = room;
    size_t out_cap = capacity;
    if (read_data && q->length < out_cap) out_cap = q->length;
    if (out_cap > room) out_cap = room;
    unsigned char *wire = (unsigned char *)lane->queue.channel.mapping.address +
                          lane->queue.channel.arena_offset;
    if (kb2_fs_request_encode(wire, total, total, q)) {
        pthread_rwlock_unlock(&lane_rwlock);
        return -EINVAL;
    }
    if (bytes) memcpy(wire + KB2_FILESYSTEM_REQUEST_SIZE, payload, bytes);
    size_t used;
    int rc = file_direct_call_split(lane, wire, total, reply, dst, out_cap, &used);
    pthread_rwlock_unlock(&lane_rwlock);
    return rc;
}

long __pacha_exchange(kb2_fs_request_t q, const void *payload, size_t bytes, void *dst,
                      size_t capacity)
{
    if (bytes > ATTRIBUTE_WINDOW - KB2_FILESYSTEM_REQUEST_SIZE) return -E2BIG;
    kb2_fs_response_t reply;
    long rc = submit(&q, payload, bytes, dst, capacity, &reply);
    if (!rc) {
        rc = reply.result;
        /* 構造体を返す操作では成功値 0 と返信長が異なる。 */
        int record = (q.opcode == KB2_FILESYSTEM_OP_STATX && !q.mode) ||
                     q.opcode == KB2_FILESYSTEM_OP_STATFS ||
                     (q.opcode == KB2_FILESYSTEM_OP_FCNTL &&
                      (q.flags == F_GETLK || q.flags == F_OFD_GETLK));
        if (reply.data_length > capacity ||
            (dst && rc >= 0 && (record ? capacity : (size_t)rc) != reply.data_length))
            rc = -EPROTO;
    }
    return rc;
}

long __pacha_exchange_open(kb2_fs_request_t q, const void *payload, size_t bytes,
                           uint64_t *handle_out)
{
    if (bytes > ATTRIBUTE_WINDOW - KB2_FILESYSTEM_REQUEST_SIZE) return -E2BIG;
    pthread_rwlock_rdlock(&lane_rwlock);
    struct direct_lane *node = acquire_lane();
    if (!node) {
        pthread_rwlock_unlock(&lane_rwlock);
        return -ENOTSUP;
    }
    struct file_direct *lane = &node->lane;
    q.sequence = __atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED);
    q.generation = lane->binding.config.generation;
    q.client = lane->binding.client;
    q.credential_generation = lane->binding.credential;
    size_t total = KB2_FILESYSTEM_REQUEST_SIZE + bytes;
    if (total + KB2_FILESYSTEM_RESPONSE_SIZE > lane->binding.config.arena_bytes) {
        pthread_rwlock_unlock(&lane_rwlock);
        return -E2BIG;
    }
    unsigned char *wire = (unsigned char *)lane->queue.channel.mapping.address +
                          lane->queue.channel.arena_offset;
    if (kb2_fs_request_encode(wire, total, total, &q)) {
        pthread_rwlock_unlock(&lane_rwlock);
        return -EINVAL;
    }
    if (bytes) memcpy(wire + KB2_FILESYSTEM_REQUEST_SIZE, payload, bytes);
    size_t used;
    kb2_fs_response_t reply;
    int rc = file_direct_call_split(lane, wire, total, &reply, NULL, 0, &used);
    long result = rc;
    if (!rc) {
        result = reply.result;
        if (result >= 0 && handle_out) *handle_out = reply.handle;
    }
    pthread_rwlock_unlock(&lane_rwlock);
    return result;
}
