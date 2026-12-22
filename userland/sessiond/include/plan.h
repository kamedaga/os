#pragma once
#include "../../filed/include/filed/credentials.h"
#include <stdint.h>
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_layout.h"

/* ポインタやネイティブFD番号を要求に含めない。ELFはplan直後の領域に置く。 */
enum { CAP_CONTROL = 9, CAP_COMMAND = 0x50414348, CAP_SERVICES = 8, CAP_INPUTS = 4,
       CAP_NAME = 32, CAP_MAX_BYTES = 16 << 20 };
/* まだ起動せず、FileDのない環境に渡す実行イメージを要求する。 */
enum { CAP_NEED_PROGRAM = 0x10000 };
enum cap_operation { CAP_RUN = 1, CAP_CREATE, CAP_EXEC, CAP_LIST, CAP_TREE, CAP_INSPECT,
                     CAP_STOP, CAP_DESTROY };
enum cap_access { CAP_NONE, CAP_DIRECT, CAP_SANDBOX, CAP_PARENT };
struct cap_image {
    char name[CAP_NAME], inputs[CAP_INPUTS][CAP_NAME];
    uint32_t offset, size;
};
struct cap_plan {
    uint32_t op, files, terminal, ptys, verbose;
    /* CLI が指定するのは Linux の FD 番号。委譲票は LPR が用意する。 */
    uint32_t guest_fd;
    struct file_ticket ticket;
    uint32_t program_offset, program_size, loader_size;
    uint64_t pages, bytes;
    char name[CAP_NAME], parent[CAP_NAME], program[256], arguments[1024];
    struct fs_layout layout;
    struct cap_image images[CAP_SERVICES];
    char output[8192];
};
struct cap_command { uint32_t op, size; };
struct cap_answer { int32_t status; uint32_t op; uint64_t id; };
