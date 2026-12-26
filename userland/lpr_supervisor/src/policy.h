#pragma once
#include "jobs.h"

int policy_sequence(uint32_t *sequence);
int policy_context(const char *text, char label[FILE_CONTEXT_BYTES]);
int policy_init(const char *context);
int policy_capsule(const struct file_credentials *ids);
int policy_check(const char *from, const char *to, const char *kind, const char *permission);
int policy_attribute(struct file_credentials *, int attr, int memory, bool threaded);
