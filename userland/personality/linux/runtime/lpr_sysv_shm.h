#pragma once

#include <stdint.h>

int64_t lpr_linux_shmget(int32_t key, uint64_t size, uint32_t flags);
int64_t lpr_linux_shmat(int32_t id, uint64_t address, uint32_t flags);
int64_t lpr_linux_shmdt(uint64_t address);
int64_t lpr_linux_shmctl(int32_t id, unsigned command, uint64_t buffer);
void lpr_shm_mapping_lock(void);
void lpr_shm_mapping_unlock(void);
void lpr_shm_after_fork_child(void);
void lpr_shm_forget_range(uint64_t address, uint64_t size);
int lpr_shm_can_forget(uint64_t address, uint64_t size);
int lpr_shm_overlaps(uint64_t address, uint64_t size);
