#include <stdlib.h>
#include <string.h>

#include "registry.h"

#include "protocol_objects_internal.h"

enum {
    WIRE_KEY_QUERY_VALUE = 1,
    WIRE_KEY_SET_VALUE = 2,
    WIRE_KEY_CREATE_SUB_KEY = 4,
    WIRE_KEY_ENUMERATE_SUB_KEYS = 8,
    WIRE_KEY_NOTIFY = 16,
    WIRE_REGISTRY_EVENT_MODIFY = 2,
    WIRE_DELETE_ACCESS = 0x10000,
};

#define WIRE_STATUS_KEY_DELETED UINT32_C(0xc000017c)
#define WIRE_STATUS_CANNOT_DELETE UINT32_C(0xc0000121)

static bool registry_access(uint32_t access, uint32_t required)
{
    const uint32_t all_rights = WIRE_GENERIC_ALL | WIRE_MAXIMUM_ALLOWED;
    if (access & (WIRE_GENERIC_READ | all_rights))
        access |= WIRE_KEY_QUERY_VALUE | WIRE_KEY_ENUMERATE_SUB_KEYS | WIRE_KEY_NOTIFY;
    if (access & (WIRE_GENERIC_WRITE | all_rights))
        access |= WIRE_KEY_SET_VALUE | WIRE_KEY_CREATE_SUB_KEY;
    if (access & all_rights)
        access |= WIRE_DELETE_ACCESS;
    return (access & required) == required;
}

