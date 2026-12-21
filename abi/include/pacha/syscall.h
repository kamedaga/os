#ifndef PACHA_ABI_SYSCALL_H
#define PACHA_ABI_SYSCALL_H
#include "factory.h"
#include "fd.h"
#include "job.h"
#include "task.h"
#include "ipc.h"
#include "vm.h"
#include "device.h"
#include "system.h"

enum pacha_entry {
#define PACHA_GROUP(group, n) PACHA_SYS_##group = n,
#define PACHA_OP(group, op, n, target, right, in, out)
#include "calls.def"
#undef PACHA_GROUP
#undef PACHA_OP
};
enum pacha_operation {
#define PACHA_GROUP(group, n)
#define PACHA_OP(group, op, n, target, right, in, out) PACHA_##group##_##op = n,
#include "calls.def"
#undef PACHA_GROUP
#undef PACHA_OP
};
/* CとZigが同じ寸法を参照する。暗黙の詰め物に依存する変更はビルド時に検出する。 */
#define PACHA_LAYOUT(name, bytes, alignment) \
    enum { PACHA_SIZE_##name = bytes, PACHA_ALIGN_##name = alignment }; \
    _Static_assert(sizeof(struct pacha_##name) == bytes && \
                   _Alignof(struct pacha_##name) == alignment, #name);
#include "layout.def"
PACHA_LAYOUT(page, 4104, 8)
#undef PACHA_LAYOUT
#endif
