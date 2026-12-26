/* SPDX-License-Identifier: MIT */
#include "patch_scan.h"
#include <filed/scan.h>
#include <errno.h>
#include <stdlib.h>

struct mapped_code {
    const struct scan_source *file;
    filed_rx_code_ranges_t ranges;
    size_t first, end;
};

/* 定数内にも 0f 05 が現れる。デコーダが命令境界を確定できないときだけ
 * .eh_frame を参照し、関数の外と確認できなければ検査を失敗させる。 */
static int outside_functions(void *context, uint64_t candidate)
{
    struct mapped_code *source = context;
    /* 先頭の直前から始まる syscall と末尾の先にある rustix の
     * 入力移動も公開範囲に影響する。ガードだけの曖昧さは無視できる。 */
    if (candidate + 2 <= source->first ||
        (candidate >= source->end && candidate - source->end >= 28))
        return 1;
    const struct scan_source *file = source->file;
    if (!file || candidate > UINT64_MAX - file->offset) {
        return 0;
    }
    if (!source->ranges.count &&
        filed_rx_code_ranges_load(file->read, file->context, file->size, &source->ranges)) {
        return 0;
    }
    return filed_rx_code_ranges_outside(&source->ranges, file->offset + candidate);
}

int scan_segment(unsigned char *bytes, size_t size, const struct scan_source *file)
{
    return scan_segment_window(bytes, size, file, 0, size);
}

int scan_segment_window(unsigned char *bytes, size_t size, const struct scan_source *file,
                        size_t first, size_t end)
{
    if (first > end || end > size)
        return -EINVAL;
    struct mapped_code source = {.file = file, .first = first, .end = end};
    lpr_patch_scan_result_t result;
    int error = lpr_patch_scan_syscalls_resolved(bytes, size, 0, outside_functions,
                                                &source, &result);
    filed_rx_code_ranges_free(&source.ranges);
    return error ? -ENOEXEC : 0;
}
