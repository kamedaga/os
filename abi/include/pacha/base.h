#ifndef PACHA_ABI_BASE_H
#define PACHA_ABI_BASE_H
#include <stdint.h>

/* x86-64のレジスタ順。未使用の範囲はアドレスと長さをともに0にする。 */
struct pacha_regs { uint64_t rax, rdi, rsi, rdx, r10, r8, r9; };
#define PACHA_NO_FD (-1)
#define PACHA_INLINE (UINT64_C(1) << 63)
#define PACHA_FOREVER UINT64_MAX
#define PACHA_BATCH 16
#define PACHA_IO_BYTES 65536
enum pacha_error {
    PACHA_OK = 0, PACHA_INVALID = -1, PACHA_BAD_FD = -2, PACHA_DENIED = -3,
    PACHA_QUOTA = -4, PACHA_NO_MEMORY = -5, PACHA_AGAIN = -6, PACHA_TIMEOUT = -7,
    PACHA_CANCELLED = -8, PACHA_CLOSED = -9, PACHA_BUSY = -10, PACHA_FAULT = -11,
    PACHA_IO_ERROR = -12, PACHA_LIMIT = -13
};

struct pacha_value { uint64_t value; };
struct pacha_range { uint64_t address, bytes; };
struct pacha_list { uint64_t address, count; };
struct pacha_pair { int32_t first, second; };
/* factoryは既定なら−1。生成されるFDの権限は明示し、0も有効とする。 */
struct pacha_create { int32_t factory; uint32_t reserved; uint64_t rights; };
struct pacha_alloc { struct pacha_create create; uint64_t amount; };
struct pacha_pair_create { struct pacha_alloc allocation; uint64_t second_rights; };
#endif
