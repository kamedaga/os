/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef POWERD_KMEMLEAK_H
#define POWERD_KMEMLEAK_H
/* The Linux kernel's optional kmemleak subsystem has no user-space owner. */
static inline void kmemleak_not_leak(const void *object) { (void)object; }
#endif
