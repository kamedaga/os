#pragma once
#include <stddef.h>
#include <stdint.h>

/* 成功時に限り、必要ならmalloc済みのELFを再配置後のイメージに交換する。 */
int prepare_root_elf(unsigned char **image, size_t *size, uint64_t *bias);
