// SPDX-License-Identifier: MIT
#ifndef PERSONALITY_LPR_PRCTL_H
#define PERSONALITY_LPR_PRCTL_H

/* Use the private "PACH" tag outside Linux's sequential prctl options.
 * 0x50414348 is distinct from Linux's tagged options as well (see
 * include/uapi/linux/prctl.h). An unmodified Linux rejects it with EINVAL.
 *
 * prctl(PACHA_PR_EXEC_LPR, path, argv, envp, variant) takes four Linux guest
 * pointers. path, argv and envp follow execve. variant is a NUL-terminated
 * name ([a-z0-9-], 1..31 bytes) or NULL to keep the caller's runtime variant.
 * Pass all four arguments as unsigned long to the variadic libc wrapper.
 *
 * Carry the selection with the exec request so concurrent execs cannot
 * observe a per-process setting left by a different thread or failed exec.
 * Successful replacement never returns. Failures use the execve errno path.
 */
#define PACHA_PR_EXEC_LPR 0x50414348

#endif
