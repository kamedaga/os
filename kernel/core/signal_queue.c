#include "execution.h"

/*@ requires \valid_read(q);
    assigns \nothing;
    ensures \result == (q->bits & (UINT64_MAX ^ mask));
    ensures mask == UINT64_MAX ==> \result == 0;
*/
uint64_t signal_visible(const struct signal_queue *q, uint64_t mask)
{
    return q->bits & (UINT64_MAX ^ mask);
}

/*@ requires \valid(q);
    assigns q->bits, q->values[0..63];
    ensures number < 1 || 64 < number ==> \result == INVALID;
    ensures \result != OK ==> q->bits == \old(q->bits);
    ensures \result != OK ==> \forall integer i; 0 <= i < 64 ==>
                                      q->values[i] == \old(q->values[i]);
    ensures \result == OK ==> 1 <= number <= 64 &&
            q->bits == (\old(q->bits) | (1 << (number - 1))) &&
            q->values[number-1] == value;
    ensures 1 <= number <= 64 ==> (\result == LIMIT <==>
            (\old(q->bits) & (1 << (number - 1))) != 0);
    ensures \forall integer i; 0 <= i < 64 && i+1 != number ==>
            q->values[i] == \old(q->values[i]);
*/
int signal_post(struct signal_queue *q, uint64_t number, uint64_t value)
{
    if (!number || number > 64)
        return INVALID;
    uint64_t bit = UINT64_C(1) << (number - 1);
    if (q->bits & bit)
        return LIMIT;
    q->values[number - 1] = value;
    q->bits |= bit;
    return OK;
}

/*@ requires \valid(q) && \valid(value) && \separated(q, value);
    assigns q->bits, *value;
    ensures \result != OK ==> q->bits == \old(q->bits) && *value == \old(*value);
    ensures \result == OK ==> 1 <= number <= 64 &&
            q->bits == (\old(q->bits) & (UINT64_MAX ^ (1 << (number - 1)))) &&
            *value == q->values[number-1];
    ensures 1 <= number <= 64 ==> (\result == OK <==>
            (\old(q->bits) & (1 << (number - 1))) != 0);
*/
int signal_remove(struct signal_queue *q, uint64_t number, uint64_t *value)
{
    if (!number || number > 64)
        return INVALID;
    uint64_t bit = UINT64_C(1) << (number - 1);
    if (!(q->bits & bit))
        return AGAIN;
    *value = q->values[number - 1];
    q->bits &= (UINT64_MAX ^ bit);
    return OK;
}
