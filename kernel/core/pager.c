#include "vm_internal.h"
#include "execution.h"

#ifdef __FRAMAC__
extern uint32_t __atomic_load_n(const uint32_t *, int);
#endif

int pager_create(struct pager *p, struct vm_pool *pool, struct factory *owner, uint32_t capacity)
{
    if (!capacity)
        return INVALID;
    *p = (struct pager){ .pool = pool, .owner = owner, .capacity = capacity };
    int error = charge_reserve(owner, (struct budget){sizeof *p, 0}, &p->body);
    if (error)
        return error;
    void *block = NULL;
    error = kernel_alloc(pool->ram, owner, sizeof(struct pager_request) * capacity, &block);
    if (!error)
        error = charge_commit(&p->body);
    if (error) {
        if (block)
            kernel_free(pool->ram, block);
        memory_refund(&p->body);
        return error;
    }
    p->requests = block;
    object_init(&p->object, OBJ_PAGER, owner);
    return OK;
}

struct pager_link *pager_for(struct shared_memory *m, uint64_t offset)
{
    for (struct pager_link *l = m->links; l; l = l->next_memory)
        if (l->start <= offset && offset < l->end)
            return l;
    return NULL;
}

int pager_attach(struct pager *p, const struct capability *cap, uint64_t offset, uint64_t bytes)
{
    if (!cap->object || cap->object->type != OBJ_MEMORY)
        return BAD_FD;
    if (!(cap->rights & R_PAGER))
        return DENIED;
    struct shared_memory *m = (struct shared_memory *)cap->object;
    if (!p->requests || p->pool != m->pool || !bytes || offset % PAGE_SIZE ||
        bytes % PAGE_SIZE || offset >= USER_END || bytes > USER_END - offset)
        return INVALID;
    struct pager_link *link = NULL;
    for (struct pager_link *l = m->links; l; l = l->next_memory) {
        if (l->end <= offset || l->start >= offset + bytes)
            continue;
        if (l->port || l->start != offset || l->end != offset + bytes)
            return BUSY;
        link = l;
    }
    /* 切詰め前に結んだ範囲へは元の長さで再接続できる。新規接続だけ現在長で制限する。 */
    if (!link && (offset >= m->size || bytes > rounded_size(m->size) - offset))
        return INVALID;
    for (struct memory_record *r = m->records; r; r = r->next)
        if (r->lent || r->page->shares)
            return BUSY;
    if (!link)
        for (struct memory_record *r = m->records; r; r = r->next)
            if (offset <= r->offset && r->offset < offset + bytes)
                return BUSY;
    int error = object_get(&m->object);
    if (error)
        return error;
    if (!link) {
        void *slot;
        error = vm_slot(&m->pool->links, m->object.owner, &slot);
        if (error) {
            object_put(&m->object);
            return error;
        }
        link = slot;
        link->start = offset;
        link->end = offset + bytes;
        link->memory = m;
        link->next_memory = m->links;
        m->links = link;
    }
    link->port = p;
    link->next_port = p->links;
    p->links = link;
    return OK;
}

static struct pager_request *find_request(struct pager *p, uint64_t id)
{
    for (uint32_t i = 0; i < p->capacity; ++i)
        if (p->requests[i].link && p->requests[i].id == id)
            return &p->requests[i];
    return NULL;
}

int pager_request_page(struct pager_link *link, uint64_t offset, uint64_t *id)
{
    struct pager *p = link->port;
    if (!p)
        return IO;
    struct pager_request *empty = NULL;
    for (uint32_t i = 0; i < p->capacity; ++i) {
        struct pager_request *r = &p->requests[i];
        if (r->link == link && r->offset == offset) {
            *id = r->id;
            return AGAIN;
        }
        if (!empty && !r->link)
            empty = r;
    }
    if (!empty)
        return LIMIT;
    int error = vm_issue_id(p->pool, id);
    if (error)
        return error;
    ++p->unread;
    *empty = (struct pager_request){ .link = link, .offset = offset, .id = *id };
    return AGAIN;
}

