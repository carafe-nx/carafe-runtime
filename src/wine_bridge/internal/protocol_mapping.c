#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "protocol_internal.h"
#include "windowing.h"

_Static_assert(sizeof(WireCreateMappingRequest) == 40, "create_mapping request");
_Static_assert(sizeof(WireOpenMappingRequest) == 24, "open_mapping request");
_Static_assert(sizeof(WireMappingHandleReply) == 16, "mapping handle reply");
_Static_assert(sizeof(WireGetMappingInfoRequest) == 24, "get_mapping_info request");
_Static_assert(sizeof(WireGetMappingInfoReply) == 40, "get_mapping_info reply");
_Static_assert(sizeof(WireGetImageMapAddressRequest) == 16, "get_image_map_address request");
_Static_assert(sizeof(WireGetImageMapAddressReply) == 16, "get_image_map_address reply");
_Static_assert(sizeof(WireMapViewRequest) == 48, "map_view request");
_Static_assert(sizeof(WireMapImageViewRequest) == 48, "map_image_view request");
_Static_assert(sizeof(WireMappingAddressRequest) == 24, "mapping address request");
_Static_assert(sizeof(WireGetImageViewInfoReply) == 24, "get_image_view_info reply");
_Static_assert(sizeof(WireMappingRangeRequest) == 40, "committed range request");
_Static_assert(sizeof(WireGetMappingCommittedRangeReply) == 24, "committed range reply");
_Static_assert(sizeof(WireGetMappingFilenameReply) == 16, "get_mapping_filename reply");
_Static_assert(sizeof(MemoryImageInfo) == 96 && offsetof(MemoryImageInfo, features) == 66 &&
               offsetof(MemoryImageInfo, loader_flags) == 68, "pe_image_info payload");

enum {
    WIRE_SECTION_QUERY = 0x01,
    WIRE_SECTION_MAP_WRITE = 0x02,
    WIRE_SECTION_MAP_READ = 0x04,
    WIRE_SECTION_MAP_EXECUTE = 0x08,
    WIRE_SECTION_EXTEND_SIZE = 0x10,
    WIRE_SECTION_MAP_EXECUTE_EXPLICIT = 0x20,
    WIRE_GENERIC_EXECUTE = 0x20000000,
    WIRE_PROCESS_QUERY_INFORMATION = 0x0400
};

#define WIRE_SECTION_MAP_ACCESS (WIRE_SECTION_MAP_WRITE | WIRE_SECTION_MAP_READ | WIRE_SECTION_MAP_EXECUTE)
#define WIRE_STATUS_IMAGE_NOT_AT_BASE UINT32_C(0x40000003)
#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define WIRE_STATUS_NOT_MAPPED_VIEW UINT32_C(0xc0000019)
#define WIRE_STATUS_INVALID_FILE_FOR_SECTION UINT32_C(0xc0000020)
#define WIRE_STATUS_TYPE_MISMATCH UINT32_C(0xc0000024)
#define WIRE_STATUS_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_INVALID_IMAGE_FORMAT UINT32_C(0xc000007b)
#define WIRE_STATUS_FILE_INVALID UINT32_C(0xc0000098)
#define WIRE_STATUS_NOT_SAME_DEVICE UINT32_C(0xc00000d4)
#define WIRE_STATUS_INVALID_ADDRESS UINT32_C(0xc0000141)

