#pragma once
#include "deployment.h"
#include <stdbool.h>

/* 一覧と一括撤去は、この sessiond 自身が保持している資源だけをたどる。 */
struct lan {
    struct lan *next;
    char name[CAP_NAME];
    uint32_t address, mask;
    struct cap_group group;
    bool revoked;
    char uplink[CAP_NAME];
    int port;
};

struct outlet {
    struct outlet *next;
    char name[CAP_NAME];
    struct cap_group group;
    unsigned kind;
    int fd;
};

/* 一覧と参照には共有の物理出口を含める。作成・削除は owner->outlets に限る。 */
const struct outlet *first_outlet(const struct user_resources *owner);
const struct outlet *next_outlet(const struct user_resources *owner, const struct outlet *entry);

const char *outlet_kind(const struct outlet *entry);
const char *outlet_status(const struct outlet *entry);
bool connected(const struct deployment *d, unsigned index);
int topology_validate(const struct user_resources *owner, const struct cap_plan *plan);
int topology_tree(const struct user_resources *owner, struct cap_plan *plan);
int topology_down(struct user_resources *owner, struct cap_plan *plan);
