#include <stdlib.h>
#include <string.h>

#include "protocol_codec_internal.h"

struct WireObjectDirectory {
    WireObjectDirectory *next;
    WireObjectDirectory *parent;
    RuntimeContext *runtime;
    size_t references;
    const uint16_t *path;
    size_t units;
    bool named_objects_root;
};

#define OBJECT_DIRECTORY(path, named_objects_root) {NULL, NULL, NULL, 0, path, sizeof(path) / sizeof(uint16_t) - 1, named_objects_root}

static WireObjectDirectory builtin_object_directories[] = {
    OBJECT_DIRECTORY(u"\\", false),
    OBJECT_DIRECTORY(u"\\??", false),
    OBJECT_DIRECTORY(u"\\DosDevices", false),
    OBJECT_DIRECTORY(u"\\GLOBAL??", false),
    OBJECT_DIRECTORY(u"\\Device", false),
    OBJECT_DIRECTORY(u"\\Device\\NamedPipe", false),
    OBJECT_DIRECTORY(u"\\BaseNamedObjects", true),
    OBJECT_DIRECTORY(u"\\Sessions", false),
    OBJECT_DIRECTORY(u"\\Sessions\\0", false),
    OBJECT_DIRECTORY(u"\\Sessions\\0\\BaseNamedObjects", true),
    OBJECT_DIRECTORY(u"\\Sessions\\1", false),
    OBJECT_DIRECTORY(u"\\Sessions\\1\\BaseNamedObjects", true),
    OBJECT_DIRECTORY(u"\\KnownDlls", false),
    OBJECT_DIRECTORY(u"\\KnownDlls32", false),
    OBJECT_DIRECTORY(u"\\KnownDllsArm32", false),
    OBJECT_DIRECTORY(u"\\KernelObjects", false),
    OBJECT_DIRECTORY(u"\\NLS", false),
};

#undef OBJECT_DIRECTORY


static WireObjectDirectory *object_directories;

void wire_release_object_directory_locked(WireObjectDirectory *directory)
{
    while (directory && directory->runtime && !--directory->references) {
        WireObjectDirectory **slot = &object_directories;
        while (*slot != directory)
            slot = &(*slot)->next;
        *slot = directory->next;
        WireObjectDirectory *parent = directory->parent;
        free(directory);
        directory = parent;
    }
}

static uint16_t fold_object_character(uint16_t character, uint32_t attributes)
{
    return (attributes & WIRE_OBJ_CASE_INSENSITIVE) && character >= 'a' && character <= 'z' ?
           (uint16_t)(character - 'a' + 'A') : character;
}

static bool matches_directory(const WireObjectDirectory *directory, const uint16_t *path, size_t units,
                              uint32_t attributes)
{
    if (directory->units != units)
        return false;
    for (size_t index = 0; index < units; ++index)
        if (fold_object_character(path[index], attributes) != fold_object_character(directory->path[index], attributes))
            return false;
    return true;
}

static WireObjectDirectory *find_object_directory(RuntimeContext *runtime, const uint16_t *path, size_t units,
                                                  uint32_t attributes)
{
    for (size_t index = 0; index < sizeof(builtin_object_directories) / sizeof(*builtin_object_directories); ++index)
        if (matches_directory(&builtin_object_directories[index], path, units, attributes))
            return &builtin_object_directories[index];
    for (WireObjectDirectory *directory = object_directories; directory; directory = directory->next)
        if (directory->runtime == runtime && directory->units && matches_directory(directory, path, units, attributes))
            return directory;
    return NULL;
}

