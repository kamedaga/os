#include <pacha/abi.h>
#pragma once

#include <stdint.h>

#include "filed/payload.h"
#include "filed/storage.h"

struct filed_runtime;

int filed_exec_linux_lpr_handle(struct filed_runtime *runtime,
                                filed_handle_id_t handle_id,
                                const filed_exec_path_t *request,
                                const pacha_fd_t *inherit_fds,
                                uint64_t inherit_fd_count,
                                pacha_fd_t bootstrap_fd,
                                pacha_fd_t *out_process_fd,
                                pacha_fd_t *out_thread_fd);

/* out_pkru_gate_word: the staged process's gate word (0 = ungated). The
 * caller returns it so a gated requester can refuse a gate change before it
 * retires its own state; the kernel would refuse it only at EXEC_FROM. */
int filed_exec_linux_lpr_prepare_self(struct filed_runtime *runtime,
                                      filed_handle_id_t handle_id,
                                      const filed_exec_path_t *request,
                                      pacha_fd_t *out_process_fd,
                                      pacha_fd_t *out_thread_fd,
                                      uint64_t *out_pkru_gate_word);

void filed_exec_linux_lpr_dump_metrics(void);
int filed_exec_linux_lpr_prewarm(struct filed_runtime *runtime);

#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
/* Serialized request-owner timing, not a transport/ABI operation. */
void filed_exec_linux_lpr_profile_open(uint64_t cycles);
#endif
