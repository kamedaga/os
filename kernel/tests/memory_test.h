#ifndef PACHA_MEMORY_TEST_H
#define PACHA_MEMORY_TEST_H
#include "test.h"
#include "memory.h"

#define P ((uint64_t)PAGE_SIZE)
#define RW (VM_READ | VM_WRITE)
#define BASE UINT64_C(0x200000)
#define TEST_BUDGET ((struct budget){16 * 1024 * 1024, 1024})

extern struct vm_pool pool;
extern struct factory owner;
extern struct buddy ram;
void vm_setup(void);
void vm_teardown(void);
unsigned char *access_page(struct address_space *, uint64_t address, unsigned access);
void test_vm_model(void);
void test_pager(void);
#endif
