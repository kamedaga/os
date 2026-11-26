/* Production authorization and handoff lifecycle with a native FD mock.
 * Does not stand in for fork/exec handoff in a guest. */
#define main lprs_program_main
#include "../userland/lpr_supervisor/src/main.c"
#undef main
#include <assert.h>

static uint64_t native_rights[256];
static unsigned closed;
static int fail_create;
static unsigned killed;
static unsigned terminal_signals[256];
int64_t pacha_kernel_status_to_errno(int64_t status) { assert(!status);return 0; }
static _Alignas(pacha_service_envelope_t) unsigned char activation_page[PACHA_SERVICE_PAGE_BYTES];
static unsigned char environment_page[8192];
static struct pacha_ipc_fd activated_cap;
static unsigned activated;

static int fail_extract;
pacha_fd_t pacha_ipc_reply_extract(void)
{
    if (fail_extract) return PACHA_ERR_ALLOC;
    assert(!native_rights[72]);
    native_rights[72] = PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_SEND;
    return 72;
}

int pacha_fd_table(uint64_t minimum, struct pacha_fd_table_info *info)
{
    assert(minimum <= 256);
    *info = (struct pacha_fd_table_info){ .capacity = 256, .maximum = 256 };
    for (unsigned fd = 16; fd < 256; fd++) info->free_slots += !native_rights[fd];
    return 0;
}

long pacha_syscall2(uint64_t number, uint64_t a0, uint64_t a1)
{
    if(number==PACHA_PROCESS_SYSCALL_SIGNAL) { assert(a0<256 && a1==10);terminal_signals[a0]++;return 0; }
    assert(number == PACHA_PROCESS_SYSCALL_KILL && a0 == 94 && a1 == 1 && native_rights[94]);
    killed++;
    return 0;
}

void *pacha_mmap(pacha_fd_t fd, uint64_t size, uint64_t prot, uint64_t flags, uint64_t offset)
{
    if (fd == 78) {
        assert(size <= sizeof(environment_page) && prot == PACHA_PROT_READ && !offset);
        return environment_page;
    }
    assert(fd == 70 && size == sizeof(activation_page) && !offset);
    assert(prot == (PACHA_PROT_READ | PACHA_PROT_WRITE) && flags == PACHA_MMAP_SHARED);
    return activation_page;
}

int pacha_munmap(void *page, uint64_t size)
{
    if (page == environment_page) { assert(size <= sizeof(environment_page)); return 0; }
    assert(page == activation_page && size == sizeof(activation_page));
    return 0;
}

int pacha_ipc_reply(pacha_fd_t fd, const struct pacha_ipc_msg *reply)
{
    assert(fd == 71 && reply->word0 == PACHA_SERVICE_REPLY_MAGIC && !reply->word1);
    assert(reply->word3 == 55 && reply->fd_count == 1);
    activated_cap = reply->fds[0];
    activated++;
    return 0;
}

int pacha_fd_get_info(pacha_fd_t fd, struct pacha_fd_info *info)
{
    if (fd == 78) {
        *info = (struct pacha_fd_info){.kind = PACHA_FD_KIND_VMO, .size = sizeof(environment_page)};
        return 0;
    }
    if (fd < 16 || fd >= 256 || !native_rights[fd]) return -1;
    *info = (struct pacha_fd_info){ .kind = PACHA_FD_KIND_CHANNEL, .rights = native_rights[fd] };
    return 0;
}

int pacha_fd_close(pacha_fd_t fd)
{
    assert(fd >= 16 && fd < 256 && native_rights[fd]);
    native_rights[fd] = 0;
    closed++;
    return 0;
}

int pacha_ipc_channel_create(struct pacha_ipc_channel_pair *pair, uint64_t rights, uint32_t flags)
{
    assert(rights == LPRS_CHANNEL_RIGHTS && !flags);
    if (fail_create) return PACHA_ERR_ALLOC;
    int a = -1, b = -1;
    for (int fd = 16; fd < 256; fd++) {
        if (native_rights[fd]) continue;
        if (a < 0) a = fd;
        else { b = fd; break; }
    }
    assert(b >= 16);
    native_rights[a] = native_rights[b] = rights;
    *pair = (struct pacha_ipc_channel_pair){ a, b };
    return 0;
}