int pager_receive(struct pager *p, struct page_request *out)
{
    /* 受信待ちは別のシステムコールの完了時にも再検査される。
     * VM 編集区間で未受信の要求だけを数え、空なら全枠を調べない。 */
    if (!p->unread)
        return AGAIN;
    struct pager_request *first = NULL;
    for (uint32_t i = 0; i < p->capacity; ++i) {
        struct pager_request *r = &p->requests[i];
        if (r->link && !r->received && (!first || r->id < first->id))
            first = r;
    }
    if (!first)
        return AGAIN;
    --p->unread;
    first->received = true;
    *out = (struct page_request){first->id, first->offset, first->link->memory};
    return OK;
}

int pager_wait(struct pager *p, uint64_t id, struct pager_waiter *w, struct thread *th,
               uint64_t token)
{
    struct pager_request *r = find_request(p, id);
    if (!r)
        return AGAIN;
    if (w->thread || th->wait.token != token ||
        (th->wait.state != ARMING && th->wait.state != ARMED))
        return BUSY;
    *w = (struct pager_waiter){r->waiters, th, token, r, false};
    r->waiters = w;
    return OK;
}

/* 欠落ページの探索で一時展開した表は、AGAINを返す前に畳まれる。
 * その場合のoffsetは大きな領域の先頭なので、要求ページまでの差を加える。 */
static uint64_t fault_offset(const struct vm_entry *e, uint64_t address, uint64_t span)
{
    return vm_offset(e) + (page_base(address) & (span - 1));
}

int fault_wait(struct thread *th, uint64_t address, uint64_t id, struct pager_waiter *w)
{
    uint64_t span, token;
    struct vm_entry *e = vm_lookup(th->task->space, address, &span);
    if (!e->map || !e->map->memory)
        return FAULT;
    struct pager_link *link = pager_for(e->map->memory, fault_offset(e, address, span));
    if (!link || !link->port)
        return CLOSED;
    int error = wait_begin(th, UINT64_MAX, &token);
    if (error)
        return error;
    error = pager_wait(link->port, id, w, th, token);
    if (error) {
        wait_abort(th, token);
        return error;
    }
    w->direct = true;
    return wait_arm(th, token, false, 0);
}

bool fault_current(const struct pager_waiter *w, uint64_t address, unsigned access)
{
    /* 待機中に解除・置換された仮想アドレスを古い要求に縛らない。
     * 元のマッピングへのポインタは撤去と同時に失効するため保持しない。 */
    uint64_t span;
    struct vm_entry *e = vm_lookup(w->thread->task->space, address, &span);
    return e->map && e->map->memory == w->request->link->memory &&
           fault_offset(e, address, span) == w->request->offset &&
           (e->value & access) == access;
}

int pager_unwait(struct pager_waiter *w)
{
    if (!w->request)
        return CLOSED;
    struct pager_waiter **link = &w->request->waiters;
    while (*link && *link != w)
        link = &(*link)->next;
    if (!*link)
        return INVALID;
    *link = w->next;
    *w = (struct pager_waiter){0};
    return OK;
}

static void complete(struct pager_request *r, int result)
{
    /* 待機者の登録を外してから完了させる。期限が先なら古いトークンは勝てない。
     * 起床後のアクセスは空間を引き直す。応答に古い仮想アドレスを使わせない。 */
    struct pager *port = r->link->port;
    if (!r->received)
        --port->unread;
    while (r->waiters) {
        struct pager_waiter *w = r->waiters;
        r->waiters = w->next;
        w->request = NULL;
        w->next = NULL;
        if (w->direct) {
            struct thread *th = w->thread;
            uint64_t token = w->token;
            *w = (struct pager_waiter){0};
            wait_complete(th, token, result);
            continue;
        }
        wait_complete(w->thread, w->token, result);
        /* 期限が先に成立していても待機者の参照は返す必要がある。
         * 排他を離れてから実行キューを操作できるよう、登録自体を完了列へ移す。 */
        if (port->last_completed)
            port->last_completed->next = w;
        else
            port->completed = w;
        port->last_completed = w;
    }
    *r = (struct pager_request){0};
}

