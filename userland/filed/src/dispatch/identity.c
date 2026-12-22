#include "filed/identity.h"
#include "filed/runtime.h"
#include "filed/storage_owner.h"
#ifdef FILED_SUBSCRIPTION
#include <pacha/channel.h>
#else
#include "filed/ipc_protocol.h"
#include "pacha/ipc.h"
#endif
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

int filed_owner_control(filed_runtime_t *rt,
                        kb2_fs_request_t *r,
                        const uint8_t *original,
                        size_t size,
                        kb2_fs_response_t *response)
{
    if (!rt || !r || !response || size < KB2_FILESYSTEM_REQUEST_SIZE)
        return -EINVAL;
    uint8_t *copy = malloc(size);
    if (!copy)
        return -ENOMEM;
    if (original)
        memcpy(copy, original, size);
    else
        memset(copy, 0, size);
    r->generation = rt->storage_generation;
    if (rt->request_sequence == UINT64_MAX) {
        free(copy);
        return -EOVERFLOW;
    }
    r->sequence = __atomic_add_fetch(&rt->request_sequence, 1, __ATOMIC_RELAXED);
    int status = kb2_fs_request_encode(copy, KB2_FILESYSTEM_REQUEST_SIZE, size, r);
    uint8_t reply[KB2_FILESYSTEM_RESPONSE_SIZE];
    size_t used = 0;
    if (!status) {
        filed_mutex_lock(&rt->storage_exchange_lock);
        status =
            filed_storage_owner_control_call(rt->storage, copy, size, reply, sizeof(reply), &used);
        filed_mutex_unlock(&rt->storage_exchange_lock);
    }
    if (!status &&
        (kb2_fs_response_decode(reply, used, response) || !kb2_fs_response_matches(response, r)))
        status = -EPROTO;
    free(copy);
    /* 返信を失っても登録変更が完了している場合がある。結果が確定したLinuxの
     * 操作エラーとは区別し、通信に失敗した世代では権限情報を再利用しない。 */
    if (status) {
        rt->storage_generation = 0;
        return status;
    }
    return response->result < 0 ? (int)response->result : 0;
}

static int credentials_valid(const kb2_fs_request_t *r, const uint8_t *bytes, size_t size)
{
    kb2_fs_credentials_t credentials;
    if (!r || !bytes || !r->credential_generation || r->offset <= 0 || r->offset > INT32_MAX ||
        r->capabilities & ~(uint64_t)KB2_FILESYSTEM_RIGHTS_VALID_MASK ||
        r->data.length != KB2_FILESYSTEM_CREDENTIALS_SIZE || r->data.offset > size ||
        r->data.length > size - r->data.offset || r->groups.offset > size ||
        r->groups.length > size - r->groups.offset ||
        kb2_fs_credentials_decode(bytes + r->data.offset, (size_t)r->data.length, &credentials))
        return -EINVAL;
    return 0;
}

/* 別のクライアントに対する操作は管理端からだけ受理する。 */
int filed_client_create(filed_runtime_t *rt,
                        const kb2_fs_request_t *input,
                        const uint8_t *bytes,
                        size_t size,
                        pacha_fd_t *client_fd,
                        uint64_t *id)
{
    if (!rt || rt->actor || !client_fd || !id)
        return -EPERM;
    int status = credentials_valid(input, bytes, size);
    if (status)
        return status;
    if (rt->client_sequence == UINT64_MAX)
        return -EOVERFLOW;
    struct filed_client *client = calloc(1, sizeof(*client));
    if (!client)
        return -ENOMEM;
#ifdef FILED_SUBSCRIPTION
    struct pacha_pair pair = {PACHA_NO_FD, PACHA_NO_FD};
    status = ipc_pair(8, PACHA_R_RECV | PACHA_R_WAIT, PACHA_R_CALL | PACHA_R_TRANSFER, &pair);
    int server = pair.first, caller = pair.second;
#else
    struct pacha_ipc_channel_pair pair = {-1, -1};
    uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_CALL |
                      PACHA_FD_RIGHT_RECV | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL |
                      PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS;
    status = pacha_ipc_channel_create(&pair, rights, 0);
    pacha_fd_t server = pair.a, caller = pair.b;
#endif
    if (status) {
        free(client);
        return status;
    }
    uint64_t identity = ++rt->client_sequence;
    kb2_fs_request_t control = *input;
    control.client = identity;
    kb2_fs_response_t response;
    status = filed_owner_control(rt, &control, bytes, size, &response);
    /* 名前空間指定を認識しないストレージに通常の利用端を作らせない。 */
    if (!status && control.length && response.handle != identity) {
        kb2_fs_request_t drop = {.opcode = KB2_FILESYSTEM_OP_CLIENT_UNREGISTER, .client = identity};
        filed_owner_control(rt, &drop, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &response);
        status = -EOPNOTSUPP;
    }
    if (status) {
        (void)filed_close_fd(server);
        (void)filed_close_fd(caller);
        free(client);
        return status;
    }
    *client = (struct filed_client){.next = rt->clients,
                                    .id = identity,
                                    .credential_generation = input->credential_generation,
                                    .fd = server,
                                    .subject_generation = input->second_handle
                                                              ? input->second_handle
                                                              : input->credential_generation,
                                    .rights = (uint32_t)input->capabilities,
                                    .pid = (int32_t)input->offset};
    rt->clients = client;
    *client_fd = caller;
    *id = identity;
    return 0;
}

