#include "user_copy.h"

/*@ assigns \nothing;
    ensures \result != 0 <==> (4096 <= address && address < 140737488355328 &&
        0 < bytes && bytes <= 65536 && address + bytes <= 140737488355328);
    ensures \result != 0 ==>
        (address + bytes - 1) / PAGE_SIZE - address / PAGE_SIZE < COPY_PAGES;
*/
static bool user_range(uint64_t address, uint64_t bytes)
{
    return address >= PAGE_SIZE && address < USER_END && bytes && bytes <= PACHA_IO_BYTES &&
           bytes <= USER_END - address;
}

void user_unpin(struct user_span *s)
{
    while (s->count) {
        struct page_pin *pin = &s->pins[--s->count];
        if (page_unpin(pin->frame->pool, pin))
            __builtin_trap();
    }
    s->size = 0;
}

int user_pin(struct address_space *space, uint64_t address, uint64_t bytes, bool write,
             struct user_span *s)
{
    if (s->count)
        return BUSY;
    if (!space || !user_range(address, bytes))
        return FAULT;
    s->offset = address % PAGE_SIZE;
    s->size = bytes;
    /* 出力の途中で初めてCOWや書込み禁止に遭遇すると、消費済みの結果が失われる。
     * 全ページを先に解決し、失敗時はこの呼出しの固定だけを返す。 */
    for (uint64_t va = address - s->offset; va < address + bytes; va += PAGE_SIZE) {
        uint64_t request;
        int error = space_fault(space, va, write ? VM_WRITE : VM_READ, &request);
        if (!error)
            error = space_pin(space, va, write, &s->pins[s->count]);
        if (error) {
            user_unpin(s);
            return error == QUOTA || error == NO_MEMORY || error == AGAIN ? error : FAULT;
        }
        ++s->count;
    }
    return OK;
}

static void copy_span(const struct user_span *s, void *buffer, size_t bytes, bool write)
{
    if (bytes > s->size)
        __builtin_trap();
    unsigned char *p = buffer;
    size_t offset = s->offset;
    for (unsigned i = 0; bytes; ++i) {
        const struct page_pin *pin = &s->pins[i];
        if (write && !pin->write)
            __builtin_trap();
        unsigned char *page = frame_data(pin->frame->pool, pin->frame);
        size_t n = PAGE_SIZE - offset;
        if (n > bytes)
            n = bytes;
        if (write)
            page_copy(page + offset, p, n);
        else
            page_copy(p, page + offset, n);
        p += n;
        bytes -= n;
        offset = 0;
    }
}

void user_write(const struct user_span *s, const void *data, size_t bytes)
{
    copy_span(s, (void *)data, bytes, true);
}

int user_read(struct address_space *space, uint64_t address, void *data, size_t bytes)
{
    struct user_span span = {0};
    int error = user_pin(space, address, bytes, false, &span);
    if (!error) {
        copy_span(&span, data, bytes, false);
        user_unpin(&span);
    }
    return error;
}
