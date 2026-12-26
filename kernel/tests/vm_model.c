#include "memory_test.h"

/* 実装の木や参照数を使わず、各番地で許可したアクセスと先頭バイトだけを記録する。 */
enum { PAGES = 64, STEPS = 1000 };
struct expected {
    bool mapped;
    unsigned prot;
    unsigned char value;
};

static uint32_t next_number(uint32_t *seed)
{
    *seed = *seed * 1664525u + 1013904223u;
    return *seed;
}

static void compare(struct address_space *s, uint64_t start, const struct expected *model)
{
    for (unsigned i = 0; i < PAGES; ++i) {
        const struct expected *want = &model[i];
        struct vm_info info;
        uint64_t va = start + i * P, pa;
        assert(space_query(s, va, &info) == OK);
        assert(!!info.id == want->mapped);
        assert(info.protection == want->prot);
        assert(info.start <= va && va < info.end);
        if (!info.resident || !want->prot) {
            assert(space_translate(s, va, VM_READ, &pa) == FAULT);
        } else {
            assert(space_translate(s, va, VM_READ, &pa) == OK);
            assert(ram.base[pa - ram.physical] == want->value);
        }
        assert(space_translate(s, va, VM_EXEC, &pa) != OK);
        if (!(want->prot & VM_WRITE))
            assert(space_translate(s, va, VM_WRITE, &pa) != OK);
    }
}

static void sequence(uint64_t boundary, uint32_t seed)
{
    vm_setup();
    struct address_space s;
    assert(space_create(&s, &pool, &owner, NULL, 0, NULL) == OK);
    struct expected model[PAGES] = {0};
    uint64_t start = boundary - (PAGES / 2) * P;
    for (unsigned step = 0; step < STEPS; ++step) {
        unsigned i = (next_number(&seed) >> 8) % PAGES;
        unsigned len = 1 + (next_number(&seed) >> 8) % 8;
        if (i + len > PAGES)
            len = PAGES - i;
        uint64_t va = start + i * P;
        bool full = true;
        for (unsigned j = i; j < i + len; ++j)
            full &= model[j].mapped;
        uint64_t id;
        switch (next_number(&seed) >> 29) {
        case 0:
        case 1: {
            struct vm_region r = { .placement = VM_REPLACE, .address = va, .length = len * P,
                                   .ceiling = RW, .protection = RW, .private = true };
            assert(space_map(&s, &r, 1, &id) == OK && id == va);
            for (unsigned j = i; j < i + len; ++j)
                model[j] = (struct expected){true, RW, 0};
            break;
        }
        case 2:
            assert(space_unmap(&s, va, len * P) == OK);
            for (unsigned j = i; j < i + len; ++j)
                model[j] = (struct expected){0};
            break;
        case 3: {
            const unsigned choices[] = {0, VM_READ, RW};
            unsigned prot = choices[next_number(&seed) % 3];
            assert(space_protect(&s, va, len * P, prot) == (full ? OK : FAULT));
            if (full)
                for (unsigned j = i; j < i + len; ++j)
                    model[j].prot = prot;
            break;
        }
        case 4:
            assert(space_regenerate(&s, va, len * P) == (full ? OK : INVALID));
            if (full)
                for (unsigned j = i; j < i + len; ++j)
                    model[j].value = 0;
            break;
        case 5: {
            unsigned dest = (i + PAGES / 2) % PAGES;
            if (!model[i].mapped || model[dest].mapped)
                break;
            assert(space_move(&s, va, start + dest * P, P) == OK);
            model[dest] = model[i];
            model[i] = (struct expected){0};
            break;
        }
        case 6: {
            /* 予約・解除・移動を混ぜた後でも、最初の連続した空きを選ぶ。 */
            unsigned first = i;
            for (unsigned j = i; j < PAGES && j < first + len; ++j)
                if (model[j].mapped)
                    first = j + 1;
            if (first + len > PAGES)
                break;
            struct vm_region r = { .placement = VM_HINT, .address = va, .length = len * P,
                                   .ceiling = RW, .protection = RW, .private = true };
            assert(space_map(&s, &r, 1, &id) == OK && id == start + first * P);
            for (unsigned j = first; j < first + len; ++j)
                model[j] = (struct expected){true, RW, 0};
            break;
        }
        default:
            if (!model[i].mapped || !(model[i].prot & VM_WRITE)) {
                assert(space_fault(&s, va, VM_WRITE, &id) == (model[i].mapped ? DENIED : FAULT));
            } else {
                unsigned char *p = access_page(&s, va, VM_WRITE);
                assert(*p == model[i].value);
                *p = model[i].value = (unsigned char)step;
            }
        }
        compare(&s, start, model);
    }
    assert(space_destroy(&s) == OK);
    vm_teardown();
}

void test_vm_model(void)
{
    sequence(UINT64_C(1) << 21, 1);
    sequence(UINT64_C(1) << 30, 2);
    sequence(UINT64_C(1) << 39, 3);
    puts("3000 VM differential steps passed");
}
