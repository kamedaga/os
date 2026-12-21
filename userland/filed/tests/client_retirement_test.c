/* SPDX-License-Identifier: MIT */
#include "../src/dispatch/management.c"
#include "no_audio_control.h"
#include <assert.h>
#include <stdio.h>

static filed_runtime_t runtime;
static struct filed_client *retiring;
static unsigned controls, duplicates, begins, drains, closes[100];
static int remote_revoked, lost_control, lost_begin, failed_close, drain_error;
static int acked[2], begun[2];

int filed_storage_owner_control_call(struct filed_storage_owner *owner,
    const uint8_t *input, size_t size, uint8_t *output, size_t capacity, size_t *used)
{
    kb2_fs_request_t request;
    assert(owner==(void *)1234 && !kb2_fs_request_decode(input,size,size,&request));
    if (request.opcode==KB2_FILESYSTEM_OP_TRANSFER_DUP) {
        /* Another client's fork: it must not wait behind A's pending drain. */
        assert(request.client==10 && request.second_handle==11);
        ++duplicates;
    } else {
        assert(request.opcode==KB2_FILESYSTEM_OP_CLIENT_UNREGISTER && request.client==9);
        assert(retiring->retiring && !retiring->revoked && !runtime.actor);
        ++controls;
        remote_revoked=1;
        if (lost_control) return -EIO; /* The operation happened, but its ACK was lost. */
    }
    kb2_fs_response_t response={.opcode=request.opcode,.generation=request.generation,
        .sequence=request.sequence,.handle=request.opcode==KB2_FILESYSTEM_OP_TRANSFER_DUP ? 55 : 0};
    assert(!kb2_fs_response_encode(output,capacity,&response));
    *used=KB2_FILESYSTEM_RESPONSE_SIZE;
    return 0;
}

int filed_storage_owner_client_release_begin(struct filed_storage_owner *owner,uint64_t id)
{
    assert(owner==(void *)1234 && (id==101 || id==102) && !begun[id-101]);
    assert(remote_revoked && retiring->revoked && retiring->retiring);
    /* Every queue sharing the revoked identity is told before any drains. */
    assert(runtime.sessions && !closes[90] && !closes[92]);
    begun[id-101]=1;
    ++begins;
    return lost_begin==(int)begins ? -EIO : 0;
}

int filed_storage_owner_client_release_poll(struct filed_storage_owner *owner,uint64_t id)
{
    assert(owner==(void *)1234 && (id==101 || id==102) && begun[id-101]);
    return acked[id-101];
}

int filed_storage_owner_receive_pending(struct filed_storage_owner *owner)
{
    assert(owner==(void *)1234);
    ++drains;
    return drain_error;
}

pacha_fd_t filed_storage_owner_event_fd(const struct filed_storage_owner *owner)
{ (void)owner; abort(); }

int pacha_fd_close(pacha_fd_t fd)
{
    assert(fd==60 || (fd>=90 && fd<=93));
    assert(retiring->revoked);
    /* A queue's backing is ours to drop only after its RELEASED. */
    if (fd==60) assert(!runtime.sessions && acked[0] && acked[1]);
    else assert(acked[(fd-90)/2]);
    ++closes[fd];
    return failed_close==fd ? -EBUSY : 0;
}

static void setup(void)
{
    controls=duplicates=begins=drains=0;
    remote_revoked=lost_control=lost_begin=failed_close=drain_error=0;
    acked[0]=acked[1]=begun[0]=begun[1]=0;
    memset(closes,0,sizeof(closes));
    retiring=calloc(1,sizeof(*retiring));
    struct filed_client *other=calloc(1,sizeof(*other));
    assert(retiring && other);
    *other=(struct filed_client){.id=10,.fd=61,.credential_generation=3};
    *retiring=(struct filed_client){.next=other,.id=9,.credential_generation=7,.fd=60};
    runtime=(filed_runtime_t){.clients=retiring,.actor=retiring,
        .storage=(void *)1234,.storage_generation=77};
    struct filed_session **tail=&runtime.sessions;
    for (unsigned i=0;i<2;++i) {
        struct filed_session *s=calloc(1,sizeof(*s));
        assert(s);
        *s=(struct filed_session){.client=retiring,.config={.generation=77,.channel_id=101+i},
            .vmo_fd=90+2*(int)i,.doorbell_fd=91+2*(int)i,.attached=1};
        *tail=s;tail=&s->next;
    }
}

static void dispose_stopped_fixture(void)
{
    /* No real mappings/capabilities exist here. This disposal represents the
     * stopped sandbox only, not permission to free uncertain live inventory. */
    while (runtime.sessions) {
        struct filed_session *s=runtime.sessions;
        runtime.sessions=s->next;free(s);
    }
    while (runtime.clients) {
        struct filed_client *c=runtime.clients;
        runtime.clients=c->next;free(c);
    }
}

