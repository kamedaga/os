#ifndef PACHA_USER_COPY_H
#define PACHA_USER_COPY_H
#include "memory.h"

/* 固定記録は返却まで移動しない。先頭がページ境界を外れる場合にもう1枚必要。 */
#define COPY_PAGES (PACHA_IO_BYTES / PAGE_SIZE + 1)
struct user_span {
    struct page_pin pins[COPY_PAGES];
    size_t offset, size;
    unsigned count;
};
int user_pin(struct address_space *, uint64_t address, uint64_t bytes, bool write, struct user_span *);
void user_unpin(struct user_span *);
void user_write(const struct user_span *, const void *data, size_t bytes);
int user_read(struct address_space *, uint64_t address, void *data, size_t bytes);
#endif
