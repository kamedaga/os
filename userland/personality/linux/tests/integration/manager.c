#include "shell.h"

#include "../../../../filed/include/filed/derive.h"
#include "../../../../filed/include/filed/direct.h"
#include "../../../../../kobox2/linux-sandbox/kobox/boot/fs_layout.h"
#include <fcntl.h>

/* UID・GID を固定し、主体と作成用のコンテキストだけを変える。 */
static int issue_from(int issuer, const char *subject, const char *create)
{
    struct file_credentials ids = {
        .user = {1000, 1000, 1000, 1000},
        .group = {1000, 1000, 1000, 1000},
        .mask = 0022,
    };

    strcpy(ids.security.context, subject);
    strcpy(ids.security.fscreate, create);
    return file_derive(issuer, &ids);
}

static int issue(const char *subject, const char *create)
{
    return issue_from(8, subject, create);
}

static int receive_file(struct open_file *source, int port)
{
    struct file_request offer = {.op = FILE_OFFER};
    CHECK(!file_call(source, offer, NULL));

    struct file_ticket ticket;
    memcpy(&ticket, source->window, sizeof ticket);
    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    int result = file_inherit(port, ticket, &box, &handle);
    ipc_release(&box);
    return result;
}

/* FileD の通常の RPC にフォールバックできない経路も直接確認する。 */
static void check_queue(int port, int expected)
{
    static const char path[] = "/labelled";
    struct file_direct lane;
    CHECK(!file_direct_open(port, &lane));

    kb2_fs_request_t request = {
        .opcode = KB2_FILESYSTEM_OP_FACCESSAT2,
        .client = lane.binding.client,
        .credential_generation = lane.binding.credential,
        .generation = lane.binding.config.generation,
        .sequence = 1,
        .mode = R_OK,
        .path = {.offset = KB2_FILESYSTEM_REQUEST_SIZE, .length = sizeof path},
    };

    unsigned char input[KB2_FILESYSTEM_REQUEST_SIZE + sizeof path];
    unsigned char output[KB2_FILESYSTEM_RESPONSE_SIZE];
    memcpy(input + KB2_FILESYSTEM_REQUEST_SIZE, path, sizeof path);
    CHECK(!kb2_fs_request_encode(input, sizeof input, sizeof input, &request));

    size_t used;
    kb2_fs_response_t reply;
    CHECK(!file_direct_call(&lane, input, sizeof input, output, sizeof output, &used));
    CHECK(!kb2_fs_response_decode(output, used, &reply));
    CHECK(reply.result == expected);
    CHECK(!file_direct_close(&lane));
}

static int is_permissive(int port)
{
    struct open_file file;
    int rc = file_open(port, "/permissive-test", O_RDONLY, 0, 0, &file);
    if (rc == -ENOENT) {
        return 0;
    }
    CHECK(!rc);
    CHECK(!file_close(&file));
    return 1;
}

static void check_transfer(int source, int peer, int reader, int denied)
{
    int inspector = issue("system_u:system_r:inspector_t", "");
    CHECK(inspector >= 0);

    /* 通常ファイルは全員が読める。reader のみ fd:use を持たない。 */
    struct open_file file;
    CHECK(!file_open(source, "/data", O_RDONLY, 0, 0, &file));
    CHECK(!receive_file(&file, peer));
    CHECK(!receive_file(&file, inspector));
    CHECK(receive_file(&file, reader) == denied);
    CHECK(!file_close(&file));

    /* 同じ inspector が fd:use を通った先で inode の検査を受ける。 */
    CHECK(!file_open(source, "/labelled", O_RDONLY, 0, 0, &file));
    CHECK(receive_file(&file, inspector) == denied);
    CHECK(!file_close(&file));
    CHECK(!pacha_sys_fd_close(inspector));
}