int pager_take_completion(struct pager *p, struct thread **thread, uint64_t *token)
{
    struct pager_waiter *w = p->completed;
    if (!w)
        return AGAIN;
    p->completed = w->next;
    if (!p->completed)
        p->last_completed = NULL;
    *thread = w->thread;
    *token = w->token;
    *w = (struct pager_waiter){0};
    return OK;
}

int pager_fail(struct pager *p, uint64_t id, int error)
{
    if (error != IO && error != NO_MEMORY && error != CANCELLED)
        return INVALID;
    struct pager_request *r = find_request(p, id);
    if (!r || !r->received)
        return CANCELLED;
    complete(r, error);
    return OK;
}

int pager_supply(struct pager *p, uint64_t id, struct frame *page)
{
    struct pager_request *r = find_request(p, id);
    if (!r || !r->received)
        return CANCELLED;
    if (page->pool != p->pool->ram || page->state != USER_PAGE ||
        page->refs != 1 || page_pinned(page))
        return BUSY;
    struct shared_memory *m = r->link->memory;
    struct memory_record *record;
    int error = memory_install(m, r->offset, page, &record);
    if (error)
        return error;
    /* ファイル末尾より後ろに供給バッファの値を漏らさない。 */
    uint64_t valid = m->size - r->offset;
    if (valid < PAGE_SIZE) {
        unsigned char *data = frame_data(p->pool->ram, page);
        page_zero(data + valid, PAGE_SIZE - valid);
    }
    complete(r, OK);
    return OK;
}

static int supply_page(struct shared_memory *dst, uint64_t target,
                       struct shared_memory *src, uint64_t offset, bool share)
{
    struct vm_pool *pool = dst->pool;
    if (offset % PAGE_SIZE ||
        offset >= src->size || src->size - offset < PAGE_SIZE)
        return INVALID;
    struct memory_record *r = memory_find(src, offset);
    if (!r)
        return FAULT;
    /* 端数のある共有先では元ページの末尾を消すことも公開することもできない。 */
    if (target >= dst->size || (share && dst->size - target < PAGE_SIZE))
        return INVALID;
    /* DMAは元の物理ページを固定する。共有なら元の参照とCPU写像を維持できるが、
     * 排他的な貸出や、CPUが参照中のページの再保護はできない。 */
    if (src->links || r->lent || r->origin ||
        (share ? page_cpu_pinned(r->page) : (r->page->shares || page_pinned(r->page))))
        return BUSY;
    /* DMA書込みはCPUの保護で捕捉できない。最初から変更済みとし、
     * 最後のwriterが離れた後のwritebackで全別名を再保護する。 */
    bool dirty = share && r->page->writers;
    int error = OK;
    if (!share)
        error = vm_aliases(src, offset, offset + PAGE_SIZE, DISCARD);
    else if (!dirty)
        error = vm_reprotect(r->page);
    if (error)
        return error;
    error = object_get(&src->object);
    if (error)
        return error;
    error = page_ref(r->page);
    if (error) {
        memory_put(src);
        return error;
    }
    struct memory_record *record;
    error = memory_install(dst, target, r->page, &record);
    if (error) {
        page_drop(pool->ram, r->page);
        memory_put(src);
        return error;
    }
    if (share) {
        record->dirty = dirty;
        record->destination = dst;
        record->next_share = r->page->shares;
        r->page->shares = record;
    } else {
        r->lent = true;
    }
    record->origin = src;
    record->origin_offset = offset;
    uint64_t valid = dst->size - target;
    if (valid < PAGE_SIZE) {
        unsigned char *data = frame_data(pool->ram, r->page);
        page_zero(data + valid, PAGE_SIZE - valid);
    }
    return OK;
}