static WineBridgeNtStatus get_registry_value(WireFrame *frame, const RegistryServerRequest *request)
{
    size_t capacity = frame->reply->capacity;
    if (capacity > SIZE_MAX - sizeof(RegistryServerReply))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    RegistryServerReply local;
    RegistryServerReply *output = capacity ? malloc(sizeof(*output) + capacity) : &local;
    if (!output)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    size_t written;
    WineBridgeNtStatus status = wire_call(frame, false, REGISTRY_OPCODE_QUERY_VALUE, request, sizeof(*request),
                                         output, sizeof(*output) + capacity, &written);
    if (status == WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL && written == sizeof(*output) && capacity &&
        output->value_size > capacity && output->value_size <= UINT32_MAX &&
        output->value_size <= SIZE_MAX - sizeof(*output)) {
        size_t required = output->value_size;
        RegistryServerReply *expanded = realloc(output, sizeof(*output) + required);
        if (!expanded) {
            free(output);
            return WINE_BRIDGE_STATUS_NO_MEMORY;
        }
        output = expanded;
        status = wire_call(frame, false, REGISTRY_OPCODE_QUERY_VALUE, request, sizeof(*request),
                           output, sizeof(*output) + required, &written);
    }
    if (written >= sizeof(*output) && output->value_size <= UINT32_MAX) {
        frame->output.get_key_value.type = (int32_t)output->value_type;
        frame->output.get_key_value.total = (uint32_t)output->value_size;
        if (status == WINE_BRIDGE_STATUS_SUCCESS && written - sizeof(*output) == output->value_size) {
            size_t copied = output->value_size < capacity ? output->value_size : capacity;
            if (copied)
                memcpy(frame->reply->data, output + 1, copied);
            frame->reply->size = copied;
        } else if (status == WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL && !capacity) {
            status = WINE_BRIDGE_STATUS_SUCCESS;
        }
    }
    if (capacity)
        free(output);
    if (status == WINE_BRIDGE_STATUS_INVALID_HANDLE) {
        frame->output.get_key_value.type = -1;
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    return status;
}

static RegistryInformation registry_information(bool value, uint32_t info_class)
{
    static const RegistryInformation keys[] = {
        REGISTRY_KEY_BASIC_INFORMATION, REGISTRY_KEY_NODE_INFORMATION, REGISTRY_KEY_FULL_INFORMATION,
        REGISTRY_KEY_NAME_INFORMATION, REGISTRY_KEY_CACHED_INFORMATION
    };
    static const RegistryInformation values[] = {
        REGISTRY_VALUE_BASIC_INFORMATION, REGISTRY_VALUE_FULL_INFORMATION, REGISTRY_VALUE_PARTIAL_INFORMATION
    };
    size_t count = value ? sizeof(values) / sizeof(*values) : sizeof(keys) / sizeof(*keys);
    return info_class < count ? (value ? values[info_class] : keys[info_class]) : REGISTRY_ENUMERATION;
}

static void encode_registry_information(WireFrame *frame, const RegistryServerReply *result, bool value)
{
    if (value) {
        size_t name_bytes = result->name_size < frame->reply->size ? result->name_size : frame->reply->size;
        frame->output.enum_key_value.type = result->value_type;
        frame->output.enum_key_value.total = (uint32_t)result->information_size;
        frame->output.enum_key_value.namelen = (uint32_t)name_bytes;
        return;
    }
    WireEnumKeyReply *output = &frame->output.enum_key;
    const RegistryKeyStatistics *statistics = &result->statistics;
    output->subkeys = (uint32_t)statistics->subkeys;
    output->max_subkey = (uint32_t)statistics->longest_subkey;
    output->max_class = (uint32_t)statistics->longest_class;
    output->values = (uint32_t)statistics->values;
    output->max_value = (uint32_t)statistics->longest_value;
    output->max_data = (uint32_t)statistics->largest_data;
    output->modif = statistics->last_write_time;
    output->total = (uint32_t)result->information_size;
    output->namelen = (uint32_t)result->name_size;
}

static WineBridgeNtStatus read_registry_information(WireFrame *frame, const RegistryServerRequest *request, bool value)
{
    enum { LOCAL_PAYLOAD_SIZE = 1024 };
    RegistryServerReply local;
    unsigned char storage[sizeof(local) + LOCAL_PAYLOAD_SIZE];
    const size_t capacity = frame->reply->capacity;
    if (capacity > SIZE_MAX - sizeof(local))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    unsigned char *buffer = capacity <= LOCAL_PAYLOAD_SIZE ? storage : malloc(sizeof(local) + capacity);
    if (!buffer)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    size_t written;
    WineBridgeNtStatus status = wire_call(frame, false, value ? REGISTRY_OPCODE_ENUM_VALUE : REGISTRY_OPCODE_ENUM_KEY,
        request, sizeof(*request), buffer, sizeof(local) + capacity, &written);
    if (status == WINE_BRIDGE_STATUS_SUCCESS && written < sizeof(local))
        status = WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    if (status == WINE_BRIDGE_STATUS_SUCCESS) {
        memcpy(&local, buffer, sizeof(local));
        frame->reply->size = written - sizeof(local);
        if (frame->reply->size)
            memcpy(frame->reply->data, buffer + sizeof(local), frame->reply->size);
        encode_registry_information(frame, &local, value);
    }
    if (buffer != storage)
        free(buffer);
    if (status == WINE_BRIDGE_STATUS_INVALID_HANDLE)
        return WIRE_STATUS_NO_MORE_ENTRIES;
    return status == WINE_BRIDGE_STATUS_INVALID_PARAMETER ? WIRE_STATUS_KEY_DELETED : status;
}

static WineBridgeNtStatus query_registry_information(WireFrame *frame, bool value)
{
    const WireEnumKeyRequest *input = value ? &frame->input.enum_key_value : &frame->input.enum_key;
    RegistryInformation information = registry_information(value, input->info_class);
    if (frame->data.size || information == REGISTRY_ENUMERATION)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    bool self = !value && input->index == -1;
    WireHandle key;
    RuntimeStatus status = wire_lookup(frame, input->hkey, WIRE_HANDLE_KEY, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint32_t access = value ? WIRE_KEY_QUERY_VALUE : WIRE_KEY_ENUMERATE_SUB_KEYS;
    if (!self && !registry_access(key.access, access))
        return WINE_BRIDGE_STATUS_ACCESS_DENIED;
    if (!self && input->index < 0)
        return WIRE_STATUS_NO_MORE_ENTRIES;
    const RegistryServerRequest request = {.key = key.native, .index = self ? SIZE_MAX : (size_t)input->index,
                                           .information = information};
    return read_registry_information(frame, &request, value);
}

static WineBridgeNtStatus registry_operation(WireFrame *frame, uint32_t cookie, uint32_t required,
                                            WineBridgeBytes name, RegistryServerRequest request)
{
    uint32_t opcode = frame->header->opcode;
    if (cookie) {
        WireHandle key;
        RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_KEY, &key);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (!registry_access(key.access, required))
            return WINE_BRIDGE_STATUS_ACCESS_DENIED;
        request.key = key.native;
    } else if (opcode != WIRE_CREATE_KEY && opcode != WIRE_OPEN_KEY) {
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    }

    uint16_t *characters;
    RuntimeStatus status = wire_utf16(name, &characters, &request.name.units);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    request.name.data = characters;
    request.name.encoding = REGISTRY_UTF16;
    RegistryServerReply reply;
    WineBridgeNtStatus answer;
    if (opcode == WIRE_CREATE_KEY || opcode == WIRE_OPEN_KEY) {
        answer = wire_call(frame, false, opcode, &request, sizeof(request), &reply, sizeof(reply), NULL);
        if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
            WireHandle handle = {
                .kind = WIRE_HANDLE_KEY, .native = reply.key.key,
                .access = opcode == WIRE_CREATE_KEY ? frame->input.create_key.access : frame->input.open_key.access
            };
            answer = wire_status(wire_publish(frame, handle, false, opcode == WIRE_CREATE_KEY ?
                                              &frame->output.create_key.hkey : &frame->output.open_key.hkey));
            if (answer == WINE_BRIDGE_STATUS_SUCCESS && opcode == WIRE_CREATE_KEY && !reply.key.created)
                answer = WIRE_STATUS_OBJECT_NAME_EXISTS;
        } else if (answer == WINE_BRIDGE_STATUS_INVALID_HANDLE) {
            answer = WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
        }
    } else if (opcode == WIRE_GET_KEY_VALUE) {
        answer = get_registry_value(frame, &request);
    } else {
        answer = wire_call(frame, false, opcode, &request, sizeof(request), NULL, 0, NULL);
    }
    free(characters);
    return answer;
}

