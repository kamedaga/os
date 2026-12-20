#include "test.h"
#include <pthread.h>

static void *borrow_many(void *arg)
{
    for (int i = 0; i < 10000; ++i) {
        assert(object_get(arg) == OK);
        assert(!object_put(arg));
    }
    return NULL;
}

static void ids_and_references(void)
{
    struct object_slot slot = {0};
    struct object_id first, second;
    struct object o, *held;
    object_init(&o, OBJ_MEMORY, NULL);
    assert(object_publish(&slot, 1, 0, &o, &first) == OK);
    assert(object_lookup(&slot, 1, first, OBJ_TASK, &held) == INVALID);
    assert(object_lookup(&slot, 1, first, OBJ_MEMORY, &held) == OK);
    assert(object_unpublish(&slot, 1, first) == OK);
    assert(object_publish(&slot, 1, 0, &o, &second) == OK);
    assert(object_lookup(&slot, 1, first, OBJ_MEMORY, &held) == CLOSED);
    assert(object_unpublish(&slot, 1, first) == CLOSED);
    assert(!object_put(held));
    assert(object_unpublish(&slot, 1, second) == OK);
    slot.generation = UINT64_MAX;
    assert(object_publish(&slot, 1, 0, &o, &first) == LIMIT);
    assert(!slot.object);
    pthread_t borrowers[4];
    for (int i = 0; i < 4; ++i)
        assert(pthread_create(&borrowers[i], NULL, borrow_many, &o) == 0);
    for (int i = 0; i < 4; ++i)
        assert(pthread_join(borrowers[i], NULL) == 0);
    assert(object_put(&o));
    assert(object_get(&o) == CLOSED && !object_put(&o));
    o.refs = UINT32_MAX;
    assert(object_get(&o) == LIMIT);
}

static void delegation(void)
{
    struct factory root, branch, leaf, sibling, *last;
    factory_root(&root, ROOM);
    assert(factory_derive(&root, (struct budget){UINT64_MAX, 0}, &branch) == QUOTA);
    assert(factory_derive(&root, (struct budget){8192, 32}, &branch) == OK);
    assert(factory_derive(&branch, (struct budget){1024, 8}, &leaf) == OK);
    assert(factory_derive(&branch, (struct budget){1024, 8}, &sibling) == OK);
    assert(root.delegated.pages == 32 && root.used.bytes == sizeof branch);
    struct charge c = {0}, pending = {0};
    assert(charge_reserve(&leaf, (struct budget){1, 9}, &c) == QUOTA);
    assert(!leaf.pending.bytes);
    assert(charge_reserve(&leaf, (struct budget){1024, 8}, &c) == OK);
    struct charge copy = c;
    assert(charge_commit(&copy) == INVALID);
    assert(charge_commit(&c) == OK && charge_commit(&c) == INVALID);
    assert(charge_hold(&c) == OK);
    assert(charge_release(&c, false, &last) == BUSY);
    assert(charge_reserve(&branch, (struct budget){50, 1}, &pending) == OK);
    factory_revoke(&branch);
    assert(leaf.state == CLOSING && sibling.state == DRAINED);
    assert(charge_commit(&pending) == CLOSED);
    assert(charge_release(&pending, false, &last) == OK && !last);
    assert(factory_derive(&branch, ROOM, &root) == CLOSED);
    assert(charge_reserve(&sibling, ROOM, &pending) == CLOSED);
    factory_unuse(&branch);
    factory_unuse(&sibling);
    factory_unuse(&leaf);
    assert(!object_put(&branch.object));
    assert(!object_put(&leaf.object));
    assert(object_put(&sibling.object));
    assert(factory_reap(&sibling, &last) == OK && !last);
    assert(charge_release(&c, true, &last) == OK && last == &leaf);
    assert(charge_release(&c, true, &last) == INVALID);
    assert(factory_reap(&leaf, &last) == OK && last == &branch);
    assert(factory_reap(&branch, &last) == OK && !last);
    check_empty(&root);
}

static void descriptors(void)
{
    struct factory f, *last;
    factory_root(&f, ROOM);
    struct fd_table t = {0};
    struct fd_entry small[1], big[3];
    struct object *borrow, o;
    object_init(&o, OBJ_MEMORY, NULL);
    struct capability cap, old = {0};
    struct fd_key key;
    uint32_t n;
    uint64_t rights = R_DUP | R_TRANSFER | R_FLAGS | R_READ | R_WAIT;
    assert(cap_create(&o, R_START, &cap) == DENIED);
    assert(cap_create(&o, rights, &cap) == OK);
    assert(fd_grow(&t, &f, small, 1) == OK);
    assert(fd_install(&t, 0, &cap, 0) == OK && !cap.object);
    assert(fd_watch(&t, 0, &key) == OK);
    assert(fd_grow(&t, &f, big, 99999) == QUOTA);
    assert(fd_current(&t, key) && t.slots == small);
    assert(fd_grow(&t, &f, big, 3) == OK && fd_current(&t, key));
    assert(f.used.bytes == sizeof big);
    assert(fd_acquire(&t, 0, OBJ_TASK, R_READ, &borrow) == BAD_FD);
    assert(fd_acquire(&t, 0, OBJ_MEMORY, R_READ, &borrow) == OK);
    assert(fd_dup(&t, 0, 1, R_READ, 0, &n) == OK && n == 1);
    assert(fd_transfer(&t, 1, R_READ, &cap) == DENIED);
    assert(fd_transfer(&t, 0, R_WRITE, &cap) == DENIED);
    assert(fd_transfer(&t, 0, R_READ, &cap) == OK);
    assert(fd_install(&t, 2, &cap, 0) == OK);
    assert(fd_flags(&t, 0, CLOEXEC, CLOEXEC) == OK);
    assert(fd_flags(&t, 1, CLOEXEC, CLOEXEC) == DENIED);
    assert(fd_replace(&t, 0, 0, R_WRITE, 0, &old) == DENIED);
    assert(fd_current(&t, key) && !old.object);
    assert(fd_replace(&t, 0, 0, rights, 0, &old) == OK);
    assert(!fd_current(&t, key) && !cap_drop(&old));
    t.slots[0].generation = UINT64_MAX;
    assert(fd_replace(&t, 0, 0, rights, 0, &old) == LIMIT);
    assert(fd_destroy(&t, &last) == BUSY);
    for (n = 0; n < 3; ++n) {
        assert(fd_close(&t, n, &old) == OK);
        assert(!cap_drop(&old));
    }
    assert(fd_find(&t, 0, &n) == OK && n == 1);
    assert(!object_put(&o));
    assert(object_put(borrow));
    assert(fd_destroy(&t, &last) == OK && !last);
    check_empty(&f);
}

void test_resources(void)
{
    ids_and_references();
    delegation();
    descriptors();
}