static void fork_image_identity_test(void)
{
    lprs_process_t table[2]={0};
    uint64_t old_pid=g_next_pid, old_token=g_next_token, old_generation=g_next_generation;
    table[0].active=1;table[0].token=91;table[0].pid=21;
    assert(!lprs_environment_copy("TOKEN=before\0", 13, &table[0].environment));
    strcpy(table[0].comm,"browser");strcpy(table[0].cmdline,"/usr/lib/browser/browser");
    g_processes=table;g_process_count=g_process_capacity=2;
    lprs_fork_t request={0};assert(!lprs_fork_begin(91,&request));
    lprs_process_t *child=lprs_find_by_token(request.child_token);
    assert(child && child->ppid==21 && child->pid!=21);
    assert(!strcmp(child->comm,"browser") && !strcmp(child->cmdline,"/usr/lib/browser/browser"));
    strcpy(table[0].cmdline,"/bin/other");
    assert(!strcmp(child->cmdline,"/usr/lib/browser/browser"));
    assert(child->environment == table[0].environment && child->environment->references == 2);
    lprs_environment_drop(&table[0].environment);
    assert(child->environment->references == 1 && !memcmp(child->environment->data,"TOKEN=before",12));
    lprs_environment_drop(&child->environment);
    g_processes=NULL;g_process_count=g_process_capacity=0;
    g_next_pid=old_pid;g_next_token=old_token;g_next_generation=old_generation;
}

static void environment_lifecycle_test(void)
{
    lprs_process_t table[2] = {
        {.active=1,.token=91,.pid=21,.generation=5,.process_fd=90,.pending_exec_fd=-1},
        {.active=1,.token=92,.pid=22,.generation=6,.process_fd=92,.pending_exec_fd=-1},
    };
    table[0].credentials = (struct unix_credentials){.uid=1000,.euid=1000,.suid=1000,.gid=1000,.egid=1000,.sgid=1000};
    table[1].credentials = table[0].credentials;
    g_processes=table;g_process_count=g_process_capacity=2;
    assert(!lprs_environment_copy("OLD=yes\0",8,&table[0].environment));
    lprs_exec_environ_t set={.token=91,.bytes=5000};
    memset(environment_page,'x',5000);environment_page[4999]=0;
    assert(lprs_exec_environ(91,&set,78)==PACHA_STATUS_EINVAL);
    native_rights[94]=PACHA_FD_RIGHT_CLOSE;
    assert(!lprs_exec_commit_begin(91,94));
    assert(!lprs_exec_environ(91,&set,78));
    lprs_process_environ_t query={.pid=21,.length=sizeof(query.data)};
    assert(!lprs_process_environ(92,&query) && query.length==8 && !memcmp(query.data,"OLD=yes",8));
    assert(!lprs_exec_commit_cancel(91));
    assert(!table[0].pending_environment && table[0].environment->bytes==8);
    native_rights[94]=PACHA_FD_RIGHT_CLOSE;
    assert(!lprs_exec_commit_begin(91,94));
    assert(!lprs_exec_environ(91,&set,78));
    environment_page[0]='z'; /* The supervisor retained a copy, not a client mapping. */
    assert(!lprs_exec_commit_done(91));
    assert(table[0].environment->bytes==5000 && table[0].environment->data[0]=='x');
    query=(lprs_process_environ_t){.pid=21,.generation=5,.length=1};
    assert(lprs_process_environ(92,&query)==PACHA_STATUS_EAGAIN);
    query=(lprs_process_environ_t){.pid=21,.offset=4998,.length=10};
    assert(!lprs_process_environ(92,&query) && query.length==2 && !query.data[1]);
    table[1].credentials.euid=1001;
    assert(lprs_process_environ(92,&query)==-PACHA_LINUX_EACCES);
    table[1].credentials.euid=0;
    assert(!lprs_process_environ(92,&query));
    table[0].credentials.suid=2000;table[1].credentials.euid=1000;
    assert(lprs_process_environ(92,&query)==-PACHA_LINUX_EACCES);
    query=(lprs_process_environ_t){.pid=999,.length=1};
    assert(lprs_process_environ(91,&query)==PACHA_STATUS_ESRCH);
    environment_page[4999]='x';native_rights[94]=PACHA_FD_RIGHT_CLOSE;
    assert(!lprs_exec_commit_begin(91,94));
    assert(lprs_exec_environ(91,&set,78)==PACHA_STATUS_EINVAL);
    assert(!lprs_exec_commit_cancel(91));
    lprs_environment_drop(&table[0].environment);
    memset(native_rights,0,sizeof(native_rights));killed=closed=0;
    g_processes=NULL;g_process_count=g_process_capacity=0;
    puts("environment: exec commit/cancel, fork sharing, large data, privacy and generation checks PASS");
}

