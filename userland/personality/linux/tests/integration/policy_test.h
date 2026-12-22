#pragma once

#define SELINUX_ROOT "/sys/fs/selinux/"

/* Linux が status から返す先頭の 5 ワード。 */
struct policy_status {
    uint32_t version;
    uint32_t sequence;
    uint32_t enforcing;
    uint32_t policyload;
    uint32_t deny_unknown;
};

static struct policy_status read_status(int port)
{
    struct open_file file;
    CHECK(!file_open(port, SELINUX_ROOT "status", O_RDONLY, 0, 0, &file));
    struct policy_status status;
    CHECK(file_read(&file, &status, sizeof status, -1) == sizeof status);
    CHECK(!file_close(&file));
    CHECK(!(status.sequence & 1));
    return status;
}

static long set_mode(int port, int enforcing)
{
    struct open_file file;
    int error = file_open(port, SELINUX_ROOT "enforce", O_WRONLY, 0, 0, &file);
    if (error) {
        return error;
    }
    file.window[0] = enforcing ? '1' : '0';
    struct file_request write = {.op = FILE_WRITE, .length = 1};
    long result = file_call(&file, write, NULL);
    CHECK(!file_close(&file));
    return result;
}

static long load_policy(int port, const void *data, size_t length)
{
    struct open_file file;
    int error = file_open(port, SELINUX_ROOT "load", O_WRONLY, 0, 0, &file);
    if (error) {
        return error;
    }

    long result = file_write_once(port, file.handle, data, length);
    CHECK(!file_close(&file));
    return result;
}

static void reload(int port, const char *path)
{
    struct open_file file;
    CHECK(!file_open(port, path, O_RDONLY, 0, 0, &file));
    struct file_info info;
    CHECK(!file_call(&file, (struct file_request){.op = FILE_STAT}, &info));
    CHECK(info.size && info.size < FILE_IMAGE_WINDOW);

    unsigned char *data = malloc(info.size);
    CHECK(data);
    size_t done = 0;
    while (done < info.size) {
        long bytes = file_read(&file, data + done, info.size - done, -1);
        CHECK(bytes > 0);
        done += bytes;
    }
    CHECK(!file_close(&file));
    CHECK(load_policy(port, data, done) == (long)done);
    free(data);
}

static void check_reload(int admin)
{
    int inspector = issue("system_u:system_r:inspector_t", "");
    CHECK(inspector >= 0);
    struct open_file file;
    CHECK(file_open(inspector, "/labelled", O_RDONLY, 0, 0, &file) == -EACCES);

    struct policy_status before = read_status(admin);
    CHECK(load_policy(admin, "invalid", 7) == -EINVAL);
    CHECK(read_status(admin).policyload == before.policyload);

    reload(admin, "/updated.policy");
    struct policy_status updated = read_status(admin);
    CHECK(updated.policyload > before.policyload);
    CHECK(!file_open(inspector, "/labelled", O_RDONLY, 0, 0, &file));

    char value;
    CHECK(file_read(&file, &value, 1, 0) == 1 && value == 'P');

    /* 同じ登録と同じ開いたファイルで、古い許可が残らないことを確かめる。 */
    reload(admin, "/etc/selinux/kobox/policy");
    CHECK(read_status(admin).policyload > updated.policyload);
    CHECK(file_read(&file, &value, 1, 0) == -EACCES);
    CHECK(!file_close(&file));
    CHECK(!pacha_sys_fd_close(inspector));
}

/* 開いた主体が管理権を持っていても、書き込む利用端で検査する。 */
static void check_admin_transfer(int admin, int ordinary)
{
    struct open_file source;
    CHECK(!file_open(admin, SELINUX_ROOT "enforce", O_WRONLY, 0, 0, &source));
    CHECK(!file_call(&source, (struct file_request){.op = FILE_OFFER}, NULL));
    struct file_ticket ticket;
    memcpy(&ticket, source.window, sizeof ticket);

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct open_file received;
    uint64_t handle;
    CHECK(!file_inherit(ordinary, ticket, &box, &handle));
    CHECK(!file_import(&box, &received));
    ipc_release(&box);

    received.window[0] = '0';
    struct file_request write = {.op = FILE_WRITE, .length = 1};
    CHECK(file_call(&received, write, NULL) == -EPERM);
    CHECK(!file_close(&received));
    CHECK(!file_close(&source));
}

static void check_management(int permissive)
{
    struct file_credentials ids = {0};
    strcpy(ids.security.context, "system_u:system_r:policy_admin_t");
    int admin = file_derive_selinux(8, &ids);
    int ordinary = file_derive(8, &ids);
    strcpy(ids.security.context, "system_u:system_r:workload_t");
    int restricted = file_derive_selinux(8, &ids);
    CHECK(admin >= 0 && ordinary >= 0 && restricted >= 0);

    /* どの利用端も UID 0。管理権だけ、またはポリシー許可だけでは更新できない。 */
    CHECK(read_status(admin).enforcing == !permissive);
    CHECK(set_mode(ordinary, permissive) == -EPERM);
    CHECK(set_mode(restricted, permissive) == -EACCES);
    CHECK(load_policy(ordinary, "invalid", 7) == -EPERM);
    CHECK(load_policy(restricted, "invalid", 7) == -EACCES);

    check_admin_transfer(admin, ordinary);
    CHECK(set_mode(admin, 0) == 1);
    CHECK(!read_status(admin).enforcing);
    CHECK(set_mode(restricted, 1) == -EACCES);
    CHECK(set_mode(admin, 1) == 1);
    CHECK(read_status(admin).enforcing);
    check_reload(admin);
    CHECK(set_mode(admin, !permissive) == 1);

    CHECK(!pacha_sys_fd_close(restricted));
    CHECK(!pacha_sys_fd_close(ordinary));
    CHECK(!pacha_sys_fd_close(admin));
    fprintf(stderr, "SELinux management passed\n");
}
