#ifndef PACHA_VM_INTERNAL_H
#define PACHA_VM_INTERNAL_H
#include "memory.h"

/* CPUにはhardwareの1ページだけを渡す。補助情報は同じ添字で引く。
 * オフセットは4 KiB単位で整列するので、下位ビットに論理属性を置ける。 */
#define OFFSET_MASK (~UINT64_C(4095))
enum vm_bits { ACCESS_BITS = 7, BRANCH = 8, DETACHED = 16, COW = 32, WRITABLE = 64, MMIO_LEAF = 128,
               KEY_SHIFT = 8, KEY_BITS = 15 << KEY_SHIFT };

struct vm_mapping {
    struct charge charge;
    struct vm_mapping *next;
    struct shared_memory *memory;
    struct device *mmio;
    uint64_t id, refs, address, length;
    unsigned ceiling;
    bool private;
};
struct vm_entry {
    union {
        struct vm_table *child;
        struct vm_mapping *map;
    };
    struct frame *page;
    uint64_t value;
};
/* 24バイトの項目をページ境界で分断しない。各ページに170項目、
 * 残る2項目を管理部に置けば、空きが断片化しても1ページずつ確保できる。 */
enum {
    VM_SLOTS = 512,
    VM_PER_PAGE = PAGE_SIZE / sizeof(struct vm_entry),
    VM_BLOCKS = VM_SLOTS / VM_PER_PAGE,
};
struct vm_table {
    struct charge charge;
    uint64_t *hardware;
    struct vm_entry *blocks[VM_BLOCKS];
    struct vm_entry tail[VM_SLOTS % VM_PER_PAGE];
    /* 最上位では退避中も含むユーザー領域の枝。最下位では未実体化や
     * PROT_NONE も含む論理写像。中間の表では使用しない。 */
    uint64_t mapped[VM_SLOTS / 64];
};
_Static_assert(VM_SLOTS * sizeof(uint64_t) == PAGE_SIZE, "Invalid hardware table size");

/*@ requires \valid_read(table) && i < VM_SLOTS;
    requires \forall integer j; 0 <= j < VM_BLOCKS ==>
        \valid(table->blocks[j] + (0 .. VM_PER_PAGE - 1));
    assigns \result \from table, i, table->blocks[0..VM_BLOCKS-1];
    ensures i < VM_PER_PAGE * VM_BLOCKS ==>
        \result == table->blocks[i / VM_PER_PAGE] + (i % VM_PER_PAGE);
    ensures i >= VM_PER_PAGE * VM_BLOCKS ==>
        \result == table->tail + (i - VM_PER_PAGE * VM_BLOCKS);
*/
struct vm_entry *vm_at(struct vm_table *table, unsigned i);

struct vm_write_alias {
    struct charge charge;
    struct vm_write_alias *next;
    struct address_space *space;
    struct vm_table *table;
    unsigned index;
};

struct memory_record {
    struct charge charge;
    struct memory_record *next, *next_block;
    struct frame *page;
    uint64_t offset, writeback;
    bool dirty, lent;
    struct shared_memory *origin;
    uint64_t origin_offset;
    struct shared_memory *destination;
    struct memory_record *next_share;
};

struct pager_link {
    struct charge charge;
    uint64_t cookie;
    struct pager *port;
    struct shared_memory *memory;
    struct pager_link *next_memory, *next_port;
    uint64_t start, end;
};

struct pager_request {
    struct pager_link *link;
    struct pager_waiter *waiters;
    uint64_t offset, id;
    bool received;
};

static inline uint64_t vm_offset(const struct vm_entry *e)
{
    return e->value & OFFSET_MASK;
}

static inline uint64_t page_base(uint64_t va)
{
    return va & OFFSET_MASK;
}

static inline uint64_t rounded_size(uint64_t bytes)
{
    return page_base(bytes + PAGE_SIZE - 1);
}

void vm_finish_edit(struct address_space *s);
int vm_table_new(struct address_space *s, struct vm_table **out);
struct vm_entry *vm_lookup(const struct address_space *s, uint64_t va, uint64_t *span);
unsigned vm_slots(unsigned level);
unsigned vm_index_at(uint64_t va, unsigned level);
void vm_collapse(struct address_space *s, struct vm_entry *e, unsigned level);
int vm_split(struct address_space *s, struct vm_entry *e, unsigned level);
void vm_publish(struct address_space *s, struct vm_table *table, unsigned i);
void vm_clear_entry(struct address_space *s, struct vm_entry *e);
/* 置換・撤去で空間外の資源も回収し得る時だけ、呼出側の回収要求を立てる。 */
int vm_map(struct address_space *, const struct vm_region *, uint32_t count,
           uint64_t *addresses, bool *collect);
int vm_unmap(struct address_space *, uint64_t va, uint64_t bytes, bool *collect);
int vm_freeze(struct address_space *);
int vm_issue_id(struct vm_pool *, uint64_t *id);
int vm_slot(struct slab *, struct factory *, void **out);
void vm_unslot(struct slab *, void *slot);
struct memory_record *memory_find(struct shared_memory *, uint64_t offset);
int memory_install(struct shared_memory *, uint64_t offset, struct frame *, struct memory_record **);
int memory_fault(struct shared_memory *, uint64_t offset, struct memory_record **, uint64_t *id);
/* 最後の参照を返し、管理ノードを回収できるようになった時だけ true。 */
bool memory_put(struct shared_memory *);
struct pager_link *pager_for(struct shared_memory *, uint64_t offset);
int pager_request_page(struct pager_link *, uint64_t offset, uint64_t *id);
void pager_cancel_range(struct shared_memory *, uint64_t start, uint64_t end, bool retry);

/* 共有元の更新は、別名の書込禁止または撤去を全空間で完了してから確定する。 */
enum alias_op { TRUNCATE, DISCARD };
int vm_allow_write(struct address_space *, struct vm_table *, unsigned index);
void vm_forget_write(struct vm_entry *);
void vm_move_write(struct vm_entry *, struct vm_table *, unsigned index);
int vm_reprotect(struct frame *);
int vm_aliases(struct shared_memory *, uint64_t start, uint64_t end, enum alias_op);
#endif
