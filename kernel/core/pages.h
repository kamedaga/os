#ifndef PACHA_PAGES_H
#define PACHA_PAGES_H
#include "factory.h"

#define PAGE_SIZE 4096u
#define BUDDY_ORDERS 32
#define NO_FRAME UINT32_MAX

enum frame_state { INTERIOR, FREE_BLOCK, RAW_BLOCK, KERNEL_BLOCK, SLAB_BLOCK, USER_PAGE };
struct frame {
    struct buddy *pool;
    enum frame_state state;
    uint32_t prev, next;
    unsigned order;
    bool emergency;
    struct charge charge;
    uint32_t refs, readers, writers, dma_pins;
    uint64_t generation;
    /* 縮小の準備中だけ使う。失敗した場合は未公開のコピーを辿って返す。 */
    struct frame *staged;
    struct memory_record *shares; /* このフレームを共有するPager側の記録。 */
    struct vm_entry *target;
    struct vm_write_alias *writable; /* 共有ページの書込みを許した葉だけを逆引きする。 */
};

struct buddy {
    struct buddy *next;
    unsigned char *base;
    uint64_t physical;
    struct frame *frames;
    uint32_t count, split;
    uint32_t head[2][BUDDY_ORDERS];
    uint32_t available[2];
};

/* 一つの連続した利用可能領域を管理する。先頭物理番地と直結写像はページ境界。
 * 管理配列は領域の外に置く。末尾のreserve枚は回収専用の別リストに置く。
 * 呼出側がこの領域の分割・結合を直列化する。 */
int buddy_init(struct buddy *, void *base, uint64_t physical, struct frame *,
               uint32_t count, uint32_t reserve);
/* 非連続の領域だけを追加する。公開前の単一CPUで連結し、以後は先頭を渡す。 */
int buddy_append(struct buddy *, struct buddy *, void *, uint64_t, struct frame *, uint32_t);
uint64_t buddy_pages(const struct buddy *);
void *buddy_direct(const struct buddy *, uint64_t);
int buddy_take(struct buddy *, unsigned order, bool recovery, struct frame **);
int buddy_return(struct buddy *, struct frame *, unsigned order);
void *frame_data(const struct buddy *, const struct frame *);
uint64_t frame_phys(const struct buddy *, const struct frame *);
struct frame *frame_at(const struct buddy *, const void *address);

struct slab {
    struct buddy *pool;
    struct slab_page *partial;
    size_t stride, pages;
};
int slab_init(struct slab *, struct buddy *, size_t bytes);
int slab_take(struct slab *, void **);
int slab_return(struct slab *, void *);

/* 課金は管理領域ではブロック全体、利用者の実データではページ単位。
 * 最後のFactory参照が消えたら親へ委譲分を返す。Factory本体の格納場所は
 * Phase 1の呼出側が所有し、親から切り離されるまで再利用しない。 */
void memory_refund(struct charge *);
int kernel_alloc(struct buddy *, struct factory *, size_t bytes, void **);
void kernel_free(struct buddy *, void *);
int page_new(struct buddy *, struct factory *, struct frame **);
int page_ref(struct frame *);
int page_drop(struct buddy *, struct frame *);

/* 固定記録はゼロ初期化し、解除までは同じ場所に置く。
 * 書込みを許可する前に上位層でCOWと変更追跡を確定する。 */
struct page_pin {
    struct frame *frame;
    uint64_t generation;
    bool write, dma;
    struct page_pin *identity;
};
int page_pin(struct frame *, bool write, struct page_pin *);
int page_pin_dma(struct frame *, bool write, struct page_pin *);
int page_unpin(struct buddy *, struct page_pin *);
bool page_pinned(const struct frame *);
bool page_cpu_pinned(const struct frame *);
void page_zero(void *, size_t bytes);
/* 前から複製するため両範囲は重ねない。呼出側で完了まで参照を保持する。 */
void page_copy(void *dest, const void *src, size_t bytes);
#endif