struct filed_client *filed_client_find(filed_runtime_t *rt, uint64_t id)
{
    for (struct filed_client *client = rt->clients; client; client = client->next)
        if (client->id == id)
            return client;
    return NULL;
}

int filed_client_credentials(filed_runtime_t *rt,
                             const kb2_fs_request_t *input,
                             const uint8_t *bytes,
                             size_t size)
{
    if (!rt || rt->actor)
        return -EPERM;
    int status = credentials_valid(input, bytes, size);
    if (status)
        return status;
    struct filed_client *client = filed_client_find(rt, input->client);
    if (!client)
        return -ESRCH;
    if (client->retiring)
        return -ESRCH;
    if (input->offset != client->pid ||
        input->credential_generation <= client->credential_generation)
        return -EPERM;
    kb2_fs_request_t control = *input;
    kb2_fs_response_t response;
    status = filed_owner_control(rt, &control, bytes, size, &response);
    if (!status) {
        client->credential_generation = input->credential_generation;
        client->rights = (uint32_t)input->capabilities;
    }
    return status;
}

static int client_release_finish(filed_runtime_t *rt, struct filed_client *client)
{
    int status;
#ifdef FILED_SUBSCRIPTION
    /* 専用キューもファイル端点を持つ。最後の端点の回収時には切断応答を受信済み。 */
    if (client->open_files)
        return 0;
#else
    status = filed_sessions_release_finish(rt, client);
    if (status <= 0)
        return status;
#endif
    status = client->fd < 0 ? 0 : filed_close_fd(client->fd);
    /* 未回収のセッションが参照するため、解放を確認する前には一覧から外さない。 */
    if (status) {
        rt->storage_generation = 0;
        return status;
    }
    client->fd = -1;
    struct filed_client **cursor = &rt->clients;
    while (*cursor && *cursor != client)
        cursor = &(*cursor)->next;
    if (*cursor)
        *cursor = client->next;
    if (client->releasing)
        --rt->releasing_clients;
    free(client);
    return 1;
}

int filed_client_release(filed_runtime_t *rt, struct filed_client *client)
{
    if (!rt || !client)
        return -EINVAL;
    client->retiring = 1;
    if (rt->actor == client)
        rt->actor = NULL;
    if (!rt->storage_generation)
        return -EIO;
    /* キュー回収中に別のキューが要求を受け付けないよう、先に資格情報を失効させる。 */
    if (!client->revoked) {
        kb2_fs_request_t r = {.opcode = KB2_FILESYSTEM_OP_CLIENT_UNREGISTER,
                              .client = client->id,
                              .credential_generation = client->credential_generation};
        kb2_fs_response_t response;
        int status = filed_owner_control(rt, &r, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &response);
        if (status) {
            rt->storage_generation = 0;
            return status;
        }
        client->revoked = 1;
    }
#ifndef FILED_SUBSCRIPTION
    /* 他のクライアントを止めないよう、受理済みジョブの完了確認は後段で行う。 */
    if (!client->releasing) {
        int status = filed_sessions_release_begin(rt, client);
        if (status)
            return status;
        client->releasing = 1;
        ++rt->releasing_clients;
    }
#endif
    int status = client_release_finish(rt, client);
    return status < 0 ? status : 0;
}
#ifndef FILED_SUBSCRIPTION
int filed_clients_reap(filed_runtime_t *rt)
{
    if (!rt)
        return -EINVAL;
    if (!rt->releasing_clients && !rt->detaching_sessions)
        return 0;
    if (!rt->storage_generation)
        return -EIO;
    filed_mutex_lock(&rt->storage_exchange_lock);
    int status = filed_storage_owner_receive_pending(rt->storage);
    filed_mutex_unlock(&rt->storage_exchange_lock);
    if (status) {
        rt->storage_generation = 0;
        return status;
    }
    status = filed_sessions_reap_detached(rt);
    if (status)
        return status;
    struct filed_client *client = rt->clients;
    while (client) {
        struct filed_client *next = client->next;
        if (client->releasing) {
            status = client_release_finish(rt, client);
            if (status < 0)
                return status;
        }
        client = next;
    }
    return 0;
}

#endif