static RuntimeStatus change_notification_event(ServerObject *event, bool signaled)
{
    SynchronizationEventRequest operation = {event, signaled ? SYNCHRONIZATION_SET_EVENT : SYNCHRONIZATION_RESET_EVENT};
    bool previous;
    return synchronization_operate_event(&operation, &previous);
}

WineBridgeNtStatus wire_object_registry_request(WireFrame *frame)
{
    switch (frame->header->opcode) {
    case WIRE_RENAME_KEY: {
        WineBridgeNtStatus status = registry_operation(frame, frame->argument.value, WIRE_DELETE_ACCESS, frame->data,
                                                      (RegistryServerRequest){0});
        return status == WINE_BRIDGE_STATUS_NAME_COLLISION ? WIRE_STATUS_CANNOT_DELETE : status;
    }
    case WIRE_SET_REGISTRY_NOTIFICATION: {
        if (frame->data.size)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        WireHandle key, event;
        RuntimeStatus status = wire_lookup(frame, frame->notification.key, WIRE_HANDLE_KEY, &key);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (!registry_access(key.access, WIRE_KEY_NOTIFY))
            return WINE_BRIDGE_STATUS_ACCESS_DENIED;
        status = wire_lookup(frame, frame->notification.event, WIRE_HANDLE_WAITABLE, &event);
        ServerObject *object = NULL;
        if (status == RUNTIME_STATUS_OK)
            status = processes_handle_lookup(frame->connection->runtime, wire_pid(frame), event.native,
                                             WIRE_REGISTRY_EVENT_MODIFY, &object);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        status = registry_watch_key(frame->connection->runtime, frame->connection->process, key.native,
                                    frame->notification.key, object, change_notification_event, frame->notification.subtree != 0,
                                    frame->notification.filter);
        server_object_release(object);
        if (status == RUNTIME_STATUS_OK &&
            wire_lookup(frame, frame->notification.key, WIRE_HANDLE_KEY, &key) != RUNTIME_STATUS_OK)
            registry_key_handle_closed(frame->connection->runtime, frame->connection->process, key.native,
                                       frame->notification.key);
        if (status == RUNTIME_STATUS_INVALID_ARGUMENT)
            return WINE_BRIDGE_STATUS_INVALID_HANDLE;
        return status == RUNTIME_STATUS_OK ? ASYNC_STATUS_PENDING : wire_status(status);
    }
    case WIRE_CREATE_KEY: {
        WireAttributes attributes;
        RuntimeStatus status = wire_attributes(frame->data, &attributes);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (attributes.remaining.size % sizeof(uint16_t))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        RegistryServerRequest request = {.options = frame->input.create_key.options, .data = attributes.remaining.data,
                                         .data_size = attributes.remaining.size};
        return registry_operation(frame, attributes.value.rootdir, WIRE_KEY_CREATE_SUB_KEY, attributes.name, request);
    }
    case WIRE_OPEN_KEY:
        return registry_operation(frame, frame->input.open_key.parent, 0, frame->data, (RegistryServerRequest){0});
    case WIRE_DELETE_KEY:
        return frame->data.size ? WINE_BRIDGE_STATUS_INVALID_PARAMETER :
            registry_operation(frame, frame->input.delete_key.hkey, WIRE_DELETE_ACCESS, frame->data,
                               (RegistryServerRequest){0});
    case WIRE_SET_KEY_VALUE: {
        size_t length = frame->input.set_key_value.namelen;
        if (length > frame->data.size)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        const uint8_t *data = frame->data.data;
        RegistryServerRequest request = {
            .type = (uint32_t)frame->input.set_key_value.type, .data = length < frame->data.size ? data + length : NULL,
            .data_size = frame->data.size - length
        };
        return registry_operation(frame, frame->input.set_key_value.hkey, WIRE_KEY_SET_VALUE,
                                  (WineBridgeBytes){data, length}, request);
    }
    case WIRE_GET_KEY_VALUE:
        return registry_operation(frame, frame->input.get_key_value.hkey, WIRE_KEY_QUERY_VALUE,
                                  frame->data, (RegistryServerRequest){0});
    case WIRE_ENUM_KEY:
    case WIRE_ENUM_KEY_VALUE:
        return query_registry_information(frame, frame->header->opcode == WIRE_ENUM_KEY_VALUE);
    default:
        return registry_operation(frame, frame->input.delete_key_value.hkey, WIRE_KEY_SET_VALUE,
                                  frame->data, (RegistryServerRequest){0});
    }
}
