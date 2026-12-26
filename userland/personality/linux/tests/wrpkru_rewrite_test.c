/* lpr_patch_scan_wrpkru (ISOLATION.md "Guest executable memory"). */
#include <stdio.h>
#include <string.h>
#include "patch_scan.h"

static int failures;
static void check(int condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static int has_wrpkru(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i + 3 <= n; ++i)
        if (b[i] == 0x0f && b[i + 1] == 0x01 && b[i + 2] == 0xef) return 1;
    return 0;
}

static void expect_rewrite(const char *name, const uint8_t *in, size_t n,
    const uint8_t *want, uint64_t want_count)
{
    uint8_t b[64];
    memcpy(b, in, n);
    uint64_t rewritten = 99;
    const int status = lpr_patch_scan_wrpkru(b, n, &rewritten);
    char what[128];
    snprintf(what, sizeof(what), "%s: status", name);
    check(status == 0, what);
    snprintf(what, sizeof(what), "%s: count", name);
    check(rewritten == want_count, what);
    snprintf(what, sizeof(what), "%s: bytes", name);
    check(memcmp(b, want, n) == 0 && !has_wrpkru(b, n), what);
}

static void expect_refused(const char *name, const uint8_t *in, size_t n)
{
    uint8_t b[64];
    memcpy(b, in, n);
    uint64_t rewritten = 99;
    const int status = lpr_patch_scan_wrpkru(b, n, &rewritten);
    char what[128];
    snprintf(what, sizeof(what), "%s: left in place", name);
    check(status == 1 && rewritten == 0 && memcmp(b, in, n) == 0, what);
}

int main(void)
{
    /* libQt6Gui: jmp +0x0f; add %ebp,%edi; ret. */
    const uint8_t qt[] = { 0x90, 0x90, 0xeb, 0x0f, 0x01, 0xef, 0xc3 };
    const uint8_t qt_want[] = { 0x90, 0x90, 0xeb, 0x0f, 0x03, 0xfd, 0xc3 };
    expect_rewrite("qt", qt, sizeof(qt), qt_want, 1);
    /* librav1e: sar $0x0f,%ebp; add %ebp,%edi; ret. */
    const uint8_t rav1e[] = { 0x48, 0x89, 0xe5, 0xc1, 0xfd, 0x0f, 0x01, 0xef, 0xc3 };
    const uint8_t rav1e_want[] = { 0x48, 0x89, 0xe5, 0xc1, 0xfd, 0x0f, 0x03, 0xfd, 0xc3 };
    expect_rewrite("rav1e", rav1e, sizeof(rav1e), rav1e_want, 1);
    /* The range starting at the 01: no decode path can place the 0F. */
    const uint8_t at_start[] = { 0x0f, 0x01, 0xef, 0xc3 };
    expect_refused("leading", at_start, sizeof(at_start));
    /* A real gate: xor %ecx,%ecx; xor %edx,%edx; wrpkru; ret. */
    const uint8_t gate[] = { 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xef, 0xc3 };
    expect_refused("wrpkru", gate, sizeof(gate));
    /* Inside an immediate: mov $0x00ef010f,%eax; ret. */
    const uint8_t immediate[] = { 0xb8, 0x0f, 0x01, 0xef, 0x00, 0xc3 };
    expect_refused("immediate", immediate, sizeof(immediate));
    uint8_t copy[sizeof gate];
    memcpy(copy, gate, sizeof gate);
    check(!lpr_trap_wrpkru(copy, sizeof gate) && copy[4] == 0xcc &&
          !has_wrpkru(copy, sizeof gate), "guest instruction trapped");
    memcpy(copy, immediate, sizeof immediate);
    check(lpr_trap_wrpkru(copy, sizeof immediate) == 1 &&
          !memcmp(copy, immediate, sizeof immediate), "ambiguous bytes refused");
    /* Nothing to do. */
    const uint8_t clean[] = { 0x31, 0xc0, 0xc3 };
    expect_rewrite("clean", clean, sizeof(clean), clean, 0);
    if (failures) return 1;
    puts("lpr_patch_scan_wrpkru PASS");
    return 0;
}
