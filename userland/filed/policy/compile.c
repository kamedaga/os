// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sepol/cil/cil.h>

/* Linux と同じ順序でクラスと初期 SID を生成する。使われなくなった
 * 初期 SID にも番号があるため、空き番号を詰めてはいけない。 */
struct security_class_mapping {
    const char *name;
    const char *permissions[33];
};

#include "classmap.h"
#include "initial_sid_to_string.h"

static void classes(FILE *out)
{
    for (const struct security_class_mapping *c = secclass_map; c->name; ++c) {
        fprintf(out, "(class %s (", c->name);
        for (unsigned i = 0; c->permissions[i]; ++i) {
            fprintf(out, " %s", c->permissions[i]);
        }
        fputs("))\n", out);
    }

    fputs("(classorder (", out);
    for (const struct security_class_mapping *c = secclass_map; c->name; ++c) {
        fprintf(out, " %s", c->name);
    }
    fputs("))\n", out);
}

static void initial_sids(FILE *out)
{
    size_t count = sizeof initial_sid_to_string / sizeof *initial_sid_to_string;
    for (size_t i = 1; i < count; ++i) {
        fprintf(out, "(sid sid%zu)\n", i);
        const char *name = initial_sid_to_string[i];
        const char *context = "file_context";
        if (name && !strcmp(name, "kernel")) {
            context = "kernel_context";
        } else if (name && !strcmp(name, "security")) {
            context = "security_context";
        }
        fprintf(out, "(sidcontext sid%zu %s)\n", i, context);
    }
    fputs("(sidorder (", out);
    for (size_t i = 1; i < count; ++i) {
        fprintf(out, " sid%zu", i);
    }
    fputs("))\n", out);
}

static int write_policy(const char *source, size_t size)
{
    cil_db_t *db;
    sepol_policydb_t *policy = NULL;
    void *image = NULL;
    size_t length = 0;
    int status = EXIT_FAILURE;

    cil_db_init(&db);
    if (cil_add_file(db, "storage.cil", source, size) || cil_compile(db)) {
        goto cleanup;
    }
    if (cil_build_policydb(db, &policy)) {
        goto cleanup;
    }
    if (sepol_policydb_to_image(NULL, policy, &image, &length)) {
        goto cleanup;
    }
    if (fwrite(image, 1, length, stdout) == length && !fflush(stdout)) {
        status = EXIT_SUCCESS;
    }

cleanup:
    free(image);
    if (policy) {
        sepol_policydb_free(policy);
    }
    cil_db_destroy(&db);
    return status;
}

int main(void)
{
    char *source = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&source, &size);
    if (!out) {
        return 1;
    }
    classes(out);
    initial_sids(out);

    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin))) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(out);
            free(source);
            return EXIT_FAILURE;
        }
    }
    if (fclose(out) || ferror(stdin)) {
        free(source);
        return EXIT_FAILURE;
    }

    int status = write_policy(source, size);
    free(source);
    return status;
}
