#include "runtime.h"
#include "../decoder/patch_scan.h"
#include <stdlib.h>

/* 元からあるUD2はLinux側の不正命令。デコーダが書き換えた位置だけを
 * 仮想アドレス順に保存し、例外時に元の命令と区別する。 */
struct sites {
    struct sites *next;
    size_t count;
    uintptr_t pc[];
};
static struct sites *installed;

int patch_code(unsigned char *bytes, size_t size, struct sites **out)
{
    size_t count = 0;
    for (size_t i = 1; i < size; ++i)
        if (bytes[i - 1] == 0x0f && bytes[i] == 0x05) ++count;
    *out = NULL;
    if (!count) return 0;
    if (count > (SIZE_MAX - sizeof(struct sites)) / sizeof(uintptr_t)) return -ENOMEM;
    struct sites *s = malloc(sizeof *s + count * sizeof *s->pc);
    if (!s) return -ENOMEM;
    s->count = 0;
    for (size_t i = 1; i < size; ++i)
        if (bytes[i - 1] == 0x0f && bytes[i] == 0x05) s->pc[s->count++] = i - 1;
    lpr_patch_scan_result_t result;
    if (lpr_patch_scan_syscalls(bytes, size, 0, &result)) {
        free(s);
        return -ENOEXEC;
    }
    s->count = 0;
    for (size_t i = 0; i < count; ++i)
        if (bytes[s->pc[i] + 1] == 0x0b) s->pc[s->count++] = s->pc[i];
    *out = s;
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