/* 別の待機者を取り残さないよう、未受信の要求も含めて最も近い位置で止める。 */
static uint64_t supply_end(struct pager *p, const struct pager_request *request)
{
    uint64_t end = request->link->end;
    for (uint32_t i = 0; i < p->capacity; ++i) {
        const struct pager_request *other = &p->requests[i];
        if (other->link == request->link && other->offset > request->offset &&
            other->offset < end)
            end = other->offset;
    }
    return end;
}

static int supply_pages(struct pager *p, uint64_t id, const struct capability *cap,
                        const uint64_t *offsets, size_t count, bool share)
{
    if (!cap->object || cap->object->type != OBJ_MEMORY)
        return BAD_FD;
    /* 貸出先で内容が変わるので、読取り専用FDからの貸出は許可しない。 */
    const uint64_t need = R_SHARE | R_READ | R_WRITE;
    if ((cap->rights & need) != need)
        return DENIED;
    struct pager_request *request = find_request(p, id);
    if (!request || !request->received)
        return CANCELLED;
    struct shared_memory *src = (struct shared_memory *)cap->object;
    struct shared_memory *dst = request->link->memory;
    if (src->pool != p->pool || src == dst || request->offset >= request->link->end)
        return INVALID;

    uint64_t target = request->offset;
    uint64_t end = count > 1 ? supply_end(p, request) : request->link->end;
    size_t done = 0;

    /* 先頭で失敗した場合だけ要求を保持する。後続の失敗で既に公開した
     * ページを取り消すと、供給元が解放できる範囲を判断できなくなる。 */
    while (done < count && target < end) {
        if (done && memory_find(dst, target))
            break;
        int error = supply_page(dst, target, src, offsets[done], share);
        if (error && !done)
            return error;
        if (error)
            break;
        ++done;
        target += PAGE_SIZE;
    }
    complete(request, OK);
    return (int)done;
}

int pager_share_batch(struct pager *p, uint64_t id, const struct capability *cap,
                      const uint64_t *offsets, size_t count)
{
    if (!count || count > PACHA_BATCH)
        return INVALID;
    return supply_pages(p, id, cap, offsets, count, true);
}

int pager_supply_fd(struct pager *p, uint64_t id, const struct capability *cap,
                    uint64_t offset, bool share)
{
    int result = supply_pages(p, id, cap, &offset, 1, share);
    return result == 1 ? OK : result;
}

int pager_release(struct pager *p, const struct capability *cap)
{
    if (!cap || cap->object->type != OBJ_MEMORY)
        return BAD_FD;
    if ((cap->rights & (R_PAGER | R_RESIZE)) != (R_PAGER | R_RESIZE))
        return DENIED;
    struct shared_memory *m = (struct shared_memory *)cap->object;
    struct pager_link *l = m->links;
    if (!l || l->port != p || l->start || l->end < m->size || l->next_memory)
        return INVALID;
    /* 編集排他内で検査する。呼出元FDと接続の2参照以外は、転送途中や
     * fork中も含めて使用中。既に長さ0なら全写像が失効している。 */
    if (m->size && __atomic_load_n(&m->object.refs, __ATOMIC_ACQUIRE) != 2)
        return BUSY;
    int error = memory_resize(m, 0);
    return error ? error : pager_detach(p, m, 0);
}

void pager_cancel_range(struct shared_memory *m, uint64_t start, uint64_t end, bool retry)
{
    for (struct pager_link *l = m->links; l; l = l->next_memory) {
        if (!l->port)
            continue;
        for (uint32_t i = 0; i < l->port->capacity; ++i) {
            struct pager_request *r = &l->port->requests[i];
            if (r->link == l && start <= r->offset && r->offset < end)
                /* discard後も有効な番地では新しい要求を作らせる。 */
                complete(r, retry ? OK : CANCELLED);
        }
    }
}

