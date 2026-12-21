/* SPDX-License-Identifier: MIT */
/* Translate native fault frames; Linux retains exception/fixup policy. */
#include "host.h"

static kobox_linux_exception_fn linux_exception_dispatch;
static atomic_uint port_io_lock;
static ph_port_io_fn port_io_operation;
static void *port_io_context;

void ph_port_io_start(ph_port_io_fn operation, void *context) {
    ph_lock(&port_io_lock);
    PH_CHECK(operation && !port_io_operation);
    port_io_context = context;
    port_io_operation = operation;
    ph_unlock(&port_io_lock);
}

void ph_port_io_stop(void) {
    /* The same lock pins context through the native syscall; closing this
     * admission completes only after the last operation has returned. */
    ph_lock(&port_io_lock);
    port_io_operation = NULL;
    port_io_context = NULL;
    ph_unlock(&port_io_lock);
}

int ph_exceptions_install(kobox_linux_exception_fn dispatch) {
    PH_CHECK(dispatch != NULL && linux_exception_dispatch == NULL);
    linux_exception_dispatch = dispatch;
    return 0;
}

static bool port_io_fault(struct ph_interruption *record) {
    if (record->frame.vector != 13 || record->frame.error) return false;
    ph_lock(&port_io_lock);
    bool handled = false;
    if (port_io_operation) {
        /* A synchronous #GP points at the faulting instruction. Read only
         * its first byte: decoding must not fault across an executable page
         * boundary on this exception stack. Prefixes remain unsupported. */
        const uint8_t opcode = *(const volatile uint8_t *)(uintptr_t)record->frame.context.rip;
        handled = ph_scalar_port_io(opcode, record->frame.vector, record->frame.error,
            &record->frame.context.rax, record->frame.context.rdx, &record->frame.context.rip,
            port_io_operation, port_io_context);
    }
    ph_unlock(&port_io_lock);
    return handled;
}
/* 例外をファイバーへ戻す前に、Linuxの処理とレジスタ退避に必要な余白を確認する。 */
enum { FAULT_WORK_BYTES = 64 * 1024, RED_ZONE_BYTES = 128 };

static _Noreturn void fault_fatal(const struct pacha_signal_frame *native) {
    const struct pacha_context *saved = &native->context;

    /* Publish the primary fault before best-effort stack inspection can
     * itself fault, and before process exit closes the service channel. */
    ph_report_exception(native);
    ph_number("fault vector", native->vector);
    ph_number("fault ip", saved->rip);
    ph_number("core offset", saved->rip - (uintptr_t)ph_core.base);
    ph_number("fault address", native->address);
    ph_number("fault logical cpu", (uint64_t)(int64_t)ph_current_cpu());
    ph_number("fault stack", saved->rsp);
    ph_number("fault rbp", saved->rbp);
    /* The native exception stack hides Linux's interrupted call chain.
     * Report only code pointers from the mapped stack page, never raw
     * stack data, when the Linux exception bridge cannot resume it. */
    if (saved->rsp >= 4096 && !(saved->rsp & 7)) {
        const uintptr_t core_start = (uintptr_t)ph_core.base;
        const size_t words = (4096 - (saved->rsp & 4095)) / sizeof(uintptr_t);
        const uintptr_t *stack = (const uintptr_t *)(uintptr_t)saved->rsp;
        unsigned shown = 0;
        for (size_t i = 0; i < words && shown < 8; ++i) {
            for (unsigned segment = 0; segment < ph_core.fixed.segment_count; ++segment) {
                const struct kobox_fixed_image_segment *code =
                    &ph_core.fixed.segments[segment];
                const uintptr_t begin = core_start + code->image_offset;
                if ((code->protection & KOBOX_FIXED_IMAGE_EXECUTE) &&
                    stack[i] >= begin && stack[i] - begin < code->mapping_size) {
                    ph_number("core stack candidate", stack[i] - core_start);
                    ++shown;
                    break;
                }
            }
        }
    }
    ph_fail(__FILE__, __LINE__, native->error);
}

/* On the native fault stack: no Linux, no fiber switch. */
void ph_exception(struct pacha_signal_frame *native) {
    struct pacha_context *saved = &native->context;
    /* Masked or not, a pending notification waits for this frame's return. */
    struct ph_fiber *fiber = ph_current_fiber();
    uintptr_t sp = saved->rsp;

    /* Only a fault inside a Linux fiber's stack, with room for the record and
     * Linux's handler, moves there. Anything else (helpers, boot before core
     * entry, the guard page, an exhausted stack) stays fatal here: writing a
     * record outside such a stack would fault again, which the kernel
     * cannot deliver and would end the process without a report. */
    if (linux_exception_dispatch == NULL || fiber == NULL || fiber->logical_cpu < 0 ||
        sp - (uintptr_t)fiber->stack > fiber->stack_size ||
        sp - (uintptr_t)fiber->stack < RED_ZONE_BYTES + sizeof(struct ph_interruption) +
            FAULT_WORK_BYTES + 64)
        fault_fatal(native);

    /* 未処理の通知より先に例外を処理する。命令書換え中のINT3では順序が重要。 */
    uint64_t mask = PH_TLS_LOAD(uint64_t, notification_mask);
    PH_TLS_STORE(notification_mask, (uint64_t)PH_NOTIFICATION_MASK);
    ph_redirect_signal(native, mask);
}

void ph_fault_resume(struct ph_interruption *record) {
    struct pacha_context *saved = &record->frame.context;
    const bool port_handled = port_io_fault(record);
    struct kobox_linux_exception_frame exception = {
        .size = sizeof(exception),
        .ip = saved->rip,
        .sp = saved->rsp,
        .flags = saved->rflags,
        .fault_address = record->frame.address,
        .error_code = record->frame.error,
        .vector = (uint32_t)record->frame.vector,
        .cpu = (uint32_t)ph_current_cpu(),
        .registers = {
            saved->rax, saved->rbx, saved->rcx, saved->rdx,
            saved->rsi, saved->rdi, saved->rbp,
            saved->r8, saved->r9, saved->r10, saved->r11,
            saved->r12, saved->r13, saved->r14, saved->r15,
        },
    };

    /* Linux may switch fibers in here; this continues on whichever thread
     * resumes it, which is why the mask came from the record. */
    if (!port_handled && linux_exception_dispatch(&exception) != KOBOX_EXCEPTION_RESUME) {
        fault_fatal(&record->frame);
    }

    /* Linuxが例外表に従って書き換えた命令位置と結果を復帰時に反映する。 */
    uint64_t *registers[] = {
        &saved->rax, &saved->rbx, &saved->rcx, &saved->rdx,
        &saved->rsi, &saved->rdi, &saved->rbp,
        &saved->r8, &saved->r9, &saved->r10, &saved->r11,
        &saved->r12, &saved->r13, &saved->r14, &saved->r15,
    };
    for (unsigned i = 0; i < KOBOX_EXCEPTION_REGISTERS; ++i) {
        *registers[i] = exception.registers[i];
    }
    saved->rip = exception.ip;
    saved->rsp = exception.sp;
    saved->rflags = exception.flags;
    PH_OK(ph_notifications_restore(record->mask));
}
