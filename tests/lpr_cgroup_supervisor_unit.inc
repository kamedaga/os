/* Included by the existing supervisor control harness: production lifecycle,
 * credentials and dispatch code, with only native capabilities mocked. */
static lprs_cgroup_request_t cgroup_request(uint32_t action, uint64_t id,
    uint32_t kind, const char *data)
{
    lprs_cgroup_request_t r = {.action=action,.id=id,.kind=kind};
    if (data) { r.length=strlen(data); memcpy(r.data,data,r.length); }
    return r;
}
static void cgroup_supervisor_test(void)
{
    assert(!lprs_cgroups);
    lprs_process_t table[8] = {0};
    g_processes=table;g_process_count=g_process_capacity=8;
    for (unsigned i=0;i<2;i++) {
        table[i].active=1;table[i].token=800+i;table[i].pid=600+i;
        table[i].process_fd=table[i].pending_exec_fd=table[i].control_fd=-1;
        table[i].bootstrap_server_fd=table[i].bootstrap_client_fd=-1;
        table[i].activation_page_fd=table[i].activation_reply_fd=-1;
        table[i].lifetime_owner_fd=table[i].lifetime_observer_fd=-1;
        table[i].filed_fd=table[i].unix_fd=table[i].diag_fd=-1;
        lprs_cgroup_join(0);
    }
    table[1].credentials.euid=1000;
    assert(lprs_authorize(0,0,LPRS_OP_CGROUP,800)==-EPERM);
    lprs_cgroup_request_t r=cgroup_request(LPRS_CGROUP_MKDIR,0,0,"sessions");
    assert(lprs_cgroup_dispatch(801,&r)==-EACCES);
    assert(!lprs_cgroup_dispatch(800,&r));uint64_t parent=r.id;
    r=cgroup_request(LPRS_CGROUP_MKDIR,parent,0,"session-1.scope");
    assert(!lprs_cgroup_dispatch(800,&r));uint64_t child=r.id;
    r=cgroup_request(LPRS_CGROUP_RMDIR,parent,0,NULL);
    assert(lprs_cgroup_dispatch(800,&r)==-EBUSY);
    r=cgroup_request(LPRS_CGROUP_WRITE,child,LPRS_CGROUP_PROCS,"601\n");
    assert(lprs_cgroup_dispatch(801,&r)==-EACCES);
    assert(!lprs_cgroup_dispatch(800,&r));
    assert(table[1].cgroup_id==child && lprs_cgroup_find(parent)->live==1);
    uint64_t before=lprs_cgroup_find(parent)->sequence;
    r=cgroup_request(LPRS_CGROUP_WRITE,child,LPRS_CGROUP_PROCS,"600\n601\n");
    assert(lprs_cgroup_dispatch(800,&r)==-EINVAL && !table[0].cgroup_id);
    r=cgroup_request(LPRS_CGROUP_READ,child,LPRS_CGROUP_PROCS,NULL);r.length=sizeof(r.data);
    assert(!lprs_cgroup_dispatch(801,&r) && r.length==4 && !memcmp(r.data,"601\n",4));
    r=cgroup_request(LPRS_CGROUP_READ,child,LPRS_CGROUP_EVENTS,NULL);r.length=sizeof(r.data);
    assert(!lprs_cgroup_dispatch(801,&r) && !memcmp(r.data,"populated 1\n",12));
    r=cgroup_request(LPRS_CGROUP_RMDIR,child,0,NULL);assert(lprs_cgroup_dispatch(800,&r)==-EBUSY);
    lprs_fork_t fork={0};assert(!lprs_fork_begin(801,&fork));
    lprs_process_t *forked=lprs_find_by_token(fork.child_token);
    assert(forked && forked->cgroup_id==child && lprs_cgroup_find(child)->live==2);
    assert(!lprs_fork_cancel(fork.child_token));assert(lprs_cgroup_find(child)->live==1);
    /* Exit immediately clears populated; zombies retain identity until reap. */
    lprs_cgroup_live(lprs_cgroup_find(child),-1);table[1].exit_ready=1;
    assert(!lprs_cgroup_find(parent)->live && lprs_cgroup_find(parent)->sequence==before+1);
    r=cgroup_request(LPRS_CGROUP_WRITE,0,LPRS_CGROUP_PROCS,"601");
    assert(lprs_cgroup_dispatch(800,&r)==-ESRCH);
    r=cgroup_request(LPRS_CGROUP_RMDIR,child,0,NULL);assert(!lprs_cgroup_dispatch(800,&r));
    r=cgroup_request(LPRS_CGROUP_PATH,0,0,NULL);r.pid=601;r.length=sizeof(r.data);
    assert(!lprs_cgroup_dispatch(800,&r) && r.mode==1);
    assert(r.length==strlen("/sessions/session-1.scope") && !memcmp(r.data,"/sessions/session-1.scope",r.length));
    r=cgroup_request(LPRS_CGROUP_MKDIR,parent,0,"session-1.scope");
    assert(!lprs_cgroup_dispatch(800,&r) && r.id!=child);uint64_t replacement=r.id;
    r=cgroup_request(LPRS_CGROUP_STAT,child,0,NULL);assert(lprs_cgroup_dispatch(800,&r)==-ENODEV);
    lprs_process_reap(&table[1]);assert(!lprs_cgroup_find(child));
    r=cgroup_request(LPRS_CGROUP_WRITE,replacement,LPRS_CGROUP_SUBTREE_CONTROL,"+memory");
    assert(lprs_cgroup_dispatch(800,&r)==-ENOENT);
    r=cgroup_request(LPRS_CGROUP_READ,replacement,LPRS_CGROUP_CONTROLLERS,NULL);r.length=sizeof(r.data);
    assert(!lprs_cgroup_dispatch(800,&r) && !r.length);
    r=cgroup_request(LPRS_CGROUP_WRITE,replacement,LPRS_CGROUP_PROCS,"0");
    assert(!lprs_cgroup_dispatch(800,&r) && table[0].cgroup_id==replacement);
    r=cgroup_request(LPRS_CGROUP_WRITE,0,LPRS_CGROUP_PROCS,"0");
    assert(!lprs_cgroup_dispatch(800,&r) && !table[0].cgroup_id);
    assert(lprs_cgroup_find(parent)->sequence==before+3);
    r=cgroup_request(LPRS_CGROUP_RMDIR,replacement,0,NULL);assert(!lprs_cgroup_dispatch(800,&r));
    r=cgroup_request(LPRS_CGROUP_RMDIR,parent,0,NULL);assert(!lprs_cgroup_dispatch(800,&r));
    lprs_process_reap(&table[0]);assert(!lprs_cgroups);
    g_processes=NULL;g_process_count=g_process_capacity=0;
    puts("cgroup: hierarchy, permissions, process migration, fork/cancel, zombie/reap, stale IDs and recursive events PASS");
}
