#include <string.h>

#include "registry_internal.h"

typedef struct RegistryInput {
    const unsigned char *cursor;
    const unsigned char *end;
} RegistryInput;

typedef struct RegistryByteBuffer {
    unsigned char *data;
    size_t size;
    size_t capacity;
} RegistryByteBuffer;

static bool read_line(RegistryInput *input, RegistryInput *line)
{
    if (input->cursor == input->end) {
        return false;
    }
    const unsigned char *end = memchr(input->cursor, '\n', (size_t)(input->end - input->cursor));
    *line = (RegistryInput){input->cursor, end ? end : input->end};
    input->cursor = end ? end + 1 : input->end;
    if (line->cursor < line->end && line->end[-1] == '\r') {
        --line->end;
    }
    return true;
}

static void skip_space(RegistryInput *input)
{
    while (input->cursor < input->end && (*input->cursor == ' ' || *input->cursor == '\t')) {
        ++input->cursor;
    }
}

static bool consume(RegistryInput *input, const char *token)
{
    size_t length = strlen(token);
    if ((size_t)(input->end - input->cursor) < length || memcmp(input->cursor, token, length)) {
        return false;
    }
    input->cursor += length;
    return true;
}

static bool line_finished(RegistryInput *line)
{
    skip_space(line);
    return line->cursor == line->end || *line->cursor == ';';
}

static bool read_number(RegistryInput *text, uint64_t *number, unsigned radix, unsigned limit)
{
    unsigned digits = 0;
    *number = 0;
    while (digits < limit && text->cursor < text->end) {
        int digit = registry_hex_digit(*text->cursor);
        if (digit < 0 || (unsigned)digit >= radix) {
            break;
        }
        *number = *number * radix + (unsigned)digit;
        ++text->cursor;
        ++digits;
    }
    return digits != 0;
}

static RuntimeStatus read_escape(RegistryInput *line, uint32_t *character)
{
    if (line->cursor == line->end) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    static const char escape_names[] = "abefnrtv";
    static const unsigned char escape_values[] = {'\a', '\b', 0x1b, '\f', '\n', '\r', '\t', '\v'};
    const unsigned char next = *line->cursor;
    if (next >= '0' && next <= '7') {
        uint64_t number;
        if (!read_number(line, &number, 8, 3)) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        *character = (uint32_t)number;
        return RUNTIME_STATUS_OK;
    }
    if (next == 'x') {
        uint64_t number;
        ++line->cursor;
        *character = read_number(line, &number, 16, 4) ? (uint32_t)number : 'x';
        return RUNTIME_STATUS_OK;
    }
    const char *escape = next ? strchr(escape_names, next) : NULL;
    if (escape) {
        *character = escape_values[escape - escape_names];
        ++line->cursor;
        return RUNTIME_STATUS_OK;
    }
    return registry_decode_utf8(&line->cursor, (size_t)(line->end - line->cursor), character);
}

