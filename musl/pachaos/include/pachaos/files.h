#pragma once
#include <stddef.h>
#include <stdint.h>

/* 起動構成から渡されたCALL端点を借用する。最初のファイル操作より前に設定する。 */
void pacha_files_init(int endpoint);

int __pacha_file_code(int fd, long offset, size_t length);
long __pacha_map_code(int fd, uintptr_t address, size_t length, int flags);
