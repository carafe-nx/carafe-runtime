#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "registry_internal.h"

typedef struct RegistryOutput {
    char *data;
    size_t size;
    size_t capacity;
    RuntimeStatus status;
} RegistryOutput;

static void append(RegistryOutput *output, const char *data, size_t size)
{
    if (output->status != RUNTIME_STATUS_OK) {
        return;
    }
    if (size > REGISTRY_MAX_HIVE_BYTES - output->size) {
        output->status = RUNTIME_STATUS_LIMIT_REACHED;
        return;
    }
    size_t required = output->size + size + 1;
    if (required > output->capacity) {
        enum { INITIAL_SNAPSHOT_CAPACITY = 1024 };
        size_t capacity = output->capacity ? output->capacity : INITIAL_SNAPSHOT_CAPACITY;
        while (capacity < required) {
            capacity = capacity > REGISTRY_MAX_HIVE_BYTES / 2 ? REGISTRY_MAX_HIVE_BYTES + 1 : capacity * 2;
        }
        char *data_buffer = realloc(output->data, capacity);
        if (!data_buffer) {
            output->status = RUNTIME_STATUS_OUT_OF_MEMORY;
            return;
        }
        output->data = data_buffer;
        output->capacity = capacity;
    }
    memcpy(output->data + output->size, data, size);
    output->size += size;
    output->data[output->size] = '\0';
}

static void append_text(RegistryOutput *output, const char *text)
{
    append(output, text, strlen(text));
}

static void append_hex(RegistryOutput *output, uint64_t value, size_t digits)
{
    static const char alphabet[] = "0123456789abcdef";
    char buffer[sizeof(value) * 2];
    for (size_t index = digits; index; --index) {
        buffer[index - 1] = alphabet[value & 0x0f];
        value >>= 4;
    }
    append(output, buffer, digits);
}

static void append_escaped(RegistryOutput *output, uint16_t unit, const char *delimiters)
{
    if (unit < 0x20 || unit >= 0x7f) {
        append_text(output, "\\x");
        append_hex(output, unit, 4);
        return;
    }
    char character = (char)unit;
    if (unit == '\\' || strchr(delimiters, character)) {
        append_text(output, "\\");
    }
    append(output, &character, 1);
}

static void append_name(RegistryOutput *output, const uint16_t *name, size_t units, const char *delimiters)
{
    for (size_t index = 0; index < units && output->status == RUNTIME_STATUS_OK; ++index) {
        append_escaped(output, name[index], delimiters);
    }
}

static void append_path(RegistryOutput *output, const RegistryNode *base, const RegistryNode *node)
{
    if (node == base) {
        return;
    }
    if (node->parent != base) {
        append_path(output, base, node->parent);
        append_text(output, "\\\\");
    }
    append_name(output, node->name, node->name_size, "[]");
}

static void append_value_bytes(RegistryOutput *output, const RegistryValue *value)
{
    if (value->type == REGISTRY_REG_BINARY) {
        append_text(output, "hex:");
    } else {
        enum { MAX_VALUE_TYPE_DIGITS = 8 };
        char tag[sizeof("hex():") + MAX_VALUE_TYPE_DIGITS];
        int length = snprintf(tag, sizeof(tag), "hex(%" PRIx32 "):", value->type);
        if (length < 0 || (size_t)length >= sizeof(tag)) {
            output->status = RUNTIME_STATUS_INTERNAL_ERROR;
            return;
        }
        append(output, tag, (size_t)length);
    }
    enum { HEX_BYTES_PER_LINE = 20 };
    for (size_t index = 0; index < value->data_size && output->status == RUNTIME_STATUS_OK; ++index) {
        if (index) {
            append_text(output, index % HEX_BYTES_PER_LINE ? "," : ",\\\n  ");
        }
        append_hex(output, value->data[index], 2);
    }
}

static void append_value(RegistryOutput *output, const RegistryValue *value)
{
    if (value->name_size) {
        append_text(output, "\"");
        append_name(output, value->name, value->name_size, "\"");
        append_text(output, "\"=");
    } else {
        append_text(output, "@=");
    }
    if (value->type == REGISTRY_REG_DWORD && value->data_size == sizeof(uint32_t)) {
        append_text(output, "dword:");
        for (size_t index = sizeof(uint32_t); index; --index) {
            append_hex(output, value->data[index - 1], 2);
        }
    } else {
        append_value_bytes(output, value);
    }
    append_text(output, "\n");
}

static void append_subtree(RegistryOutput *output, const RegistryNode *base, const RegistryNode *node)
{
    if (output->status != RUNTIME_STATUS_OK || (node->flags & REGISTRY_KEY_VOLATILE) ||
        (node != base && node->hive_name)) {
        return;
    }
    append_text(output, "\n[");
    append_path(output, base, node);
    append_text(output, "]\n");
    if (node->last_write_time) {
        append_text(output, "#time=");
        append_hex(output, node->last_write_time, sizeof(node->last_write_time) * 2);
        append_text(output, "\n");
    }
    if (node->class_name) {
        append_text(output, "#class=\"");
        append_name(output, node->class_name, node->class_size, "\"");
        append_text(output, "\"\n");
    }
    if (node->flags & REGISTRY_KEY_CREATE_LINK) {
        append_text(output, "#link\n");
    }
    for (size_t index = 0; index < node->value_count && output->status == RUNTIME_STATUS_OK; ++index) {
        append_value(output, node->values[index]);
    }
    for (size_t index = 0; index < node->child_count && output->status == RUNTIME_STATUS_OK; ++index) {
        append_subtree(output, base, node->children[index]);
    }
}

RuntimeStatus registry_serialize_hive(const RegistryNode *base, char **data, size_t *size)
{
    RegistryOutput output = {0};
    append_text(&output, "WINE REGISTRY Version 2\n");
    append_subtree(&output, base, base);
    if (output.status != RUNTIME_STATUS_OK) {
        free(output.data);
        return output.status;
    }
    *data = output.data;
    *size = output.size;
    return RUNTIME_STATUS_OK;
}
