// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <personality/lpr_prctl.h>

int __wrap_prctl(int option, ...)
{
    va_list args;
    va_start(args, option);
    const char *path = (const void *)(uintptr_t)va_arg(args, unsigned long);
    char **argv = (void *)(uintptr_t)va_arg(args, unsigned long);
    char **envp = (void *)(uintptr_t)va_arg(args, unsigned long);
    const char *variant = (const void *)(uintptr_t)va_arg(args, unsigned long);
    va_end(args);

    const char *expected_variant = getenv("EXPECTED_VARIANT");
    const char *expected_path = getenv("EXPECTED_PATH");
    const char *expected_error = getenv("EXPECTED_ERROR");
    /* EXPECTED_SEQUENCE="path=errno;path=errno": the $PATH search, one
     * attempt per call in order; argv[0] stays the name the user typed. */
    static const char *sequence;
    if (!sequence) sequence = getenv("EXPECTED_SEQUENCE");
    if (sequence) {
        const char *equals = strchr(sequence, '=');
        assert(equals && option == PACHA_PR_EXEC_LPR);
        assert(strlen(path) == (size_t)(equals - sequence) &&
            memcmp(path, sequence, (size_t)(equals - sequence)) == 0);
        int error = atoi(equals + 1);
        const char *next = strchr(equals, ';');
        sequence = next ? next + 1 : equals + strlen(equals);
        assert(strcmp(argv[0], getenv("EXPECTED_ARGV0")) == 0 && !argv[1]);
        assert(envp == environ && !variant == !expected_variant);
        errno = error;
        return -1;
    }
    assert(expected_path && expected_error);
    assert(option == PACHA_PR_EXEC_LPR && strcmp(path, expected_path) == 0);
    assert(argv[0] == path && strcmp(argv[1], "--") == 0);
    assert(strcmp(argv[2], "--lpr") == 0 && strcmp(argv[3], "") == 0 && !argv[4]);
    assert(envp == environ);
    if (expected_variant) assert(variant && strcmp(variant, expected_variant) == 0);
    else assert(!variant);
    errno = atoi(expected_error);
    return errno ? -1 : 0;
}
