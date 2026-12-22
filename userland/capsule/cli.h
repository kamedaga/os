#pragma once
#include "../sessiond/include/plan.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

_Noreturn void fail(const char *text);
void copy_name(char *dst, const char *name);
void load_config(const char *path);
struct cap_image *add_service(const char *name, const char *path);
void pack_program(void);
extern struct cap_plan *plan;
extern size_t used;
