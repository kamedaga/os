#define _GNU_SOURCE
#include "descriptors.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/shm.h"
#include <pacha/channel.h>
#include <string.h>
#include <sys/shm.h>

static int request(struct shm_query q, struct shm_answer *answer, int *memory)
{
    q.op = LPRS_SHM;
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof *answer, memory ? 1 : 0, PACHA_FOREVER};
    int rc = ipc_call(job_port(), &msg, limit, &box);
    if (rc || box.delivery.message.size != sizeof *answer) rc = -EIO;
    else {
        memcpy(answer, box.delivery.message.data, sizeof *answer);
        rc = answer->result;
        if (!rc && memory) {
            if (box.delivery.message.count != 1) rc = -EPROTO;
            else *memory = ipc_detach(&box, 0);
        }
    }
    ipc_release(&box);
    return rc;
}

void shm_release(int id)
{
    struct shm_answer reply;
    request((struct shm_query){.operation = LPRS_SHM_DETACH, .id_or_key = id}, &reply, NULL);
}

static long attach_segment(int id, uintptr_t addr, unsigned flags)
{
    if (flags & ~(SHM_RDONLY | SHM_RND | SHM_REMAP)) return -EINVAL;
    if (flags & SHM_RND) addr &= -4096UL;
    if (addr % 4096 || (!addr && (flags & SHM_REMAP))) return -EINVAL;
    if (reserve_handles(1)) return -EMFILE;
    struct shm_query q = {.operation = LPRS_SHM_ATTACH, .id_or_key = id, .flags = flags & SHM_RDONLY};
    struct shm_answer reply;
    int memory;
    int rc = request(q, &reply, &memory);
    if (rc) return rc;
    long base = shm_map(id, memory, addr, reply.stat.size, flags);
    pacha_sys_fd_close(memory);
    if (base < 0) shm_release(id);
    return base;
}

long shm_call(registers *r)
{
    struct shm_query q = {.id_or_key = r->rdi};
    struct shm_answer reply;
    if (r->rax == SYS_shmat) return attach_segment(r->rdi, r->rsi, r->rdx);
    if (r->rax == SYS_shmdt) return shm_detach(r->rdi);
    if (r->rax == SYS_shmget) {
        q.operation = LPRS_SHM_GET;
        q.size = r->rsi;
        q.flags = r->rdx;
        return request(q, &reply, NULL);
    }
    struct shmid_ds *ds = (void *)r->rdx;
    switch (r->rsi) {
    case IPC_RMID: q.operation = LPRS_SHM_REMOVE; break;
    case IPC_STAT:
        if (!ds) return -EFAULT;
        q.operation = LPRS_SHM_STAT;
        break;
    case IPC_SET:
        if (!ds) return -EFAULT;
        q.operation = LPRS_SHM_SET;
        q.uid = ds->shm_perm.uid;
        q.gid = ds->shm_perm.gid;
        q.mode = ds->shm_perm.mode;
        break;
    default: return -EINVAL;
    }
    int rc = request(q, &reply, NULL);
    if (rc || q.operation != LPRS_SHM_STAT) return rc;
    lprs_shm_stat_t *s = &reply.stat;
    *ds = (struct shmid_ds){
        .shm_perm = {.key = s->key, .uid = s->uid, .gid = s->gid, .mode = s->mode,
                     .cuid = s->cuid, .cgid = s->cgid},
        .shm_segsz = s->size, .shm_nattch = s->nattch, .shm_atime = s->atime,
        .shm_dtime = s->dtime, .shm_ctime = s->ctime, .shm_cpid = s->cpid, .shm_lpid = s->lpid
    };
    return 0;
}
