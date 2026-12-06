#include <string.h>
#include "file_system.h"

#include "frontend_abi_internal.h"

extern void horizon_trace(const char *format, ...);

NTSTATUS wine_frontend_open_image_section(const char *path, const UNICODE_STRING *name, HANDLE *section)
{
    HANDLE file;
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, (UNICODE_STRING *)name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS status = open_unix_file(&file, path, FILE_READ_DATA | SYNCHRONIZE, &attributes, FILE_ATTRIBUTE_NORMAL,
                                    FILE_SHARE_READ | FILE_SHARE_DELETE, FILE_OPEN,
                                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (status != STATUS_SUCCESS) {
        horizon_trace("[BOOT] open image %s: %08x", path, (unsigned int)status);
        return status;
    }
    status = NtCreateSection(section, SECTION_MAP_READ | SECTION_MAP_EXECUTE | SECTION_QUERY,
                             NULL, NULL, PAGE_EXECUTE_READ, SEC_IMAGE, file);
    NTSTATUS closed = NtClose(file);
    if (status != STATUS_SUCCESS)
        horizon_trace("[BOOT] create SEC_IMAGE %s: %08x", path, (unsigned int)status);
    return status == STATUS_SUCCESS ? closed : status;
}

NTSTATUS wine_frontend_map_image(const char *path, const UNICODE_STRING *name, ULONG_PTR limit,
                          HMODULE *out_module, SIZE_T *out_size)
{
    HANDLE section;
    NTSTATUS status = wine_frontend_open_image_section(path, name, &section);
    if (status != STATUS_SUCCESS)
        return status;
    status = NtMapViewOfSection(section, NtCurrentProcess(), (void **)out_module, limit, 0, NULL, out_size,
                                ViewShare, 0, PAGE_EXECUTE_READ);
    NTSTATUS closed = NtClose(section);
    if (!NT_SUCCESS(status) || !*out_module)
        return status ? status : STATUS_INVALID_ADDRESS;
    return closed;
}