static WineBridgeNtStatus root_object_directory(WireFrame *frame, uint32_t cookie, WireObjectDirectory **out_directory)
{
    *out_directory = NULL;
    if (!cookie)
        return WINE_BRIDGE_STATUS_SUCCESS;
    const WireHandle *handle = wire_lookup_handle_locked(frame, cookie);
    if (!handle)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (handle->kind != WIRE_HANDLE_OBJECT_DIRECTORY)
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    *out_directory = handle->object_directory;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static bool valid_object_path(const uint16_t *path, size_t units)
{
    for (size_t index = 0; index < units; ++index)
        if (!path[index] || (path[index] == '\\' && index && (index + 1 == units || path[index - 1] == '\\')))
            return false;
    return true;
}

static WineBridgeNtStatus prepend_directory(const WireObjectDirectory *directory, uint16_t **path, size_t *units)
{
    if (!directory->units || *units >= WIRE_OBJECT_NAME_LIMIT / sizeof(**path) - directory->units)
        return WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
    const size_t prefix = directory->units + (directory->units > 1);
    uint16_t *qualified = malloc((prefix + *units) * sizeof(*qualified));
    if (!qualified)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    memcpy(qualified, directory->path, directory->units * sizeof(*qualified));
    qualified[prefix - 1] = '\\';
    memcpy(qualified + prefix, *path, *units * sizeof(*qualified));
    free(*path);
    *path = qualified;
    *units += prefix;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static size_t object_parent_units(const uint16_t *path, size_t units)
{
    while (units > 1 && path[--units] != '\\')
        ;
    return units ? units : 1;
}

typedef struct WireObjectDirectoryListing {
    WireFrame *frame;
    uint32_t skip, remaining;
    WineBridgeNtStatus status;
} WireObjectDirectoryListing;

static void append_object_directory_entry(WireObjectDirectoryListing *listing, const uint16_t *name,
                                          size_t name_units, const uint16_t *type, size_t type_units)
{
    if (!listing->remaining || listing->status == WIRE_STATUS_MORE_ENTRIES)
        return;
    if (listing->skip) {
        --listing->skip;
        return;
    }
    WireFrame *frame = listing->frame;
    WireGetDirectoryEntriesReply *output = &frame->output.get_directory_entries;
    uint32_t lengths[] = {(uint32_t)(name_units * sizeof(*name)), (uint32_t)(type_units * sizeof(*type))};
    uint32_t string_bytes = lengths[0] + lengths[1];
    enum { ENTRY_ALIGNMENT = 4 };
    size_t entry_size = (sizeof(lengths) + string_bytes + ENTRY_ALIGNMENT - 1) & ~(size_t)(ENTRY_ALIGNMENT - 1);
    output->total_length += string_bytes;
    if (entry_size > frame->reply->capacity - frame->reply->size) {
        listing->status = WIRE_STATUS_MORE_ENTRIES;
        return;
    }
    unsigned char *destination = (unsigned char *)frame->reply->data + frame->reply->size;
    memcpy(destination, lengths, sizeof(lengths));
    memcpy(destination + sizeof(lengths), name, lengths[0]);
    memcpy(destination + sizeof(lengths) + lengths[0], type, lengths[1]);
    memset(destination + sizeof(lengths) + string_bytes, 0, entry_size - sizeof(lengths) - string_bytes);
    frame->reply->size += entry_size;
    ++output->count;
    --listing->remaining;
    listing->status = WINE_BRIDGE_STATUS_SUCCESS;
}

static void append_subdirectory(WireObjectDirectoryListing *listing, const WireObjectDirectory *parent,
                                const WireObjectDirectory *child)
{
    static const uint16_t directory_type[] = u"Directory";
    if (child == parent || child->units <= parent->units ||
        object_parent_units(child->path, child->units) != parent->units ||
        (child->parent != parent && memcmp(parent->path, child->path, parent->units * sizeof(uint16_t))))
        return;
    size_t start = parent->units + (parent->units > 1);
    append_object_directory_entry(listing, child->path + start, child->units - start,
                                  directory_type, sizeof(directory_type) / sizeof(*directory_type) - 1);
}

static void append_dos_devices(WireObjectDirectoryListing *listing, const WireObjectDirectory *directory)
{
    enum { DRIVE_NAME_UNITS = 2 };
    static const uint16_t link_type[] = u"SymbolicLink";
    static const uint16_t drives[][DRIVE_NAME_UNITS] = {{'C', ':'}, {'Z', ':'}};
    static const uint16_t local_devices[] = u"\\??", dos_devices[] = u"\\DosDevices", global_devices[] = u"\\GLOBAL??";
    if (!matches_directory(directory, local_devices, sizeof(local_devices) / sizeof(*local_devices) - 1, 0) &&
        !matches_directory(directory, dos_devices, sizeof(dos_devices) / sizeof(*dos_devices) - 1, 0) &&
        !matches_directory(directory, global_devices, sizeof(global_devices) / sizeof(*global_devices) - 1, 0))
        return;
    for (size_t index = 0; index < sizeof(drives) / sizeof(*drives); ++index)
        append_object_directory_entry(listing, drives[index], DRIVE_NAME_UNITS, link_type,
                                      sizeof(link_type) / sizeof(*link_type) - 1);
}

WineBridgeNtStatus wire_list_object_directory(WireFrame *frame)
{
    enum { DIRECTORY_QUERY = 1 };
    const WireGetDirectoryEntriesRequest *request = &frame->input.get_directory_entries;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    wire_lock_handles();
    const WireHandle *handle = wire_lookup_handle_locked(frame, request->handle);
    WineBridgeNtStatus status;
    if (!handle) {
        status = WINE_BRIDGE_STATUS_INVALID_HANDLE;
    } else if (handle->kind != WIRE_HANDLE_OBJECT_DIRECTORY) {
        status = WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    } else if (!(handle->access & (DIRECTORY_QUERY | WIRE_GENERIC_READ | WIRE_GENERIC_ALL | WIRE_MAXIMUM_ALLOWED))) {
        status = WINE_BRIDGE_STATUS_ACCESS_DENIED;
    } else {
        const WireObjectDirectory *parent = handle->object_directory;
        WireObjectDirectoryListing listing = {frame, request->index, request->max_count, WIRE_STATUS_NO_MORE_ENTRIES};
        if (parent->units) {
            append_dos_devices(&listing, parent);
            for (size_t index = 0; index < sizeof(builtin_object_directories) / sizeof(*builtin_object_directories); ++index)
                append_subdirectory(&listing, parent, &builtin_object_directories[index]);
            for (const WireObjectDirectory *child = object_directories; child; child = child->next)
                if (child->parent == parent && child->runtime == frame->connection->runtime)
                    append_subdirectory(&listing, parent, child);
        }
        status = listing.status;
    }
    wire_unlock_handles();
    return status;
}

static WineBridgeNtStatus publish_directory(WireFrame *frame, WireObjectDirectory *directory, uint32_t access,
                                            uint32_t attributes, uint32_t *out_handle)
{
    WireHandle handle = {.kind = WIRE_HANDLE_OBJECT_DIRECTORY, .access = access,
                         .flags = wire_flags_from_attributes(attributes),
                         .object_directory = directory};
    RuntimeStatus status = wire_publish_handle_locked(frame, handle, out_handle);
    if (status == RUNTIME_STATUS_OK)
        wire_retain_object_directory_locked(directory);
    return wire_status(status);
}

static WineBridgeNtStatus create_object_directory(WireFrame *frame, WireObjectDirectory *parent,
                                                  const uint16_t *path, size_t units, uint32_t access,
                                                  uint32_t attributes, uint32_t *out_handle)
{
    WireObjectDirectory *directory = malloc(sizeof(*directory) + units * sizeof(*path));
    if (!directory)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    uint16_t *stored_path = (uint16_t *)(directory + 1);
    if (units)
        memcpy(stored_path, path, units * sizeof(*path));
    *directory = (WireObjectDirectory){.next = object_directories, .parent = parent, .path = stored_path,
                                       .units = units, .runtime = frame->connection->runtime};
    WineBridgeNtStatus status = publish_directory(frame, directory, access, attributes, out_handle);
    if (status != WINE_BRIDGE_STATUS_SUCCESS) {
        free(directory);
        return status;
    }
    object_directories = directory;
    if (parent && parent->runtime)
        ++parent->references;
    return status;
}

static WineBridgeNtStatus resolve_object_directory(WireFrame *frame, bool create, WireObjectDirectory *root,
                                                   uint16_t **path, size_t *units, uint32_t access,
                                                   uint32_t attributes, uint32_t *out_handle)
{
    if (!*units) {
        if (create && !root)
            return create_object_directory(frame, NULL, NULL, 0, access, attributes, out_handle);
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    if (!valid_object_path(*path, *units) || (((*path)[0] == '\\') == (root != NULL)))
        return WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
    WineBridgeNtStatus status = root ? prepend_directory(root, path, units) : WINE_BRIDGE_STATUS_SUCCESS;
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    RuntimeContext *runtime = frame->connection->runtime;
    WireObjectDirectory *directory = find_object_directory(runtime, *path, *units, attributes);
    if (directory) {
        if (create && !(attributes & WIRE_OBJ_OPENIF))
            return WINE_BRIDGE_STATUS_NAME_COLLISION;
        status = publish_directory(frame, directory, access, attributes, out_handle);
        return create && status == WINE_BRIDGE_STATUS_SUCCESS ? WIRE_STATUS_OBJECT_NAME_EXISTS : status;
    }
    WireObjectDirectory *parent = find_object_directory(runtime, *path, object_parent_units(*path, *units), attributes);
    if (!parent)
        return WIRE_STATUS_OBJECT_PATH_NOT_FOUND;
    if (!create)
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    return create_object_directory(frame, parent, *path, *units, access, attributes, out_handle);
}

WineBridgeNtStatus wire_object_directory(WireFrame *frame, bool create, uint32_t root, uint32_t access,
                                         uint32_t attributes, WineBridgeBytes name, uint32_t *out_handle)
{
    if (name.size >= WIRE_OBJECT_NAME_LIMIT)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint16_t *path;
    size_t units;
    RuntimeStatus parsed = wire_utf16(name, &path, &units);
    if (parsed != RUNTIME_STATUS_OK)
        return wire_status(parsed);
    wire_lock_handles();
    WireObjectDirectory *root_directory;
    WineBridgeNtStatus status = root_object_directory(frame, root, &root_directory);
    if (status == WINE_BRIDGE_STATUS_SUCCESS)
        status = resolve_object_directory(frame, create, root_directory, &path, &units, access, attributes, out_handle);
    wire_unlock_handles();
    free(path);
    return status;
}

WineBridgeNtStatus wire_scoped_name(WireFrame *frame, uint32_t root, uint32_t attributes, WineBridgeBytes name,
                                    uint16_t **out_name, size_t *out_units)
{
    if (name.size >= WIRE_OBJECT_NAME_LIMIT)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    RuntimeStatus parsed = wire_utf16(name, out_name, out_units);
    if (parsed != RUNTIME_STATUS_OK)
        return wire_status(parsed);
    wire_lock_handles();
    WireObjectDirectory *directory;
    WineBridgeNtStatus status = root_object_directory(frame, root, &directory);
    uint16_t *path = *out_name;
    size_t units = *out_units;
    if (status == WINE_BRIDGE_STATUS_SUCCESS && directory) {
        if (!units || path[0] == '\\' || !valid_object_path(path, units))
            status = WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
        else
            status = prepend_directory(directory, out_name, out_units);
    }
    path = *out_name;
    units = *out_units;
    if (status == WINE_BRIDGE_STATUS_SUCCESS && units > 1 && path[0] == '\\') {
        size_t parent_units = object_parent_units(path, units);
        directory = find_object_directory(frame->connection->runtime, path, parent_units, attributes);
        if (!directory) {
            status = WIRE_STATUS_OBJECT_PATH_NOT_FOUND;
        } else if (directory->named_objects_root) {
            *out_units -= parent_units + 1;
            memmove(path, path + parent_units + 1, *out_units * sizeof(*path));
        }
    }
    wire_unlock_handles();
    if (status != WINE_BRIDGE_STATUS_SUCCESS) {
        free(*out_name);
        *out_name = NULL;
        *out_units = 0;
    }
    return status;
}

WineBridgeNtStatus wire_qualify_object_name(WireFrame *frame, uint32_t root, WineBridgeBytes name,
                                           uint16_t **out_name, size_t *out_units)
{
    if (name.size >= WIRE_OBJECT_NAME_LIMIT)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    RuntimeStatus parsed = wire_utf16(name, out_name, out_units);
    if (parsed != RUNTIME_STATUS_OK)
        return wire_status(parsed);
    wire_lock_handles();
    WireObjectDirectory *directory;
    WineBridgeNtStatus status = root_object_directory(frame, root, &directory);
    if (status == WINE_BRIDGE_STATUS_SUCCESS && directory) {
        if (!*out_units || (*out_name)[0] == '\\' || !valid_object_path(*out_name, *out_units))
            status = WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
        else
            status = prepend_directory(directory, out_name, out_units);
    }
    wire_unlock_handles();
    if (status != WINE_BRIDGE_STATUS_SUCCESS) {
        free(*out_name);
        *out_name = NULL;
        *out_units = 0;
    }
    return status;
}


void wire_retain_object_directory_locked(WireObjectDirectory *directory)
{
    if (directory->runtime)
        ++directory->references;
}
