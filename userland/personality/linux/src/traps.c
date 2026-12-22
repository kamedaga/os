#include "runtime.h"
#include "../decoder/patch_scan.h"
#include <filed/code_ranges.h>
#include <stdlib.h>
#include <sys/stat.h>

/* 元からあるUD2はLinux側の不正命令。デコーダが書き換えた位置だけを
 * 仮想アドレス順に保存し、例外時に元の命令と区別する。 */
struct sites {
    struct sites *next;
    size_t count;
    uintptr_t pc[];
};
static struct sites *installed;

struct mapped_code {
    int fd;
    uint64_t offset;
    filed_rx_code_ranges_t ranges;
};

static int read_elf(void *context, uint64_t offset, uint8_t *buffer, size_t bytes)
{
    const struct mapped_code *source = context;
    while (bytes) {
        long n = __pachaos_native_syscall(SYS_pread64, source->fd, (long)buffer,
                                          bytes, offset, 0, 0);
        if (n <= 0) {
            return n < 0 ? n : -EIO;
        }
        buffer += n;
        offset += n;
        bytes -= n;
    }
    return 0;
}

/* 実行セグメント内の定数にも 0f 05 が現れる。命令境界を一意に
 * 決められない場合だけ FileD と同じ .eh_frame の範囲表を調べる。
 * 表を取得できなければ、従来通りマッピングを拒否する。 */
static int outside_functions(void *context, uint64_t candidate)
{
    struct mapped_code *source = context;
    if (source->fd < 0 || candidate > UINT64_MAX - source->offset) {
        return 0;
    }
    if (!source->ranges.count) {
        struct stat st;
        long error = __pachaos_native_syscall(SYS_fstat, source->fd, (long)&st, 0, 0, 0, 0);
        if (error || st.st_size <= 0) {
            return 0;
        }
        if (filed_rx_code_ranges_load(read_elf, source, st.st_size, &source->ranges)) {
            return 0;
        }
    }
    return filed_rx_code_ranges_outside(&source->ranges, source->offset + candidate);
}

/* 書き換え前の候補を記録する。配列を確保する前は個数だけを数える。 */
static size_t syscall_candidates(const unsigned char *bytes, size_t size, uintptr_t *positions)
{
    size_t count = 0;
    for (size_t i = 1; i < size; ++i) {
        if (bytes[i - 1] != 0x0f || bytes[i] != 0x05) {
            continue;
        }
        if (positions) {
            positions[count] = i - 1;
        }
        ++count;
    }
    return count;
}

int patch_code(unsigned char *bytes, size_t size, int fd, uint64_t offset, struct sites **out)
{
    *out = NULL;
    size_t count = syscall_candidates(bytes, size, NULL);
    if (!count) {
        return 0;
    }
    if (count > (SIZE_MAX - sizeof(struct sites)) / sizeof(uintptr_t)) {
        return -ENOMEM;
    }

    struct sites *sites = malloc(sizeof *sites + count * sizeof *sites->pc);
    if (!sites) {
        return -ENOMEM;
    }
    syscall_candidates(bytes, size, sites->pc);

    struct mapped_code source = {.fd = fd, .offset = offset};
    lpr_patch_scan_result_t result;
    int error = lpr_patch_scan_syscalls_resolved(bytes, size, 0, outside_functions,
                                                &source, &result);
    filed_rx_code_ranges_free(&source.ranges);
    if (error) {
        free(sites);
        return -ENOEXEC;
    }

    /* デコーダが UD2 に置き換えた位置だけを先頭に詰める。 */
    sites->count = 0;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t position = sites->pc[i];
        if (bytes[position + 1] == 0x0b) {
            sites->pc[sites->count++] = position;
        }
    }
    *out = sites;
    return 0;
}

void install_sites(struct sites *s, uintptr_t base)
{
    if (!s) return;
    for (size_t i = 0; i < s->count; ++i) s->pc[i] += base;
    s->next = installed;
    installed = s;
}

void discard_sites(uintptr_t start, uintptr_t end)
{
    struct sites **link = &installed;
    while (*link) {
        struct sites *s = *link;
        size_t keep = 0;
        for (size_t i = 0; i < s->count; ++i)
            if (s->pc[i] >= end || s->pc[i] + 1 < start) s->pc[keep++] = s->pc[i];
        if (keep) {
            s->count = keep;
            link = &s->next;
        } else {
            *link = s->next;
            free(s);
        }
    }
}

int syscall_site(uintptr_t pc)
{
    for (struct sites *s = installed; s; s = s->next) {
        size_t lo = 0, hi = s->count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (s->pc[mid] == pc) return 1;
            if (s->pc[mid] < pc) lo = mid + 1;
            else hi = mid;
        }
    }
    return 0;
}