static RuntimeStatus read_string(RegistryInput *line, unsigned char delimiter, uint16_t **text, size_t *length)
{
    size_t available = (size_t)(line->end - line->cursor);
    uint16_t *wide = malloc((available + 1) * sizeof(*wide));
    if (!wide) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    size_t units = 0;
    while (line->cursor < line->end && *line->cursor != delimiter) {
        uint32_t character;
        RuntimeStatus status;
        if (consume(line, "\\")) {
            status = read_escape(line, &character);
        } else {
            status = registry_decode_utf8(&line->cursor, (size_t)(line->end - line->cursor), &character);
        }
        if (status != RUNTIME_STATUS_OK) {
            free(wide);
            return status;
        }
        units += registry_encode_utf16(character, wide + units);
    }
    if (line->cursor == line->end) {
        free(wide);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ++line->cursor;
    wide[units] = 0;
    *text = wide;
    *length = units;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_key(RegistryStore *store, RegistryNode *base, RegistryInput line, RegistryNode **current)
{
    size_t units;
    uint16_t *name;
    RuntimeStatus status = read_string(&line, ']', &name, &units);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    RegistryWide path = {name, units};
    if (units > REGISTRY_MAX_PATH_UNITS || !registry_wide_valid(path)) {
        free(name);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    skip_space(&line);
    uint64_t seconds = 0;
    bool has_timestamp = read_number(&line, &seconds, 10, 10);
    if (!line_finished(&line)) {
        free(name);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    status = registry_make_path(store, base, path, 0, current);
    if (status == RUNTIME_STATUS_OK && has_timestamp) {
        const uint64_t windows_epoch_offset = UINT64_C(116444736000000000);
        const uint64_t windows_ticks_per_second = UINT64_C(10000000);
        (*current)->last_write_time = windows_epoch_offset + seconds * windows_ticks_per_second;
    }
    free(name);
    return status;
}

static RuntimeStatus read_metadata(RegistryNode *node, RegistryInput line)
{
    if (!node) {
        return RUNTIME_STATUS_OK;
    }
    if (consume(&line, "link") && line_finished(&line)) {
        if (node->child_count || node->hive_name || !node->parent) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        node->flags |= REGISTRY_KEY_CREATE_LINK;
    } else if (consume(&line, "time=")) {
        uint64_t time;
        if (!read_number(&line, &time, 16, 16) || !line_finished(&line)) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        node->last_write_time = time;
    } else if (consume(&line, "class=\"")) {
        uint16_t *name;
        size_t size;
        RuntimeStatus status = read_string(&line, '"', &name, &size);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        if (!line_finished(&line)) {
            free(name);
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        free(node->class_name);
        node->class_name = name;
        node->class_size = size;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus append_byte(RegistryByteBuffer *buffer, unsigned char value)
{
    if (buffer->size == buffer->capacity) {
        if (buffer->capacity >= REGISTRY_MAX_HIVE_BYTES) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        enum { INITIAL_HEX_BUFFER = 32 };
        size_t capacity = buffer->capacity ? buffer->capacity * 2 : INITIAL_HEX_BUFFER;
        unsigned char *data = realloc(buffer->data, capacity);
        if (!data) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        buffer->data = data;
        buffer->capacity = capacity;
    }
    buffer->data[buffer->size++] = value;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_hex(RegistryInput *lines, RegistryInput line, RegistryByteBuffer *buffer)
{
    for (;;) {
        skip_space(&line);
        if (line_finished(&line)) {
            return RUNTIME_STATUS_OK;
        }
        if (consume(&line, "\\")) {
            if (!line_finished(&line) || !read_line(lines, &line)) {
                return RUNTIME_STATUS_INVALID_ARGUMENT;
            }
            continue;
        }
        uint64_t byte;
        if (!read_number(&line, &byte, 16, 2)) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        RuntimeStatus status = append_byte(buffer, (unsigned char)byte);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        skip_space(&line);
        if (!consume(&line, ",")) {
            return line_finished(&line) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    }
}

static RuntimeStatus read_string_value(RegistryNode *node, RegistryWide name, RegistryInput line, uint32_t type)
{
    uint16_t *wide;
    size_t units;
    RuntimeStatus status = read_string(&line, '"', &wide, &units);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!line_finished(&line)) {
        free(wide);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    unsigned char *bytes = (unsigned char *)wide;
    for (size_t index = 0; index <= units; ++index) {
        uint16_t unit = wide[index];
        bytes[2 * index] = (unsigned char)unit;
        bytes[2 * index + 1] = (unsigned char)(unit >> 8);
    }
    status = registry_put_value(node, name, type, bytes, (units + 1) * sizeof(*wide));
    free(wide);
    return status;
}

static bool read_value_type(RegistryInput *line, const char *tag, uint32_t *type)
{
    uint64_t value;
    if (!consume(line, tag) || !read_number(line, &value, 16, 8) || !consume(line, "):")) {
        return false;
    }
    *type = (uint32_t)value;
    return true;
}

static RuntimeStatus read_value_data(RegistryNode *node, RegistryWide name, RegistryInput *lines, RegistryInput line)
{
    skip_space(&line);
    if (consume(&line, "\"") || consume(&line, "str:\"")) {
        return read_string_value(node, name, line, REGISTRY_REG_SZ);
    }
    if (consume(&line, "dword:")) {
        uint64_t number;
        if (!read_number(&line, &number, 16, 8) || !line_finished(&line)) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        unsigned char bytes[sizeof(uint32_t)];
        for (size_t index = 0; index < sizeof(bytes); ++index) {
            bytes[index] = (unsigned char)(number >> (8 * index));
        }
        return registry_put_value(node, name, REGISTRY_REG_DWORD, bytes, sizeof(bytes));
    }
    uint32_t type;
    if (read_value_type(&line, "str(", &type)) {
        return consume(&line, "\"") ? read_string_value(node, name, line, type) : RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (consume(&line, "hex:")) {
        type = REGISTRY_REG_BINARY;
    } else if (!read_value_type(&line, "hex(", &type)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryByteBuffer buffer = {0};
    RuntimeStatus status = read_hex(lines, line, &buffer);
    if (status == RUNTIME_STATUS_OK) {
        status = registry_put_value(node, name, type, buffer.data, buffer.size);
    }
    free(buffer.data);
    return status;
}

static RuntimeStatus read_value(RegistryNode *node, RegistryInput *lines, RegistryInput line)
{
    if (!node) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    size_t units = 0;
    uint16_t *name = NULL;
    if (!consume(&line, "@")) {
        if (!consume(&line, "\"")) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        RuntimeStatus status = read_string(&line, '"', &name, &units);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    skip_space(&line);
    RegistryWide wide_name = {name, units};
    RuntimeStatus status = RUNTIME_STATUS_INVALID_ARGUMENT;
    if (registry_wide_valid(wide_name) && consume(&line, "=")) {
        status = read_value_data(node, wide_name, lines, line);
    }
    free(name);
    return status;
}

RuntimeStatus registry_parse_hive(RegistryStore *store, RegistryNode *base, const void *data, size_t size)
{
    if (!data || !size || size > REGISTRY_MAX_HIVE_BYTES || memchr(data, 0, size)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    const unsigned char *bytes = data;
    RegistryInput input = {bytes, bytes + size};
    consume(&input, "\xef\xbb\xbf");
    RegistryInput line;
    if (!read_line(&input, &line) || !consume(&line, "WINE REGISTRY Version 2") || !line_finished(&line)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryNode *current = NULL;
    while (read_line(&input, &line)) {
        if (line_finished(&line)) {
            continue;
        }
        RuntimeStatus status;
        if (consume(&line, "[")) {
            status = read_key(store, base, line, &current);
        } else if (consume(&line, "#")) {
            status = read_metadata(current, line);
        } else {
            status = read_value(current, &input, line);
        }
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}
