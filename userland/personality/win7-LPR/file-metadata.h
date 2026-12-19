#ifndef WIN7_LPR_FILE_METADATA_H
#define WIN7_LPR_FILE_METADATA_H

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>

enum { WIN7_GUEST_UID = 1000, WIN7_GUEST_GID = 1000 };

struct win7_permissions {
    uint32_t mode, uid, gid;
};

bool win7_metadata_init(void);
DWORD win7_metadata_read(HANDLE file, struct win7_permissions *permissions);
DWORD win7_metadata_write(HANDLE file, const struct win7_permissions *permissions);
DWORD win7_metadata_create(const wchar_t *path, ACCESS_MASK access, DWORD sharing,
                           bool directory, const struct win7_permissions *permissions, HANDLE *file);

#endif