static void terminal_signal_target_test(void)
{
    lprs_process_t processes[2]={{.active=1,.pid=21,.pgrp=10,.process_fd=90},
        {.active=1,.pid=22,.pgrp=10,.process_fd=92}};
    g_processes=processes;g_process_count=g_process_capacity=2;
    uint64_t delivered=0;
    assert(!lprs_deliver_terminal_signal(21,0,10,&delivered) && delivered==1);
    assert(terminal_signals[90]==1 && !terminal_signals[92]);
    assert(!lprs_deliver_terminal_signal(0,10,10,&delivered) && delivered==2);
    assert(terminal_signals[90]==2 && terminal_signals[92]==1);
    assert(lprs_deliver_terminal_signal(21,10,10,&delivered)==PACHA_STATUS_EINVAL);
    assert(lprs_deliver_terminal_signal(0,0,10,&delivered)==PACHA_STATUS_EINVAL);
    assert(lprs_deliver_terminal_signal(99,0,10,&delivered)==PACHA_STATUS_ESRCH);
    g_processes=NULL;g_process_count=g_process_capacity=0;
    puts("terminal signals: VT controller PID isolated from foreground process group PASS");
}

static void process_lifetime_test(void)
{
    lprs_process_t process={.active=1,.token=91,.pid=21,.process_fd=90,
        .control_fd=80,.pending_exec_fd=-1,.ppid=0};
    g_processes=&process;g_process_count=g_process_capacity=1;
    native_rights[90]=native_rights[80]=PACHA_FD_RIGHT_CLOSE;
    lprs_reply_cap_t reply={.fd=-1};uint64_t pid=0;
    assert(lprs_authorize(0,0,LPRS_OP_PROCESS_LIFETIME,91)==-PACHA_LINUX_EPERM);
    assert(!lprs_authorize(91,0,LPRS_OP_PROCESS_LIFETIME,91));
    assert(lprs_authorize(91,0,LPRS_OP_PROCESS_LIFETIME,92)==-PACHA_LINUX_EPERM);
    fail_create=1;
    assert(lprs_process_lifetime(&process,&reply,&pid)==PACHA_STATUS_ENOMEM);
    assert(process.lifetime_owner_fd<16);fail_create=0;
    assert(!lprs_process_lifetime(&process,&reply,&pid) && pid==21);
    pacha_fd_t owner=process.lifetime_owner_fd,observer=reply.fd;
    assert(owner>=16 && observer>=16 && !(reply.rights&(PACHA_FD_RIGHT_SEND|PACHA_FD_RIGHT_RECV|PACHA_FD_RIGHT_CALL)));
    assert(!(reply.transfer_flags&PACHA_IPC_TRANSFER_MOVE));
    assert(!lprs_process_lifetime(&process,&reply,&pid) && reply.fd==observer);
    native_rights[94]=PACHA_FD_RIGHT_CLOSE;
    assert(!lprs_exec_commit_begin(91,94));assert(!lprs_exec_commit_cancel(91));
    assert(native_rights[owner] && native_rights[observer]);
    native_rights[94]=PACHA_FD_RIGHT_CLOSE;
    assert(!lprs_exec_commit_begin(91,94));assert(!lprs_exec_commit_done(91));
    assert(process.lifetime_owner_fd==owner && process.lifetime_observer_fd==observer);
    assert(native_rights[owner] && native_rights[observer]);
    lprs_notify_exited_child(&process,LPRS_NATIVE_PROCESS_EXITED,0);
    assert(!native_rights[owner] && !native_rights[observer]);
    memset(native_rights,0,sizeof(native_rights));closed=killed=0;
    g_processes=NULL;g_process_count=g_process_capacity=0;
    puts("process lifetime: authenticated self, allocation failure, exec/cancel preservation and real exit PASS");
}


#include "lpr_cgroup_supervisor_unit.inc"

