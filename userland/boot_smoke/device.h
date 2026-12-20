#ifndef PACHA_DRIVER_TEST_H
#define PACHA_DRIVER_TEST_H
#include "test.h"

enum { PAGE = 4096, FORCE_EXIT = 1, USE_DMA = 2 };
struct driver {
    int fd, irq, ep;
    uint32_t id;
    unsigned mode, flags;
    volatile uint32_t *reg;
};
void close_fd(int fd);
int operation(int fd, unsigned op, uint64_t value);
uint64_t now(void);
void check_master(int fd, int enabled);
void route_irq(int irq, int ep);
void wait_edu_idle(volatile uint32_t *reg);
void test_dma(const struct driver *);
void test_domains(const int fd[2], volatile uint32_t *const regs[2]);
void test_nvme(int fd, volatile uint32_t *reg);
#endif
