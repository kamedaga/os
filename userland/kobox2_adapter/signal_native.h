/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_SIGNAL_NATIVE_H
#define PACHA_KOBOX_SIGNAL_NATIVE_H

#include "../../abi/include/pacha/task.h"

/* カーネルが保持する通知フレームをファイバーに持ち越せない。
 * 移動時も必要なレジスタと通知マスクだけを中断したスタックに残す。 */
struct ph_interruption {
    struct pacha_signal_frame frame;
    uint64_t mask;
};

typedef void (*ph_handler)(struct pacha_signal_frame *);
int ph_install_handler(ph_handler handler, uintptr_t stack_top);
int ph_notify_thread(int thread, unsigned number);
_Noreturn void ph_return_signal(struct pacha_signal_frame *frame);
_Noreturn void ph_redirect_signal(struct pacha_signal_frame *frame, uint64_t mask);
void ph_resume_interruption(struct ph_interruption *record);
#endif
