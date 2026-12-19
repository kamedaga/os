#include "file-metadata.h"
#include <winternl.h>
#include <ntstatus.h>

typedef NTSTATUS (NTAPI *QueryEa)(HANDLE, PIO_STATUS_BLOCK, void *, ULONG, BOOLEAN,
                                  void *, ULONG, ULONG *, BOOLEAN);
typedef NTSTATUS (NTAPI *SetEa)(HANDLE, PIO_STATUS_BLOCK, void *, ULONG);
typedef ULONG (NTAPI *StatusToError)(NTSTATUS);

static QueryEa query_ea;
static SetEa set_ea;
static StatusToError status_to_error;
static __typeof__(&NtCreateFile) create_file;

#define PERMISSIONS_EA "PACHA.LINUX.PERMISSIONS"

struct ea_record {
    ULONG next;
    uint8_t flags, name_size;
    uint16_t value_size;
    char name[sizeof(PERMISSIONS_EA)];
    unsigned char value[sizeof(struct win7_permissions)];
};

bool win7_metadata_init(void)
{
    HMODULE native = GetModuleHandleA("ntdll.dll");
    if (!native) return false;
    query_ea = (QueryEa)GetProcAddress(native, "NtQueryEaFile");
    set_ea = (SetEa)GetProcAddress(native, "NtSetEaFile");
    status_to_error = (StatusToError)GetProcAddress(native, "RtlNtStatusToDosError");
    create_file = (__typeof__(create_file))GetProcAddress(native, "NtCreateFile");
    return query_ea && set_ea && status_to_error && create_file;
}

static struct ea_record encode_permissions(const struct win7_permissions *permissions)
{
    struct ea_record ea = {
        .name_size = sizeof(PERMISSIONS_EA) - 1,
        .value_size = sizeof(*permissions),
        .name = PERMISSIONS_EA,
    };
    __builtin_memcpy(ea.value, permissions, sizeof(*permissions));
    return ea;
}

DWORD win7_metadata_read(HANDLE file, struct win7_permissions *permissions)
{
    struct ea_query {
        ULONG next;
        uint8_t name_size;
        char name[sizeof(PERMISSIONS_EA)];
    } entry = {.name_size = sizeof(PERMISSIONS_EA) - 1, .name = PERMISSIONS_EA};
    struct ea_record ea;
    IO_STATUS_BLOCK io;
    NTSTATUS status = query_ea(file, &io, &ea, sizeof(ea), TRUE, &entry,
                               offsetof(struct ea_query, name) + sizeof(entry.name), NULL, TRUE);
    if (status == STATUS_NO_EAS_ON_FILE || status == STATUS_NONEXISTENT_EA_ENTRY ||
        status == STATUS_EAS_NOT_SUPPORTED) return ERROR_FILE_NOT_FOUND;
    if (status != 0) return status_to_error(status);
    if (ea.value_size == 0) return ERROR_FILE_NOT_FOUND;
    if (ea.name_size != sizeof(ea.name) - 1 || ea.value_size != sizeof(*permissions) ||
        io.Information < offsetof(struct ea_record, value) + sizeof(ea.value))
        return ERROR_INVALID_DATA;
    __builtin_memcpy(permissions, ea.value, sizeof(*permissions));
    return ERROR_SUCCESS;
}

DWORD win7_metadata_write(HANDLE file, const struct win7_permissions *permissions)
{
    struct ea_record ea = encode_permissions(permissions);
    IO_STATUS_BLOCK io;
    NTSTATUS status = set_ea(file, &io, &ea, offsetof(struct ea_record, value) + sizeof(ea.value));
    return status == 0 ? ERROR_SUCCESS : status_to_error(status);
}

DWORD win7_metadata_create(const wchar_t *path, ACCESS_MASK access, DWORD sharing,
                           bool directory, const struct win7_permissions *permissions, HANDLE *file)
{
    wchar_t native[MAX_PATH + 4] = L"\\??\\";
    size_t count = 0;
    while (count < MAX_PATH - 1 && path[count]) {
        native[4 + count] = path[count];
        ++count;
    }
    if (path[count]) return ERROR_FILENAME_EXCED_RANGE;
    native[4 + count] = 0;
    USHORT length = (USHORT)((4 + count) * sizeof(wchar_t));
    UNICODE_STRING name = {.Length = length, .MaximumLength = length + sizeof(wchar_t), .Buffer = native};
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    struct ea_record ea = encode_permissions(permissions);
    IO_STATUS_BLOCK io;
    NTSTATUS status = create_file(file, access | SYNCHRONIZE, &attributes, &io, NULL,
                                  directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL,
                                  sharing, FILE_CREATE, FILE_SYNCHRONOUS_IO_NONALERT |
                                  FILE_OPEN_REPARSE_POINT |
                                  (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE),
                                  &ea, offsetof(struct ea_record, value) + sizeof(ea.value));
    return status == 0 ? ERROR_SUCCESS : status_to_error(status);
}
