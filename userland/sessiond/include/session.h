#ifndef SESSIOND_PROTOCOL_H
#define SESSIOND_PROTOCOL_H
#include <stdint.h>

/* 管理端のCALL保持者が全セッションを操作する。IDは同じ端点の寿命内で一意。 */
enum session_operation { SESSION_CREATE = 1, SESSION_QUERY, SESSION_STOP };
enum session_state { SESSION_STARTING = 1, SESSION_RUNNING, SESSION_STOPPING };

struct session_request {
    uint64_t id;
    uint32_t operation;
    uint32_t reserved;
    char profile[48]; /* CREATEだけで使用。末尾にNULが必要。 */
};

struct session_response {
    uint64_t id;
    int32_t status;
    uint32_t state;
};
#endif
