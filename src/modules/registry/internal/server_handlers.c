#include <string.h>

#include "registry_internal.h"
#include "server_bus.h"

static RuntimeStatus enumerate_key(RegistryStore *store, const RegistryServerRequest *input,
                                    RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    if (input->information != REGISTRY_ENUMERATION)
        return registry_describe_key(store, input, output, payload, capacity);
    size_t width = input->options == REGISTRY_UTF16 ? sizeof(uint16_t) : 1;
    RegistryNameBuffer name = {payload, capacity / width, 0, (RegistryEncoding)input->options};
    RuntimeStatus status = registry_enum_key(store, input->key, input->index, &name, &output->key);
    output->name_size = name.size * width;
    return status;
}

static RuntimeStatus query_value(RegistryStore *store, const RegistryServerRequest *input,
                                  RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    RegistryValueBuffer value = {payload, capacity, 0, 0};
    RuntimeStatus status = registry_query_value(store, input->key, input->name, &value);
    output->value_size = value.size;
    output->value_type = value.type;
    return status;
}

static bool opcode_returns_payload(uint32_t opcode)
{
    switch (opcode) {
    case REGISTRY_OPCODE_CREATE_KEY:
    case REGISTRY_OPCODE_OPEN_KEY:
    case REGISTRY_OPCODE_LOAD_KEY:
    case REGISTRY_OPCODE_ENUM_KEY:
    case REGISTRY_OPCODE_QUERY_VALUE:
    case REGISTRY_OPCODE_ENUM_VALUE:
        return true;
    default:
        return false;
    }
}

static RuntimeStatus dispatch_operation(RegistryStore *store, uint32_t opcode, const RegistryServerRequest *input,
                                         RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    switch (opcode) {
    case REGISTRY_OPCODE_CREATE_KEY:
        return registry_create_class_key(store, input->key, input->name, input->options, input->data,
                                         input->data_size, &output->key);
    case REGISTRY_OPCODE_RENAME_KEY:
        return registry_rename_key(store, input->key, input->name);
    case REGISTRY_OPCODE_OPEN_KEY:
        return registry_open_key(store, input->key, input->name, input->options, &output->key);
    case REGISTRY_OPCODE_DELETE_KEY:
        return registry_delete_key(store, input->key);
    case REGISTRY_OPCODE_ENUM_KEY:
        return enumerate_key(store, input, output, payload, capacity);
    case REGISTRY_OPCODE_QUERY_VALUE:
        return query_value(store, input, output, payload, capacity);
    case REGISTRY_OPCODE_SET_VALUE:
        return registry_set_value(store, input->key, input->name, input->type, input->data, input->data_size);
    case REGISTRY_OPCODE_ENUM_VALUE:
        return registry_pack_value(store, input, output, payload, capacity);
    case REGISTRY_OPCODE_DELETE_VALUE:
        return registry_delete_value(store, input->key, input->name);
    case REGISTRY_OPCODE_FLUSH_KEY:
        return registry_flush_key(store, input->key);
    case REGISTRY_OPCODE_LOAD_KEY:
        return registry_load_key(store, input->key, input->name, input->hive_name, &output->key);
    case REGISTRY_OPCODE_UNLOAD_KEY:
        return registry_unload_key(store, input->key);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus handle_registry(RuntimeContext *context, GuestProcess *process,
                                     const ServerRequest *request, ServerReply *reply)
{
    if (request->size != sizeof(RegistryServerRequest)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    bool returns_payload = opcode_returns_payload(request->opcode);
    if (returns_payload && reply->capacity < sizeof(RegistryServerReply)) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    RegistryStore *store;
    RuntimeStatus status = registry_acquire_guest(context, process, &store);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    RegistryServerRequest input;
    RegistryServerReply output;
    memcpy(&input, request->data, sizeof(input));
    memset(&output, 0, sizeof(output));
    unsigned char *payload = returns_payload ? (unsigned char *)reply->data + sizeof(output) : NULL;
    size_t capacity = returns_payload ? reply->capacity - sizeof(output) : 0;
    status = dispatch_operation(store, request->opcode, &input, &output, payload, capacity);
    registry_store_release(store);
    if (returns_payload && (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_LIMIT_REACHED)) {
        memcpy(reply->data, &output, sizeof(output));
        reply->size = sizeof(output);
        if (status == RUNTIME_STATUS_OK) {
            if (input.information == REGISTRY_ENUMERATION) {
                reply->size += output.name_size + output.value_size;
            } else {
                reply->size += output.information_size < capacity ? output.information_size : capacity;
            }
        }
    }
    return status;
}

RuntimeStatus registry_register_handlers(ServerBus *bus)
{
    static const RegistryOpcode opcodes[] = {
        REGISTRY_OPCODE_CREATE_KEY, REGISTRY_OPCODE_OPEN_KEY, REGISTRY_OPCODE_DELETE_KEY, REGISTRY_OPCODE_ENUM_KEY,
        REGISTRY_OPCODE_SET_VALUE, REGISTRY_OPCODE_QUERY_VALUE, REGISTRY_OPCODE_ENUM_VALUE, REGISTRY_OPCODE_DELETE_VALUE,
        REGISTRY_OPCODE_FLUSH_KEY, REGISTRY_OPCODE_LOAD_KEY, REGISTRY_OPCODE_UNLOAD_KEY, REGISTRY_OPCODE_RENAME_KEY
    };
    for (size_t index = 0; index < sizeof(opcodes) / sizeof(*opcodes); ++index) {
        RuntimeStatus status = server_bus_register_handler(bus, opcodes[index], handle_registry);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}