int pager_detach(struct pager *p, struct shared_memory *m, uint64_t offset)
{
    struct pager_link *l = pager_for(m, offset);
    if (!l || l->port != p || l->start != offset)
        return INVALID;
    pager_cancel_range(m, l->start, l->end, false);
    for (struct memory_record *r = m->records; r; r = r->next) {
        if (l->start <= r->offset && r->offset < l->end && r->writeback) {
            r->writeback = 0;
            r->dirty = true;
        }
    }
    struct pager_link **link = &p->links;
    while (*link != l)
        link = &(*link)->next_port;
    *link = l->next_port;
    /* 切断後に未供給ページを匿名ゼロページとして公開しない。範囲だけは残す。 */
    l->port = NULL;
    l->next_port = NULL;
    memory_put(m);
    return OK;
}

int pager_reap(struct pager *p)
{
    if (!object_dead(&p->object) || !p->requests)
        return BUSY;
    while (p->links)
        pager_detach(p, p->links->memory, p->links->start);
    if (p->completed)
        return BUSY;
    kernel_free(p->pool->ram, p->requests);
    memory_refund(&p->body);
    *p = (struct pager){0};
    return OK;
}

int pager_writeback_begin(struct pager *p, struct shared_memory *m, uint64_t offset,
                          uint64_t bytes, struct write_page *out, uint32_t capacity,
                          uint32_t *count, uint64_t *id)
{
    struct pager_link *l = pager_for(m, offset);
    if (!l || l->port != p)
        return DENIED;
    if (!bytes || offset % PAGE_SIZE || bytes % PAGE_SIZE || bytes > l->end - offset)
        return INVALID;
    uint64_t end = offset + bytes;
    uint32_t n = 0;
    for (struct memory_record *r = m->records; r && r->offset < end; r = r->next) {
        if (r->offset < offset)
            continue;
        if (r->writeback || r->page->writers)
            return BUSY;
        if (r->dirty && ++n > capacity)
            return LIMIT;
    }
    if (!n)
        return AGAIN;
    if (!out)
        return INVALID;
    /* 途中で退避待ちになっても dirty は全件維持する。先に保護したページは
     * 次の書込みで再び fault し、再試行時に同じ一覧へ登録される。 */
    for (struct memory_record *r = m->records; r && r->offset < end; r = r->next) {
        if (r->offset < offset || !r->dirty)
            continue;
        int error = vm_reprotect(r->page);
        if (error)
            return error;
    }
    int error = vm_issue_id(p->pool, id);
    if (error)
        return error;
    *count = 0;
    for (struct memory_record *r = m->records; r && r->offset < end; r = r->next) {
        if (r->offset < offset || !r->dirty)
            continue;
        struct write_page *page = &out[(*count)++];
        page->offset = r->offset;
        /* 論理末尾より後ろの書込みを永続化の対象に含めない。 */
        size_t length = m->size - r->offset;
        if (length > PAGE_SIZE)
            length = PAGE_SIZE;
        page_copy(page->data, frame_data(p->pool->ram, r->page), length);
        page_zero(page->data + length, PAGE_SIZE - length);
        r->writeback = *id;
        r->dirty = false;
    }
    return OK;
}

/*@ assigns \nothing;
    ensures \result != 0 <==> changed != 0 || success == 0;
*/
static bool still_dirty(bool changed, bool success)
{
    return changed || !success;
}

int pager_writeback_end(struct pager *p, uint64_t id, bool success)
{
    if (!id)
        return INVALID;
    for (struct pager_link *l = p->links; l; l = l->next_port) {
        bool found = false;
        for (struct memory_record *r = l->memory->records; r; r = r->next) {
            if (l->start <= r->offset && r->offset < l->end && r->writeback == id) {
                r->writeback = 0;
                r->dirty = still_dirty(r->dirty, success);
                found = true;
            }
        }
        if (found)
            return OK;
    }
    return CANCELLED;
}