static void check_receive_modes(int source, int denied)
{
    int auditor = issue("system_u:system_r:auditor_t", "");
    CHECK(auditor >= 0);

    const struct {
        int flags;
        int result;
    } cases[] = {
        {O_RDONLY, 0},
        {O_RDWR, denied},
        {O_WRONLY, denied},
        {O_WRONLY | O_APPEND, 0},
        {O_RDWR | O_APPEND, 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        struct open_file file;
        CHECK(!file_open(source, "/scratch/explicit", cases[i].flags, 0, 0, &file));
        CHECK(receive_file(&file, auditor) == cases[i].result);
        CHECK(!file_close(&file));
    }
    CHECK(!pacha_sys_fd_close(auditor));
}

#include "policy_test.h"

static void check_query_port(void)
{
    struct open_file file;
    CHECK(file_open(9, "/data", O_RDONLY, 0, 0, &file) == -EPERM);
    CHECK(set_mode(9, 0) == -EPERM);
    CHECK(issue_from(9, "system_u:system_r:workload_t", "") == -EPERM);
    CHECK(!file_session(9, &file));

    struct file_request request = {.op = FILE_POLICY_QUERY, .flags = POLICY_STATUS};
    CHECK(file_call(&file, request, NULL) == sizeof(struct policy_status));
    struct file_policy_query q = {.kind = "../enforce"};
    memcpy(file.window, &q, sizeof q);
    request.flags = POLICY_CLASS;
    CHECK(file_call(&file, request, NULL) == -EINVAL);
    request.flags = UINT32_MAX;
    CHECK(file_call(&file, request, NULL) == -EINVAL);
    CHECK(file_call(&file, (struct file_request){.op = FILE_EXCHANGE}, NULL) == -EPERM);
    CHECK(file_call(&file, (struct file_request){.op = FILE_ATTACH}, NULL) == -EPERM);
    CHECK(!file_close(&file));
    fprintf(stderr, "SELinux query port passed\n");
}

/* 元の /data が存在しない受信先を作る。 */
static int empty_view(void)
{
    struct pacha_alloc alloc = {
        {-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096
    };
    int memory = pacha_sys_memory_create(alloc);
    CHECK(memory >= 0);
    struct fs_layout *layout = (void *)file_map_window(memory, 4096);
    CHECK(layout);
    *layout = (struct fs_layout){
        .root = {.kind = FS_TMPFS, .mib = 4, .target = "/"},
        .uid = 1000, .gid = 1000,
    };
    file_unmap_window(layout, 4096);

    struct pacha_message message;
    struct file_request request = {.op = FILE_NAMESPACE};
    ipc_message(&message, &request, sizeof request);
    ipc_attach(&message, memory, PACHA_R_READ | PACHA_R_TRANSFER);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 1, PACHA_FOREVER};
    CHECK(!ipc_call(8, &message, limit, &box));
    CHECK(box.delivery.message.count == 1);
    int issuer = ipc_detach(&box, 0);
    ipc_release(&box);
    pacha_sys_fd_close(memory);
    return issuer;
}

static void delegate(struct open_file *source, int port, int expected)
{
    struct file_request offer = {.op = FILE_DELEGATE};
    CHECK(!file_call(source, offer, NULL));
    struct file_ticket ticket;
    memcpy(&ticket, source->window, sizeof ticket);

    struct ipc_inbox box = IPC_INBOX_INIT;
    uint64_t handle;
    CHECK(file_accept(port, ticket, &box, &handle) == expected);
    ipc_release(&box);
    /* 成否にかかわらず同じ票では再試行できない。 */
    CHECK(file_accept(port, ticket, &box, &handle) == -EBADF);
    ipc_release(&box);
}

static void check_delegation(int source, int denied)
{
    int issuer = empty_view();
    int inspector = issue_from(issuer, "system_u:system_r:inspector_t", "");
    int reader = issue_from(issuer, "system_u:system_r:reader_t", "");
    CHECK(inspector >= 0 && reader >= 0);

    struct open_file file;
    CHECK(file_open(inspector, "/data", O_RDONLY, 0, 0, &file) == -ENOENT);
    CHECK(!file_open(source, "/data", O_RDONLY, 0, 0, &file));
    CHECK(receive_file(&file, inspector) == -EACCES);
    delegate(&file, inspector, 0);
    delegate(&file, reader, denied);
    CHECK(!file_close(&file));

    CHECK(!file_open(source, "/labelled", O_RDONLY, 0, 0, &file));
    delegate(&file, inspector, denied);
    CHECK(!file_close(&file));
    CHECK(!pacha_sys_fd_close(reader));
    CHECK(!pacha_sys_fd_close(inspector));
    CHECK(!pacha_sys_fd_close(issuer));
    fprintf(stderr, "SELinux namespace delegation passed\n");
}

static int check_labels(void)
{
    const char *writer = "system_u:system_r:workload_t";
    CHECK(issue("system_u:system_r:missing_t", "") < 0);
    CHECK(issue("system_u:system_r:kernel_t", "") < 0);
    CHECK(issue(writer, "system_u:object_r:missing_t") < 0);

    int source = issue(writer, "system_u:object_r:private_t");
    int peer = issue(writer, "");
    int reader = issue("system_u:system_r:reader_t", "");
    CHECK(source >= 0 && peer >= 0 && reader >= 0);

    struct open_file file;
    CHECK(!file_open(source, "/scratch/explicit", O_CREAT | O_RDWR, 0644, 0, &file));
    file.window[0] = 'P';
    struct file_request write = {.op = FILE_WRITE, .length = 1};
    CHECK(file_call(&file, write, NULL) == 1);
    CHECK(!file_close(&file));

    int denied = is_permissive(peer) ? 0 : -EACCES;
    check_queue(peer, 0);
    check_queue(reader, denied);
    check_transfer(source, peer, reader, denied);

    check_receive_modes(source, denied);

    CHECK(!pacha_sys_fd_close(source));
    CHECK(!pacha_sys_fd_close(peer));
    CHECK(!pacha_sys_fd_close(reader));
    fprintf(stderr, "SELinux FD checks passed\n");
    return denied == 0;
}

static void send_line(struct shell s, const char *line)
{
    CHECK(write(s.writer, line, strlen(line)) == (ssize_t)strlen(line));
}

int main(void)
{
    check_query_port();
    int permissive = check_labels();
    struct shell a = start("shell"), b = start("admin");
    CHECK(a.id != b.id);
    await(a, SESSION_RUNNING);
    await(b, SESSION_RUNNING);
    send_line(b, "value=beta\n");
    send_line(a, "value=alpha; echo $value:pid=$$; /bin/check --first; echo status=$?; "
                 "/bin/semantics; /bin/runtime; /bin/pseudofs; /bin/unix; /bin/compat; "
                 "/bin/credentials; /bin/privilege; /bin/labels writer; /bin/domains; exit 0\n");
    await(a, PACHA_CLOSED);
    await(b, SESSION_RUNNING);
    send_line(b, "echo $value:pid=$$; /bin/check --first; echo status=$?; "
                 "/bin/semantics; /bin/runtime; /bin/pseudofs; /bin/unix; "
                 "/bin/compat; /bin/credentials; exit 0\n");
    await(b, PACHA_CLOSED);
    CHECK(!pacha_sys_fd_close(a.writer));
    CHECK(!pacha_sys_fd_close(b.writer));
    struct shell limited = start("limited");
    await(limited, PACHA_CLOSED);
    CHECK(!pacha_sys_fd_close(limited.writer));
    struct shell reader = start("reader");
    await(reader, PACHA_CLOSED);
    CHECK(!pacha_sys_fd_close(reader.writer));
    /* 起動直後の監査出力を同じ拒否で埋めず、別の名前空間でも検査する。 */
    int source = issue("system_u:system_r:workload_t", "");
    CHECK(source >= 0);
    check_delegation(source, permissive ? 0 : -EACCES);
    CHECK(!pacha_sys_fd_close(source));
    check_management(permissive);
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