static uint32_t section_access(uint32_t access)
{
    uint32_t rights = access & ~(WIRE_GENERIC_ALL | WIRE_GENERIC_READ | WIRE_GENERIC_WRITE |
                                 WIRE_GENERIC_EXECUTE | WIRE_MAXIMUM_ALLOWED);
    if (access & (WIRE_GENERIC_ALL | WIRE_MAXIMUM_ALLOWED))
        rights |= WIRE_SECTION_QUERY | WIRE_SECTION_MAP_ACCESS | WIRE_SECTION_EXTEND_SIZE |
                  WIRE_SECTION_MAP_EXECUTE_EXPLICIT;
    if (access & WIRE_GENERIC_READ)
        rights |= WIRE_SECTION_QUERY | WIRE_SECTION_MAP_READ;
    if (access & WIRE_GENERIC_WRITE)
        rights |= WIRE_SECTION_MAP_WRITE;
    if (access & WIRE_GENERIC_EXECUTE)
        rights |= WIRE_SECTION_MAP_EXECUTE;
    if (access & WIRE_SECTION_MAP_EXECUTE_EXPLICIT)
        rights |= WIRE_SECTION_MAP_EXECUTE;
    return rights;
}

static WineBridgeNtStatus reference_section(WireFrame *frame, uint32_t handle, uint32_t access, WireHandle *out)
{
    RuntimeStatus status = wire_reference_mapping(frame, handle, out);
    if (status != RUNTIME_STATUS_OK) {
        WireHandle other;
        if (status == RUNTIME_STATUS_NOT_FOUND)
            return wire_lookup(frame, handle, WIRE_HANDLE_ANY, &other) == RUNTIME_STATUS_OK ?
                   WIRE_STATUS_TYPE_MISMATCH : WINE_BRIDGE_STATUS_INVALID_HANDLE;
        return wire_status(status);
    }
    if (section_access(access) & ~out->access) {
        memory_mapping_release(out->mapping);
        return WINE_BRIDGE_STATUS_ACCESS_DENIED;
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus publish_mapping(WireFrame *frame, MemoryMappedSection *mapping, uint32_t access,
                                           uint32_t attributes, RuntimeStatus result)
{
    if (!mapping)
        return wire_status(result);
    WireHandle handle = {.kind = WIRE_HANDLE_MAPPING, .access = section_access(access), .mapping = mapping,
                         .flags = wire_flags_from_attributes(attributes)};
    RuntimeStatus status = wire_publish(frame, handle, false, &frame->mapping_output.handle.handle);
    if (status != RUNTIME_STATUS_OK) {
        memory_mapping_release(mapping);
        return wire_status(status);
    }
    return result == RUNTIME_STATUS_ALREADY_EXISTS ? WIRE_STATUS_OBJECT_NAME_EXISTS : WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus export_mapping_file(WireFrame *frame, const WireCreateMappingRequest *input,
                                               FileSystemDescriptor *file)
{
    WireHandle handle;
    if (wire_lookup(frame, input->file_handle, WIRE_HANDLE_ANY, &handle) != RUNTIME_STATUS_OK)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (handle.kind != WIRE_HANDLE_FILE)
        return WIRE_STATUS_TYPE_MISMATCH;
    return file_system_export_descriptor(frame->connection->runtime, frame->connection->process,
                                         handle.native, input->file_access, true, file);
}

static WineBridgeNtStatus create_mapping(WireFrame *frame)
{
    const WireCreateMappingRequest *input = &frame->mapping_input.create;
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if ((input->flags & MEMORY_SEC_IMAGE) && !input->file_handle)
        return WIRE_STATUS_INVALID_FILE_FOR_SECTION;
    uint16_t *name;
    size_t units;
    WineBridgeNtStatus answer = wire_scoped_name(frame, attributes.value.rootdir, attributes.value.attributes,
                                                 attributes.name, &name, &units);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    if (windowing_is_session_name(name, units, true)) {
        free(name);
        return WINE_BRIDGE_STATUS_NAME_COLLISION;
    }
    FileSystemDescriptor file = {.descriptor = -1, .access = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA};
    if (input->file_handle)
        answer = export_mapping_file(frame, input, &file);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        MemoryMappingCreate create = {
            .size = input->size, .flags = input->flags, .descriptor = file.descriptor, .name = {name, units},
            .descriptor_access = file.access,
            .file_name = {file.name, file.name_length}, .case_insensitive = attributes.value.attributes &
                WIRE_OBJ_CASE_INSENSITIVE, .open_existing = attributes.value.attributes & WIRE_OBJ_OPENIF
        };
        MemoryMappedSection *mapping = NULL;
        status = memory_mapping_create(frame->connection->runtime, &create, &mapping);
        if (file.descriptor >= 0 && close(file.descriptor)) {
            memory_mapping_release(mapping);
            answer = WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
        } else if (status == RUNTIME_STATUS_INVALID_ARGUMENT && (input->flags & MEMORY_SEC_IMAGE)) {
            answer = WIRE_STATUS_INVALID_IMAGE_FORMAT;
        } else {
            answer = publish_mapping(frame, mapping, input->access, attributes.value.attributes, status);
        }
    }
    free(file.name);
    free(name);
    return answer;
}

static WineBridgeNtStatus open_mapping(WireFrame *frame)
{
    const WireOpenMappingRequest *input = &frame->mapping_input.open;
    uint16_t *name;
    size_t units;
    WineBridgeNtStatus answer = wire_scoped_name(frame, input->rootdir, input->attributes, frame->data, &name, &units);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    uint32_t access = input->access;
    if (windowing_is_session_name(name, units, input->attributes & WIRE_OBJ_CASE_INSENSITIVE)) {
        const uint32_t session_rights = WIRE_SECTION_MAP_READ | WIRE_SECTION_QUERY;
        access = section_access(access & ~WIRE_MAXIMUM_ALLOWED);
        if (access & (WIRE_SECTION_MAP_WRITE | WIRE_SECTION_MAP_EXECUTE | WIRE_SECTION_EXTEND_SIZE)) {
            free(name);
            return WINE_BRIDGE_STATUS_ACCESS_DENIED;
        }
        if (input->access & WIRE_MAXIMUM_ALLOWED)
            access |= session_rights;
        status = windowing_ensure_session(frame->connection->runtime);
    }
    MemoryMappedSection *mapping;
    if (status == RUNTIME_STATUS_OK)
        status = memory_mapping_open(frame->connection->runtime, (MemoryMappingName){name, units},
                                     input->attributes & WIRE_OBJ_CASE_INSENSITIVE, &mapping);
    free(name);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_NAME_NOT_FOUND : wire_status(status);
    return publish_mapping(frame, mapping, access, input->attributes, status);
}

static RuntimeStatus mapping_context(WireFrame *frame, GuestProcess *process, GuestMemoryContext **out_context)
{
    RuntimeContext *runtime = frame->connection->runtime;
    return memory_context_get(runtime, processes_guest_memory_pid(process) ? process : NULL, out_context);
}

static WineBridgeNtStatus get_mapping_info(WireFrame *frame)
{
    const WireGetMappingInfoRequest *input = &frame->mapping_input.info;
    WireHandle handle;
    WineBridgeNtStatus answer = reference_section(frame, input->handle, input->access, &handle);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    MemoryMappingInfo info = memory_mapping_info(handle.mapping);
    WireGetMappingInfoReply *reply = &frame->mapping_output.info;
    reply->size = info.size;
    reply->flags = info.flags;
    if (info.flags & MEMORY_SEC_IMAGE) {
        GuestMemoryContext *context;
        if (mapping_context(frame, frame->connection->process, &context) == RUNTIME_STATUS_OK)
            (void)memory_mapping_image_address(context, handle.mapping, &info.image.map_address);
        size_t name_bytes = info.file_name.units * sizeof(*info.file_name.text);
        size_t image_bytes = sizeof(info.image) + (size_t)info.version_size;
        if (image_bytes + name_bytes > UINT32_MAX) {
            memory_mapping_release(handle.mapping);
            return WINE_BRIDGE_STATUS_NO_MEMORY;
        }
        reply->total = (uint32_t)(image_bytes + name_bytes);
        if (frame->reply->capacity >= sizeof(info.image)) {
            memcpy(frame->reply->data, &info.image, sizeof(info.image));
            frame->reply->size = sizeof(info.image);
            if (info.version_size && frame->reply->capacity >= image_bytes) {
                memcpy((uint8_t *)frame->reply->data + sizeof(info.image), info.version_data, info.version_size);
                frame->reply->size = image_bytes;
                reply->version_length = info.version_size;
            }
            if (name_bytes && frame->reply->capacity >= reply->total) {
                memcpy((uint8_t *)frame->reply->data + image_bytes, info.file_name.text, name_bytes);
                frame->reply->size = reply->total;
                reply->name_length = (uint32_t)name_bytes;
            }
        }
    }
    reply->shared_file = 0;
    if ((!input->access || (section_access(input->access) & WIRE_SECTION_MAP_ACCESS)) &&
        frame->reply->capacity >= reply->total) {
        answer = wire_status(wire_stage_mapping_fd(frame, input->handle, info.descriptor));
        if (answer == WINE_BRIDGE_STATUS_SUCCESS && (info.flags & MEMORY_SEC_IMAGE) &&
            (!input->access || (section_access(input->access) & (WIRE_SECTION_MAP_READ | WIRE_SECTION_MAP_WRITE)))) {
            MemoryMappedSection *shared = NULL;
            RuntimeStatus shared_status = memory_mapping_retain_shared(handle.mapping, &shared);
            if (shared_status == RUNTIME_STATUS_OK) {
                WireHandle shared_handle = {
                    .kind = WIRE_HANDLE_MAPPING,
                    .access = WIRE_SECTION_MAP_READ | WIRE_SECTION_MAP_WRITE,
                    .mapping = shared
                };
                shared_status = wire_publish(frame, shared_handle, false, &reply->shared_file);
                if (shared_status != RUNTIME_STATUS_OK) {
                    memory_mapping_release(shared);
                    answer = wire_status(shared_status);
                }
            } else if (shared_status != RUNTIME_STATUS_NOT_FOUND) {
                answer = wire_status(shared_status);
            }
        }
    }
    memory_mapping_release(handle.mapping);
    return answer;
}

WineBridgeNtStatus wine_wire_descriptor(WireFrame *frame)
{
    uint32_t cookie = frame->input.get_handle_fd.handle;
    WireHandle handle;
    RuntimeStatus status = wire_reference_mapping(frame, cookie, &handle);
    if (status != RUNTIME_STATUS_OK) {
        int stale;
        if (frame->mapping_fd_staged &&
            wine_bridge_take_fd(frame->connection, cookie, &stale) == RUNTIME_STATUS_OK && close(stale))
            return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
        if (wire_lookup(frame, cookie, WIRE_HANDLE_FILE, &handle) == RUNTIME_STATUS_OK &&
            !frame->connection->resolve_fd && !frame->connection->resolve_queued_fd)
            return wine_bridge_file_descriptor(frame->connection, &handle, cookie, &frame->output.get_handle_fd);
        return wine_wire_io(frame);
    }
    MemoryMappingInfo info = memory_mapping_info(handle.mapping);
    int staged;
    status = wine_bridge_take_fd(frame->connection, cookie, &staged);
    if (status == RUNTIME_STATUS_OK) {
        status = wine_bridge_queue_fd(frame->connection, cookie, staged);
        if (status != RUNTIME_STATUS_OK && close(staged))
            status = RUNTIME_STATUS_IO_ERROR;
    } else {
        status = wine_bridge_server_queue_fd(frame->connection, info.descriptor, cookie);
    }
    frame->output.get_handle_fd.type = WINE_BRIDGE_FD_FILE;
    if (handle.access & WIRE_SECTION_MAP_READ)
        frame->output.get_handle_fd.access |= info.descriptor_access & FILE_SYSTEM_READ_DATA;
    if (handle.access & WIRE_SECTION_MAP_WRITE)
        frame->output.get_handle_fd.access |= info.descriptor_access & FILE_SYSTEM_WRITE_DATA;
    memory_mapping_release(handle.mapping);
    return wire_status(status);
}

static WineBridgeNtStatus get_image_address(WireFrame *frame, GuestMemoryContext *context)
{
    WireHandle handle;
    WineBridgeNtStatus answer = reference_section(frame, frame->mapping_input.image_address.handle,
                                                 WIRE_SECTION_MAP_READ, &handle);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    RuntimeStatus status = memory_mapping_image_address(context, handle.mapping,
                                                        &frame->mapping_output.image_address.address);
    memory_mapping_release(handle.mapping);
    return wire_status(status);
}

static WineBridgeNtStatus register_view(WireFrame *frame, GuestMemoryContext *context, bool image)
{
    const WireMappingRequest *request = &frame->mapping_input;
    uint32_t mapping = image ? request->image.mapping : request->map.mapping;
    uint32_t access = image ? WIRE_SECTION_MAP_READ : request->map.access;
    uint64_t base = image ? request->image.base : request->map.base;
    uint64_t size = image ? request->image.size : request->map.size;
    uint64_t offset = image ? request->image.offset : request->map.start;
    GuestProcessRecord process;
    RuntimeStatus status = processes_guest_process_query(frame->connection->runtime, wire_pid(frame),
                                                          GUEST_CURRENT_PROCESS_HANDLE, &process);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireHandle handle;
    WineBridgeNtStatus answer = reference_section(frame, mapping, access, &handle);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    MemoryMappingInfo info = memory_mapping_info(handle.mapping);
    uint64_t limit = process.wow64_address_limit;
    bool native_image = image && info.image.machine == GUEST_MACHINE_ARM64 &&
                        request->image.machine == GUEST_MACHINE_ARM64;
    if (limit && !native_image && (base >= limit || size > limit - base)) {
        memory_mapping_release(handle.mapping);
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    status = memory_mapping_register(context, handle.mapping, base, size, offset, image);
    memory_mapping_release(handle.mapping);
    if (status == RUNTIME_STATUS_OK && image && (base < offset || base - offset != info.image.base))
        return WIRE_STATUS_IMAGE_NOT_AT_BASE;
    return wire_status(status);
}

static WineBridgeNtStatus register_builtin(WireFrame *frame, GuestMemoryContext *context)
{
    MemoryImageInfo image;
    if (frame->data.size < sizeof(image))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&image, frame->data.data, sizeof(image));
    WineBridgeBytes data = {(const uint8_t *)frame->data.data + sizeof(image), frame->data.size - sizeof(image)};
    uint16_t *name;
    size_t units;
    RuntimeStatus status = wire_utf16(data, &name, &units);
    if (status == RUNTIME_STATUS_OK)
        status = memory_mapping_register_builtin(context, &image, (MemoryMappingName){name, units});
    free(name);
    return wire_status(status);
}

static WineBridgeNtStatus query_view(WireFrame *frame, bool filename)
{
    const WireMappingAddressRequest *request = &frame->mapping_input.address;
    GuestProcess *process = frame->connection->process;
    ServerObject *reference = NULL;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (request->process != WIRE_CURRENT_PROCESS) {
        WireHandle handle;
        status = wire_lookup(frame, request->process, WIRE_HANDLE_PROCESS, &handle);
        if (status != RUNTIME_STATUS_OK)
            return WINE_BRIDGE_STATUS_INVALID_HANDLE;
        if (!(handle.access & (WIRE_PROCESS_QUERY_INFORMATION | WIRE_GENERIC_ALL)))
            return WINE_BRIDGE_STATUS_ACCESS_DENIED;
        status = processes_guest_process_reference(frame->connection->runtime, wire_pid(frame), handle.native,
                                                   &process, &reference);
    }
    GuestMemoryContext *context;
    if (status == RUNTIME_STATUS_OK)
        status = mapping_context(frame, process, &context);
    uint64_t base, size;
    MemoryMappedSection *mapping = NULL;
    if (status == RUNTIME_STATUS_OK)
        status = memory_mapping_lookup(context, request->address, &mapping, &base, &size);
    if (reference)
        server_object_release(reference);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_ADDRESS : wire_status(status);
    MemoryMappingInfo info = memory_mapping_info(mapping);
    WineBridgeNtStatus answer = WINE_BRIDGE_STATUS_SUCCESS;
    if (filename) {
        size_t length = info.file_name.units * sizeof(*info.file_name.text);
        frame->mapping_output.filename.length = (uint32_t)length;
        if (!length)
            answer = WIRE_STATUS_FILE_INVALID;
        else if (length > frame->reply->capacity)
            answer = WIRE_STATUS_BUFFER_OVERFLOW;
        else {
            memcpy(frame->reply->data, info.file_name.text, length);
            frame->reply->size = length;
        }
    } else if (info.flags & MEMORY_SEC_IMAGE) {
        frame->mapping_output.image_view.base = base;
        frame->mapping_output.image_view.size = size;
    } else {
        answer = WIRE_STATUS_INVALID_ADDRESS;
    }
    memory_mapping_release(mapping);
    return answer;
}

static WineBridgeNtStatus query_committed_range(WireFrame *frame, GuestMemoryContext *context)
{
    const WireMappingRangeRequest *request = &frame->mapping_input.range;
    WireGetMappingCommittedRangeReply *reply = &frame->mapping_output.committed_range;
    bool committed;
    RuntimeStatus status = memory_mapping_committed_range(context, request->base, request->offset,
                                                          &reply->size, &committed);
    if (status == RUNTIME_STATUS_OK)
        reply->committed = committed;
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_NOT_MAPPED_VIEW : wire_status(status);
}

static WineBridgeNtStatus compare_views(WireFrame *frame, GuestMemoryContext *context)
{
    const WireMappingRangeRequest *request = &frame->mapping_input.range;
    MemoryMappedSection *first = NULL, *second = NULL;
    bool equal = memory_mapping_lookup(context, request->base, &first, NULL, NULL) == RUNTIME_STATUS_OK &&
        memory_mapping_lookup(context, request->offset, &second, NULL, NULL) == RUNTIME_STATUS_OK &&
        memory_mapping_same_file(first, second);
    memory_mapping_release(second);
    memory_mapping_release(first);
    return equal ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_DEVICE;
}

WineBridgeNtStatus wine_wire_mapping(WireFrame *frame)
{
    switch (frame->header->opcode) {
    case WIRE_CREATE_MAPPING: return create_mapping(frame);
    case WIRE_OPEN_MAPPING: return open_mapping(frame);
    case WIRE_GET_MAPPING_INFO: return get_mapping_info(frame);
    case WIRE_GET_MAPPING_FILENAME: return query_view(frame, true);
    case WIRE_GET_IMAGE_VIEW_INFO: return query_view(frame, false);
    default: break;
    }
    GuestMemoryContext *context;
    RuntimeStatus status = mapping_context(frame, frame->connection->process, &context);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    switch (frame->header->opcode) {
    case WIRE_GET_IMAGE_MAP_ADDRESS: return get_image_address(frame, context);
    case WIRE_MAP_VIEW: return register_view(frame, context, false);
    case WIRE_MAP_IMAGE_VIEW: return register_view(frame, context, true);
    case WIRE_MAP_BUILTIN_VIEW: return register_builtin(frame, context);
    case WIRE_UNMAP_VIEW:
        status = memory_mapping_unregister(context, frame->mapping_input.address.address);
        break;
    case WIRE_GET_MAPPING_COMMITTED_RANGE: return query_committed_range(frame, context);
    case WIRE_ADD_MAPPING_COMMITTED_RANGE:
        status = memory_mapping_commit_range(context, frame->mapping_input.range.base,
                                             frame->mapping_input.range.offset, frame->mapping_input.range.size);
        break;
    case WIRE_IS_SAME_MAPPING: return compare_views(frame, context);
    default: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_NOT_MAPPED_VIEW : wire_status(status);
}
