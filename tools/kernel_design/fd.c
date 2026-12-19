#include "fd.h"

/*@ requires \valid_read(src) && \valid_read(dst) && \valid(out);
    requires \separated(out, src) && \separated(out, dst);
    assigns *out;
    ensures \result == 0 || \result == 1;
    ensures \result == 1 ==> out->object == src->object && src->object != 0;
    ensures \result == 1 ==> (src->rights & FD_DUP) != 0;
    ensures \result == 1 ==> out->rights == rights && (rights & src->rights) == rights;
    ensures \result == 1 ==> out->generation == dst->generation + 1;
    ensures \result == 0 ==> out->generation == \old(out->generation)
      && out->rights == \old(out->rights) && out->object == \old(out->object);
*/
int plan_replace(const struct slot *src, const struct slot *dst,
                 uint32_t rights, struct slot *out) {
    if (src == dst || !src->object || !(src->rights & FD_DUP) ||
        (rights & src->rights) != rights || dst->generation == UINT64_MAX)
        return 0;
    /* Even replacement by an alias must invalidate the old subscription. */
    *out = (struct slot){src->object, dst->generation + 1, rights};
    return 1;
}

/*@ requires \valid_read(slot);
    assigns \nothing;
    ensures (\result == 1) <==> (slot->object != 0 && slot->generation == generation);
*/
int wait_current(const struct slot *slot, uint64_t generation) {
    return slot->object != 0 && slot->generation == generation;
}
