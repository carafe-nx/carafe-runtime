#include <string.h>

#include "memory_internal.h"

enum { MEMORY_SECTION_OBJECT_TYPE = MEMORY_SERVER_CREATE_SECTION };

static void destroy_section(ServerObject *object)
{
    memory_report_cleanup(memory_section_release(server_object_data(object)));
}

static const ServerObjectOps section_operations = {.destroy = destroy_section};

static bool read_payload(const ServerRequest *request, void *destination, size_t size)
{
    if (!request->data || request->size != size)
        return false;
    memcpy(destination, request->data, size);
    return true;
}

static bool fits_reply(const ServerReply *reply, size_t size)
{
    return reply->data && reply->capacity >= size;
}

static void write_payload(ServerReply *reply, const void *payload, size_t size)
{
    memcpy(reply->data, payload, size);
    reply->size = size;
}

static RuntimeStatus publish_section(GuestMemoryContext *context, SectionObject *section, ServerHandle *out_handle)
{
    ServerObject *object;
    RuntimeStatus status = server_object_create(MEMORY_SECTION_OBJECT_TYPE, &section_operations, section, &object);
    if (status != RUNTIME_STATUS_OK) {
        memory_report_cleanup(memory_section_release(section));
        return status;
    }
    status = handle_table_allocate(context->handles, object, out_handle);
    server_object_release(object);
    return status;
}

static RuntimeStatus create_section(GuestMemoryContext *context, const ServerRequest *request, ServerReply *reply)
{
    MemoryServerSectionCreate input;
    ServerHandle handle;
    if (!read_payload(request, &input, sizeof(input)) || !fits_reply(reply, sizeof(handle)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    SectionObject *section;
    RuntimeContext *runtime = context->state->runtime;
    RuntimeStatus status = input.file == SERVER_HANDLE_INVALID
        ? memory_section_create(runtime, input.size, input.maximum_protection, &section)
        : memory_section_create_file(runtime, context->process, input.file, input.size,
                                     input.maximum_protection, &section);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = publish_section(context, section, &handle);
    if (status == RUNTIME_STATUS_OK)
        write_payload(reply, &handle, sizeof(handle));
    return status;
}

static RuntimeStatus section_info(GuestMemoryContext *context, const ServerRequest *request, ServerReply *reply)
{
    ServerHandle handle;
    if (!read_payload(request, &handle, sizeof(handle)) || !fits_reply(reply, sizeof(MemoryServerSectionInfo)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ServerObject *object;
    RuntimeStatus status = handle_table_lookup(context->handles, handle, MEMORY_SECTION_OBJECT_TYPE, &object);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const SectionObject *section = server_object_data(object);
    MemoryServerSectionInfo result;
    memset(&result, 0, sizeof(result));
    result.size = section->size;
    result.maximum_protection = section->maximum_protection;
    write_payload(reply, &result, sizeof(result));
    server_object_release(object);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus map_section_view(GuestMemoryContext *context, const ServerRequest *request, ServerReply *reply)
{
    MemoryServerMapView input;
    if (!read_payload(request, &input, sizeof(input)) || !fits_reply(reply, sizeof(MemoryView)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ServerObject *object;
    RuntimeStatus status = handle_table_lookup(context->handles, input.section, MEMORY_SECTION_OBJECT_TYPE, &object);
    if (status != RUNTIME_STATUS_OK)
        return status;
    MemoryView result;
    status = memory_section_map(context, server_object_data(object), &input.placement,
                                input.offset, input.size, input.protection, &result);
    if (status == RUNTIME_STATUS_OK)
        write_payload(reply, &result, sizeof(result));
    server_object_release(object);
    return status;
}

static RuntimeStatus unmap_section_view(GuestMemoryContext *context, const ServerRequest *request)
{
    uint64_t address;
    if (!read_payload(request, &address, sizeof(address)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return memory_section_unmap(context, address);
}

static RuntimeStatus allocate_memory(GuestMemoryContext *context, const ServerRequest *request, ServerReply *reply)
{
    MemoryAllocationRequest input;
    MemoryView result;
    if (!read_payload(request, &input, sizeof(input)) || !fits_reply(reply, sizeof(result)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = memory_allocate(context, &input, &result);
    if (status == RUNTIME_STATUS_OK)
        write_payload(reply, &result, sizeof(result));
    return status;
}

static RuntimeStatus protect_memory(GuestMemoryContext *context, const ServerRequest *request)
{
    MemoryServerProtect input;
    if (!read_payload(request, &input, sizeof(input)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return memory_protect(context, input.view, input.protection);
}

static RuntimeStatus release_memory(GuestMemoryContext *context, const ServerRequest *request)
{
    MemoryView view;
    if (!read_payload(request, &view, sizeof(view)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return memory_release(context, view);
}

static RuntimeStatus handle_memory_request(RuntimeContext *runtime, GuestProcess *process,
                                           const ServerRequest *request, ServerReply *reply)
{
    GuestMemoryContext *context;
    RuntimeStatus status = memory_context_get(runtime, process, &context);
    if (status != RUNTIME_STATUS_OK)
        return status;
    switch (request->opcode) {
    case MEMORY_SERVER_CREATE_SECTION:
        return create_section(context, request, reply);
    case MEMORY_SERVER_SECTION_INFO:
        return section_info(context, request, reply);
    case MEMORY_SERVER_MAP_VIEW:
        return map_section_view(context, request, reply);
    case MEMORY_SERVER_UNMAP_VIEW:
        return unmap_section_view(context, request);
    case MEMORY_SERVER_ALLOCATE:
        return allocate_memory(context, request, reply);
    case MEMORY_SERVER_PROTECT:
        return protect_memory(context, request);
    case MEMORY_SERVER_RELEASE:
        return release_memory(context, request);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

RuntimeStatus memory_register_server(ServerBus *bus)
{
    static const uint32_t opcodes[] = {
        MEMORY_SERVER_CREATE_SECTION, MEMORY_SERVER_SECTION_INFO, MEMORY_SERVER_MAP_VIEW, MEMORY_SERVER_UNMAP_VIEW,
        MEMORY_SERVER_ALLOCATE, MEMORY_SERVER_PROTECT, MEMORY_SERVER_RELEASE
    };
    for (size_t index = 0; index < sizeof(opcodes) / sizeof(*opcodes); ++index) {
        RuntimeStatus status = server_bus_register_handler(bus, opcodes[index], handle_memory_request);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}