static void other_client_duplicates(void)
{
    kb2_fs_request_t r={.opcode=KB2_FILESYSTEM_OP_TRANSFER_DUP,.client=10,
        .second_handle=11,.handle=5,.credential_generation=3};
    kb2_fs_response_t response;
    unsigned before=duplicates;
    assert(!filed_owner_control(&runtime,&r,NULL,KB2_FILESYSTEM_REQUEST_SIZE,&response));
    assert(response.handle==55 && duplicates==before+1);
}

int main(void)
{
    /* Release starts and returns while storage still drains A's queues. */
    setup();
    assert(!filed_client_release(&runtime,retiring));
    assert(controls==1 && begins==2 && !runtime.actor && runtime.storage_generation==77);
    assert(runtime.clients==retiring && retiring->releasing && runtime.releasing_clients==1);
    assert(runtime.sessions && !closes[90] && !closes[91] && !closes[92] && !closes[60]);
    /* Held ACK: B's TRANSFER_DUP and a further reap pass both complete. */
    other_client_duplicates();
    assert(!filed_clients_reap(&runtime) && drains==1 && runtime.clients==retiring);
    /* A repeated UNREGISTER/HANGUP never resends an observed operation. */
    assert(!filed_client_release(&runtime,retiring) && controls==1 && begins==2);
    /* One queue's ACK frees exactly that queue's backing. */
    acked[1]=1;
    assert(!filed_clients_reap(&runtime) && runtime.clients==retiring);
    assert(closes[92]==1 && closes[93]==1 && !closes[90] && !closes[60]);
    assert(runtime.sessions && !runtime.sessions->next &&
        runtime.sessions->config.channel_id==101);
    other_client_duplicates();
    acked[0]=1;
    assert(!filed_clients_reap(&runtime));
    assert(runtime.clients->id==10 && !runtime.clients->retiring && !runtime.sessions);
    assert(!runtime.releasing_clients && closes[90]==1 && closes[91]==1 && closes[60]==1);
    /* Nothing is pending: reaping no longer touches the management channel. */
    unsigned before=drains;
    assert(!filed_clients_reap(&runtime) && drains==before);
    dispose_stopped_fixture();

    /* ACKs that arrived before the release returned are completed at once. */
    setup();
    acked[0]=acked[1]=1;
    assert(!filed_client_release(&runtime,retiring));
    assert(runtime.clients->id==10 && !runtime.sessions && !runtime.releasing_clients);
    assert(closes[60]==1 && closes[90]==1 && closes[93]==1);
    dispose_stopped_fixture();

    for (unsigned failure=0;failure<7;++failure) {
        setup();
        if (!failure) lost_control=1;
        else if (failure<=2) lost_begin=(int)failure;
        else if (failure==3) drain_error=-EPROTO;
        else failed_close=failure==4 ? 90 : failure==5 ? 91 : 60;
        int status=filed_client_release(&runtime,retiring);
        if (failure>=3) {
            assert(!status && runtime.storage_generation==77);
            acked[0]=acked[1]=1;
            status=filed_clients_reap(&runtime);
        }
        assert(status==(failure<=3 ? (failure==3 ? -EPROTO : -EIO) : -EBUSY));
        assert(runtime.clients==retiring && retiring->retiring && retiring->fd==60);
        assert(!runtime.actor && !runtime.storage_generation && controls==1);
        assert(retiring->revoked==!!failure);
        if (!failure) assert(!begins && !closes[90] && !closes[60]);
        else if (failure<=2) {
            assert(begins==(unsigned)failure && !retiring->releasing);
            assert(runtime.sessions && !closes[90] && !closes[60]);
        } else if (failure==3) {
            assert(runtime.sessions && !closes[90] && !closes[92] && !closes[60]);
        } else if (failure<=5) {
            assert(runtime.sessions && runtime.sessions->remote_released);
            assert(runtime.sessions->vmo_fd==(failure==4 ? 90 : -1));
            assert(runtime.sessions->doorbell_fd==91 && !closes[60]);
        } else assert(!runtime.sessions && closes[60]==1);
        unsigned before_begins=begins, before_drains=drains;
        /* Never repeat an ambiguous operation in a retired generation. */
        assert(filed_client_release(&runtime,retiring)==-EIO);
        assert(filed_clients_reap(&runtime)==(retiring->releasing ? -EIO : 0));
        assert(begins==before_begins && drains==before_drains && controls==1);
        dispose_stopped_fixture();
    }
    puts("filed client retirement: revoke-all-before-drain / held ACK keeps serving / per-queue ACK / lost ACK / partial CLOSE inventory PASS");
    return 0;
}