int main(void)
{
    cgroup_supervisor_test();
    terminal_signal_target_test();
    process_lifetime_test();
    environment_lifecycle_test();
    fork_image_identity_test();
    lprs_process_t processes[3] = {
        { .active = 1, .token = 101, .pid = 10, .process_fd = 90, .control_fd = -1,
            .bootstrap_server_fd = -1, .bootstrap_client_fd = -1, .pending_exec_fd = -1 },
        { .active = 1, .token = 102, .pid = 11, .ppid = 10, .process_fd = -1, .control_fd = -1,
            .bootstrap_server_fd = -1, .bootstrap_client_fd = -1, .pending_exec_fd = -1 },
        { .active = 1, .token = 103, .pid = 12, .process_fd = 92, .control_fd = 93,
            .bootstrap_server_fd = -1, .bootstrap_client_fd = -1, .pending_exec_fd = -1 },
    };
    g_processes = processes; g_process_count = 3;
    native_rights[90] = native_rights[92] = native_rights[93] = PACHA_FD_RIGHT_CLOSE;
    lprs_reply_cap_t bootstrap = { .fd = -1 }, control = { .fd = -1 };
    assert(lprs_authorize(0, 0, LPRS_OP_PROCESS_REGISTER_EXEC, 0) == 0);
    assert(lprs_authorize(0, 0, LPRS_OP_PROCESS_GET_STATE, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_prepare_control(&processes[0], &bootstrap) == 0);
    assert(bootstrap.rights == (LPRS_CLIENT_RIGHTS | PACHA_FD_RIGHT_DUP |
        PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS));
    assert(!bootstrap.transfer_flags);
    assert(lprs_prepare_control(&processes[0], &control) == PACHA_STATUS_EAGAIN);
    assert(lprs_authorize(101, 1, LPRS_OP_PROCESS_ACTIVATE, 101) == 0);
    assert(lprs_authorize(101, 1, LPRS_OP_PROCESS_GET_STATE, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 1, LPRS_OP_PROCESS_ACTIVATE, 102) == -PACHA_LINUX_EPERM);
    fail_create = 1;
    assert(lprs_activate_control(&processes[0], &control) == PACHA_STATUS_ENOMEM);
    assert(native_rights[bootstrap.fd] && processes[0].control_fd < 16 && !closed);
    fail_create = 0;
    assert(lprs_activate_control(&processes[0], &control) == 0);
    assert(control.rights == LPRS_CLIENT_RIGHTS && control.transfer_flags ==
        (PACHA_IPC_TRANSFER_PRIVATE | PACHA_IPC_TRANSFER_MOVE | PACHA_IPC_TRANSFER_CLOEXEC));
    assert(closed == 2 && processes[0].bootstrap_server_fd < 16);
    assert(lprs_authorize(101, 1, LPRS_OP_PROCESS_ACTIVATE, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_ACTIVATE, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_GET_STATE, 101) == 0);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_GET_STATE, 103) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_REGISTER_EXEC, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 0, LPRS_OP_SIGNAL_DELIVER_TTY, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_FORK_PARENT_REGISTER, 102) == 0);
    assert(lprs_authorize(103, 0, LPRS_OP_PROCESS_FORK_PARENT_REGISTER, 102) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_FORK_CANCEL, 102) == 0);

    assert(lprs_prepare_control(&processes[1], &bootstrap) == 0);
    assert(lprs_activate_control(&processes[1], &bootstrap) == PACHA_STATUS_EAGAIN);
    processes[1].process_fd = 91;
    native_rights[91] = PACHA_FD_RIGHT_CLOSE;
    processes[1].activation_page_fd = 70;
    processes[1].activation_reply_fd = 71;
    processes[1].activation_header = (pacha_service_envelope_t){ .request_id = 55,
        .header_size = sizeof(pacha_service_envelope_t), .service_id = LPRS_SERVICE_ID,
        .op = LPRS_OP_PROCESS_ACTIVATE };
    native_rights[70] = native_rights[71] = PACHA_FD_RIGHT_CLOSE;
    lprs_complete_activation(&processes[1]);
    assert(activated == 1 && activated_cap.rights == LPRS_CLIENT_RIGHTS &&
        activated_cap.transfer_flags == (PACHA_IPC_TRANSFER_MOVE | PACHA_IPC_TRANSFER_PRIVATE |
            PACHA_IPC_TRANSFER_CLOEXEC));
    assert(!native_rights[70] && !native_rights[71] && processes[1].activation_page_fd < 16);
    assert(((pacha_service_envelope_t *)activation_page)->status == 0);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_FORK_CANCEL, 102) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(102, 0, LPRS_OP_PROCESS_GET_STATE, 101) == -PACHA_LINUX_EPERM);
    assert(lprs_authorize(102, 0, LPRS_OP_PROCESS_GET_STATE, 102) == 0);
    assert(lprs_authorize(0, 0, LPRS_OP_PROCESS_EXEC_COMMIT_BEGIN, 102) == -PACHA_LINUX_EPERM);

    const int old_server = processes[0].control_fd;
    assert(lprs_prepare_exec_control(&processes[0], &bootstrap) == 0);
    assert(bootstrap.rights == LPRS_CLIENT_RIGHTS &&
        bootstrap.transfer_flags == PACHA_IPC_TRANSFER_PRIVATE);
    assert(native_rights[old_server]); /* exec prepare has not revoked the old image */
    const int abandoned_server = processes[0].bootstrap_server_fd;
    const int abandoned_client = processes[0].bootstrap_client_fd;
    assert(lprs_exec_commit_cancel(101) == 0);
    assert(!native_rights[abandoned_server] && !native_rights[abandoned_client]);
    assert(native_rights[old_server] && processes[0].control_fd == old_server);
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_GET_STATE, 101) == 0);
    assert(lprs_prepare_exec_control(&processes[0], &bootstrap) == 0);
    lprs_reply_cap_t new_control;
    assert(lprs_activate_control(&processes[0], &new_control) == PACHA_STATUS_EAGAIN);
    native_rights[94] = PACHA_FD_RIGHT_CLOSE;
    assert(lprs_exec_commit_begin(101, 94) == 0);
    assert(lprs_exec_commit_cancel(101) == 0);
    assert(killed == 1 && !native_rights[94] && native_rights[old_server]);
    assert(lprs_prepare_exec_control(&processes[0], &bootstrap) == 0);
    native_rights[94] = PACHA_FD_RIGHT_CLOSE;
    assert(lprs_exec_commit_begin(101, 94) == 0);
    assert(lprs_activate_control(&processes[0], &new_control) == 0);
    assert(!native_rights[old_server]); /* activation revokes the old image */
    assert(lprs_exec_commit_done(101) == 0 && !native_rights[94]);
    assert(processes[0].process_fd == 90 && native_rights[90] && killed == 1);
    pacha_fd_close(new_control.fd); /* MOVE reply closes the service's client copy */
    unsigned baseline = 0;
    for (int fd = 16; fd < 256; fd++) baseline += !!native_rights[fd];
    for (unsigned cycle = 0; cycle < 1000; cycle++) {
        const uint64_t generation = processes[0].generation;
        assert(lprs_prepare_exec_control(&processes[0], &bootstrap) == 0);
        native_rights[94] = PACHA_FD_RIGHT_CLOSE;
        assert(lprs_exec_commit_begin(101, 94) == 0);
        assert(lprs_activate_control(&processes[0], &new_control) == 0);
        pacha_fd_close(new_control.fd);
        assert(lprs_exec_commit_done(101) == 0);
        assert(processes[0].generation > generation && processes[0].process_fd == 90);
        unsigned live = 0;
        for (int fd = 16; fd < 256; fd++) live += !!native_rights[fd];
        assert(live == baseline && !native_rights[94] && killed == 1);
    }
    processes[0].exit_ready = 1;
    assert(lprs_authorize(101, 0, LPRS_OP_PROCESS_GET_STATE, 101) == PACHA_STATUS_ESRCH);
    pacha_fd_close(92); pacha_fd_close(93);
    processes[2].process_fd = processes[2].control_fd = -1;
    processes[2].ppid = 10;
    assert(lprs_prepare_control(&processes[2], &bootstrap) == 0);
    const int orphan_server = processes[2].bootstrap_server_fd;
    lprs_orphan_children(10);
    assert(!processes[2].active && !native_rights[orphan_server] && !native_rights[bootstrap.fd]);
    for (int fd = 16; fd < 256; fd++) if (native_rights[fd]) pacha_fd_close(fd);
    for (int fd = 16; fd < 240; fd++) native_rights[fd] = PACHA_FD_RIGHT_CLOSE;
    processes[2].active = 1;
    assert(lprs_prepare_control(&processes[2], &bootstrap) == -PACHA_LINUX_EMFILE);
    assert(processes[2].bootstrap_server_fd < 16);
    memset(native_rights, 0, sizeof(native_rights));
    lprs_waiter_t deferred[1] = {0};
    g_waiters = deferred; g_waiter_count = 1; g_waiter_capacity = 1;
    pacha_service_envelope_t header = {.request_id = 123};
    lprs_wait4_t wait = {0};
    fail_extract = 1;
    assert(lprs_queue_waiter(70, PACHA_IPC_REPLY_IMPLICIT, &header, &wait) == PACHA_STATUS_EAGAIN);
    assert(!deferred[0].active && !native_rights[72]);
    fail_extract = 0;
    assert(!lprs_queue_waiter(70, PACHA_IPC_REPLY_IMPLICIT, &header, &wait));
    assert(deferred[0].active && deferred[0].reply_fd == 72 && deferred[0].page_fd == 70);
    assert(deferred[0].header.request_id == 123);
    pacha_fd_close(deferred[0].reply_fd);
    g_waiters = NULL; g_waiter_count = g_waiter_capacity = 0;
    puts("lprs control: one-shot bootstrap, private rights, actor/subject isolation, fork relation, exec revocation, admission passed");
}
