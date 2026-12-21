#ifndef PACHA_OBJECT_H
#define PACHA_OBJECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../abi/include/pacha/fd.h"

#ifdef __FRAMAC__
extern void __builtin_trap(void);
#endif
enum status {
    OK = PACHA_OK, INVALID = PACHA_INVALID, BAD_FD = PACHA_BAD_FD, DENIED = PACHA_DENIED, QUOTA = PACHA_QUOTA,
    NO_MEMORY = PACHA_NO_MEMORY, AGAIN = PACHA_AGAIN, TIMEOUT = PACHA_TIMEOUT, CANCELLED = PACHA_CANCELLED,
    CLOSED = PACHA_CLOSED, BUSY = PACHA_BUSY, FAULT = PACHA_FAULT, IO = PACHA_IO_ERROR, LIMIT = PACHA_LIMIT
};

enum object_type {
    OBJ_FACTORY = PACHA_FACTORY,
    OBJ_JOB = PACHA_JOB,
    OBJ_TASK = PACHA_TASK,
    OBJ_THREAD = PACHA_THREAD,
    OBJ_REPLY = PACHA_REPLY,
    OBJ_MEMORY = PACHA_MEMORY,
    OBJ_PAGER = PACHA_PAGER,
    OBJ_ENDPOINT = PACHA_ENDPOINT,
    OBJ_PIPE_READ = PACHA_PIPE_READ,
    OBJ_PIPE_WRITE = PACHA_PIPE_WRITE,
    OBJ_EVENT = PACHA_EVENT,
    OBJ_TIMER = PACHA_TIMER,
    OBJ_SUBSCRIPTION = PACHA_SUBSCRIPTION,
    OBJ_DEVICE = PACHA_DEVICE,
    OBJ_LOG = PACHA_LOG,
    OBJ_POWER = PACHA_POWER,
};

enum object_flag { SYS_MANAGED = 1 }; /* 呼出し側が渡した本体とSlabの本体を区別する。 */

struct object {
    uint32_t refs; /* 公開後の参照数は下記の原子操作だけで扱う。 */
    uint16_t type;
    uint16_t flags;
    struct factory *owner;
};

struct object_id {
    uint32_t index;
    uint64_t generation;
};

struct object_slot {
    struct object *object;
    uint64_t generation;
};

/* 初期参照は一つ。課金記録がownerを保持する。getは生存が保証された対象に限る。
 * 最後のputだけがtrueを返し、その呼出側が型ごとの回収を引き受ける。 */
void object_init(struct object *, enum object_type, struct factory *);
int object_get(struct object *);
bool object_put(struct object *);
bool object_dead(const struct object *);

/* ゼロ初期化した表を排他する。公開者は撤去まで参照を保持する。
 * 検索成功時には表を離れて使える独立した参照を返す。 */
int object_publish(struct object_slot *, uint32_t count, uint32_t index,
                   struct object *, struct object_id *);
int object_lookup(struct object_slot *, uint32_t count, struct object_id,
                  enum object_type, struct object **);
int object_unpublish(struct object_slot *, uint32_t count, struct object_id);

/*@ requires \valid(counter);
    assigns *counter;
    ensures \result == OK <==> \old(*counter) < UINT64_MAX;
    ensures \result == OK ==> *counter == \old(*counter) + 1;
    ensures \result != OK ==> *counter == \old(*counter) && \result == LIMIT;
*/
int generation_next(uint64_t *counter);
#endif
