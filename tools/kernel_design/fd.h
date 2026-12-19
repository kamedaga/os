#ifndef DESIGN_FD_H
#define DESIGN_FD_H
#include <stdint.h>

/* Internal model only. The caller pins the table and objects, validates
 * descriptors and holds exclusion until the proposed change is committed. */
struct slot {
    uint64_t object;
    uint64_t generation;
    uint32_t rights;
};
enum { FD_DUP = 1, FD_READ = 2, FD_WRITE = 4 };
int plan_replace(const struct slot *src, const struct slot *dst,
                 uint32_t rights, struct slot *out);
int wait_current(const struct slot *slot, uint64_t generation);
#endif
