// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <filed/payload.h>
#include <personality/lpr_prctl.h>

static int usage(void)
{
    fputs("usage: pacha-run [--lpr VARIANT] [--] PATH [ARGS...]\n", stderr);
    return 2;
}

/* Returns the errno of a failed replacement; success does not return. The
 * variant travels in the same operation as the exec, so neither another
 * thread nor a failed attempt can leave a selection behind. */
static int exec_with_variant(const char *path, char *const *target_argv, const char *variant)
{
    const int result = prctl(PACHA_PR_EXEC_LPR, (unsigned long)(uintptr_t)path,
        (unsigned long)(uintptr_t)target_argv, (unsigned long)(uintptr_t)environ,
        (unsigned long)(uintptr_t)variant);
    return result < 0 ? errno : EIO;
}

static void report(const char *path, const char *variant, int error)
{
    if (variant)
        fprintf(stderr, "pacha-run: %s (--lpr %s): %s\n", path, variant, strerror(error));
    else
        fprintf(stderr, "pacha-run: %s: %s\n", path, strerror(error));
}

int main(int argc, char **argv)
{
    const char *variant = NULL;
    int target = 1;
    if (target < argc && strcmp(argv[target], "--lpr") == 0) {
        if (++target == argc) return usage();
        variant = argv[target++];
        if (!filed_exec_lpr_variant_valid(variant, strlen(variant))) {
            fputs("pacha-run: LPR variant must be 1-31 bytes of [a-z0-9-]\n", stderr);
            return 2;
        }
    }
    if (target < argc && strcmp(argv[target], "--") == 0) {
        ++target;
    } else if (target < argc && argv[target][0] == '-') {
        return usage();
    }
    if (target == argc) return usage();
    const char *name = argv[target];
    char *const *target_argv = &argv[target];

    /* execvp's search: a name with '/' is used as is; otherwise each $PATH
     * entry (empty = current directory) is tried. ENOENT, ENOTDIR and EACCES
     * move on to the next entry; EACCES is reported if nothing else ran. */
    int error = ENOENT;
    if (strchr(name, '/')) {
        error = exec_with_variant(name, target_argv, variant);
        report(name, variant, error);
        return error == ENOENT || error == ENOTDIR ? 127 : 126;
    }
    const char *search = getenv("PATH");
    if (!search) search = "/usr/local/bin:/bin:/usr/bin";
    const size_t name_length = strlen(name);
    int saw_eacces = 0;
    for (const char *entry = search;; ) {
        const char *end = strchr(entry, ':');
        const size_t length = end ? (size_t)(end - entry) : strlen(entry);
        char candidate[4096];
        if (length + 1 + name_length + 1 <= sizeof(candidate)) {
            if (length) {
                memcpy(candidate, entry, length);
                candidate[length] = '/';
                memcpy(candidate + length + 1, name, name_length + 1);
            } else {
                memcpy(candidate, name, name_length + 1);
            }
            error = exec_with_variant(candidate, target_argv, variant);
            if (error == EACCES) saw_eacces = 1;
            else if (error != ENOENT && error != ENOTDIR) {
                report(candidate, variant, error);
                return 126;
            }
        }
        if (!end) break;
        entry = end + 1;
    }
    if (saw_eacces) error = EACCES;
    report(name, variant, error);
    return error == EACCES ? 126 : 127;
}
