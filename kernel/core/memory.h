#ifndef PACHA_MEMORY_H
#define PACHA_MEMORY_H
#include "paging.h"
#include "fd.h"

struct vm_pool {
    const uint64_t *kernel_root; /* 起動後は共通の上位写像を保持する。 */
    struct buddy *ram;
    struct slab tables, mappings, records, links, write_aliases;
    struct address_space *spaces;
    uint64_t next_id;
};

struct address_space {
    struct vm_pool *pool;
    struct factory *owner;
    struct vm_table *root;
    struct task *task;
    struct tlb_cpu *cpus;
    uint32_t cpu_count, draining;
    uint64_t epoch;
    bool frozen;
    struct address_space *next;
};

struct shared_memory {
    struct object object;
    struct charge body;
    struct vm_pool *pool;
    uint64_t size, dma_alignment;
    /* VM 編集権の下で、この Memory を保持する vm_mapping を数える。
     * fork や範囲分割で同じ写像を共有しても最後の参照まで 1 件とする。 */
    uint32_t mappings;
    /* 上限に書込みを含む共有写像。保護を戻せる間は読取り専用でも数える。 */
    uint32_t write_mappings;
    struct memory_record *records, *blocks;
    /* 連続した供給や参照では、直前に挿入・取得した位置から探索を再開する。 */
    struct memory_record *cursor;
    struct pager_link *links;
};

enum placement { VM_FIXED, VM_REPLACE, VM_HINT };
struct vm_region {
    uint64_t address, length, offset;
    unsigned protection, ceiling;
    enum placement placement;
    bool private;
    /* 匿名の私有写像はNULL。他は検査中に保持したFDの権限を使う。 */
    const struct capability *source;
};

struct vm_info {
    uint64_t start, end, offset, id;
    unsigned protection, ceiling;
    bool private, resident, detached;
    unsigned key;
};

/* 同じ物理プールを使う空間は同じvm_poolに登録する。Factory、空間、共有元、
 * ページの順で排他する。複数空間を扱うときは一覧を保持し安定ID順で保護する。 */
int vm_pool_init(struct vm_pool *, struct buddy *);
int space_create(struct address_space *, struct vm_pool *, struct factory *,
                 struct tlb_cpu *cpus, uint32_t count, const uint64_t *kernel_root);
int space_destroy(struct address_space *);
int space_clone(struct address_space *parent, struct address_space *empty_child);
/* 編集区間で観測する。再入場後は共有元の別名と書込み先を再検査する。 */
bool space_aliases(struct address_space *, struct shared_memory *);
bool space_replaces(const struct address_space *, uint64_t va, uint64_t bytes);
int space_map(struct address_space *, const struct vm_region *, uint32_t count, uint64_t *addresses);
/* 私有分を破棄し、次回は匿名ゼロまたは共有元から読み直す。 */
int space_regenerate(struct address_space *, uint64_t va, uint64_t bytes);
int space_unmap(struct address_space *, uint64_t va, uint64_t bytes);
int space_key(struct address_space *, uint64_t va, uint64_t bytes, uint64_t key);
int space_protect(struct address_space *, uint64_t va, uint64_t bytes, unsigned prot);
int space_move(struct address_space *, uint64_t src, uint64_t dst, uint64_t bytes);
int space_query(const struct address_space *, uint64_t va, struct vm_info *);
int space_translate(const struct address_space *, uint64_t va, unsigned access, uint64_t *pa);
bool space_local(const struct address_space *, uint64_t, uint64_t, bool);
int space_fault(struct address_space *, uint64_t va, unsigned access, uint64_t *request);
int space_pin(struct address_space *, uint64_t va, bool write, struct page_pin *);

/* AGAINかつfrozenなら旧変換を撤去中。空間を保持して排他を解き、参加CPUへ
 * epochを通知する。各CPUの応答後に元の操作を再試行するかspace_resumeで中止する。 */
uint64_t space_root(const struct address_space *);
int space_enter(struct address_space *, uint32_t cpu);
int space_leave(struct address_space *, uint32_t cpu, uint64_t replacement);
int space_ack(struct address_space *, uint32_t cpu, uint64_t epoch);
int space_resume(struct address_space *);

int memory_create(struct shared_memory *, struct vm_pool *, struct factory *, uint64_t bytes);
int memory_resize(struct shared_memory *, uint64_t bytes);
int memory_discard(struct shared_memory *, uint64_t offset, uint64_t bytes);
int memory_reap(struct shared_memory *);

/* ポート作成時に要求枠を予約する。IDは同じプールで再利用しない。 */
struct pager {
    struct object object;
    struct charge body;
    struct vm_pool *pool;
    struct factory *owner;
    struct pager_request *requests;
    struct pager_waiter *completed, *last_completed;
    struct pager_link *links;
    uint32_t capacity, unread;
};
struct page_request {
    uint64_t id, offset;
    struct shared_memory *memory;
};
struct write_page {
    uint64_t offset;
    unsigned char data[PAGE_SIZE];
};

struct thread;
struct pager_waiter {
    struct pager_waiter *next;
    struct thread *thread;
    uint64_t token;
    struct pager_request *request;
    bool direct;
};

/* 同じ編集区間でspace_faultが返した要求に登録する。例外待ちはThread自身が
 * 記録を所有し、完了列を経由せず通知前に登録が外れる。 */
int fault_wait(struct thread *, uint64_t address, uint64_t id, struct pager_waiter *);
bool fault_current(const struct pager_waiter *, uint64_t address, unsigned access);

int pager_create(struct pager *, struct vm_pool *, struct factory *, uint32_t capacity);
/* 切断で待機者が完了した場合はBUSY。完了列を空にしてから回収を再試行する。 */
int pager_reap(struct pager *);
/* ポート自身の権限はfd_acquireで照合してから呼ぶ。追加の共有元FDはここで調べる。 */
int pager_attach(struct pager *, const struct capability *, uint64_t offset, uint64_t bytes);
int pager_detach(struct pager *, struct shared_memory *, uint64_t offset);
int pager_receive(struct pager *, struct page_request *);
/* 待機者とThreadは呼出側が保持する。待機の取消時には登録を外す。
 * 通知後の起床はPhase 1と同じくThreadの実行状態を見て呼出側が行う。 */
int pager_wait(struct pager *, uint64_t id, struct pager_waiter *, struct thread *, uint64_t token);
int pager_unwait(struct pager_waiter *);
/* 完了した登録が持つThreadの保持責任を引き渡す。新たな割当は不要。 */
int pager_take_completion(struct pager *, struct thread **, uint64_t *token);
int pager_fail(struct pager *, uint64_t id, int error);
/* 供給には独占したページを渡し、成功時だけその参照を消費する。 */
int pager_supply(struct pager *, uint64_t id, struct frame *);
/* 匿名ページを貸出または共有する。どちらも課金は元のFactoryに残す。 */
int pager_supply_fd(struct pager *, uint64_t id, const struct capability *, uint64_t offset, bool share);
/* 先頭の要求だけを完了させる。成功時は共有した枚数を返す。 */
int pager_share_batch(struct pager *, uint64_t id, const struct capability *,
                      const uint64_t *offsets, size_t count);
/* 全域に結んだMemoryの最後の利用者が、ページと接続をまとめて返す。 */
int pager_release(struct pager *, const struct capability *);
int pager_writeback_begin(struct pager *, struct shared_memory *, uint64_t offset,
                          uint64_t bytes, struct write_page *, uint32_t capacity,
                          uint32_t *count, uint64_t *id);
int pager_writeback_end(struct pager *, uint64_t id, bool success);
#endif
