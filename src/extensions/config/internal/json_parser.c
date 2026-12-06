#include "json_parser.h"

#include <string.h>

enum {
    JSON_CONTROL_LIMIT = 0x20,
    JSON_MAX_NESTING = 32,
    JSON_HEX_ESCAPE_DIGITS = 4,
    HEXADECIMAL_RADIX = 16,
    DECIMAL_RADIX = 10,
    UNICODE_HIGH_SURROGATE = 0xd800,
    UNICODE_LOW_SURROGATE = 0xdc00,
    UNICODE_SURROGATE_END = 0xdfff,
    UNICODE_SURROGATE_BITS = 10,
    UNICODE_SUPPLEMENTARY_START = 0x10000,
    UNICODE_MAX_CODE_POINT = 0x10ffff,
    UTF8_MAX_BYTES = 4,
    UTF8_ASCII_MAX = 0x7f,
    UTF8_TWO_BYTE_MAX = 0x7ff,
    UTF8_THREE_BYTE_MAX = 0xffff,
    UTF8_CONTINUATION_PREFIX = 0x80,
    UTF8_TWO_BYTE_PREFIX = 0xc0,
    UTF8_THREE_BYTE_PREFIX = 0xe0,
    UTF8_FOUR_BYTE_PREFIX = 0xf0,
    UTF8_MAX_LEADING_BYTE = 0xf4,
    UTF8_PAYLOAD_BITS = 6,
    UTF8_PAYLOAD_MASK = 0x3f
};

static void skip_whitespace(JsonParser *parser)
{
    while (parser->cursor != parser->end) {
        unsigned char character = *parser->cursor;
        if (character != ' ' && character != '\t' && character != '\r' && character != '\n') {
            return;
        }
        ++parser->cursor;
    }
}

bool json_take(JsonParser *parser, unsigned char expected)
{
    skip_whitespace(parser);
    if (parser->cursor == parser->end || *parser->cursor != expected) {
        return false;
    }
    ++parser->cursor;
    return true;
}

bool json_finished(JsonParser *parser)
{
    skip_whitespace(parser);
    return parser->cursor == parser->end;
}

RuntimeStatus json_next_entry(JsonParser *parser, unsigned char closing, uint32_t count, bool *has_entry)
{
    *has_entry = !json_take(parser, closing);
    if (*has_entry && count != 0 && !json_take(parser, ',')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return RUNTIME_STATUS_OK;
}

static bool consume_literal(JsonParser *parser, const char *literal, size_t length)
{
    if ((size_t)(parser->end - parser->cursor) < length || memcmp(parser->cursor, literal, length) != 0) {
        return false;
    }
    parser->cursor += length;
    return true;
}

bool json_take_null(JsonParser *parser)
{
    skip_whitespace(parser);
    return consume_literal(parser, "null", sizeof("null") - 1);
}

static bool is_decimal_digit(unsigned char character)
{
    return character >= '0' && character <= '9';
}

static int hexadecimal_digit(unsigned char character)
{
    if (is_decimal_digit(character)) {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return DECIMAL_RADIX + character - 'a';
    }
    if (character >= 'A' && character <= 'F') {
        return DECIMAL_RADIX + character - 'A';
    }
    return -1;
}

static bool read_hexadecimal_escape(JsonParser *parser, uint32_t *output)
{
    if (parser->end - parser->cursor < JSON_HEX_ESCAPE_DIGITS) {
        return false;
    }

    uint32_t value = 0;
    for (size_t index = 0; index < JSON_HEX_ESCAPE_DIGITS; ++index) {
        int digit = hexadecimal_digit(*parser->cursor++);
        if (digit < 0) {
            return false;
        }
        value = value * HEXADECIMAL_RADIX + (uint32_t)digit;
    }
    *output = value;
    return true;
}

static bool read_unicode_escape(JsonParser *parser, uint32_t *output, bool allow_null)
{
    uint32_t code_point;
    if (!read_hexadecimal_escape(parser, &code_point) || (!allow_null && code_point == 0)) {
        return false;
    }
    if (code_point >= UNICODE_LOW_SURROGATE && code_point <= UNICODE_SURROGATE_END) {
        return false;
    }
    if (code_point >= UNICODE_HIGH_SURROGATE && code_point < UNICODE_LOW_SURROGATE) {
        uint32_t low_surrogate;
        if (!consume_literal(parser, "\\u", sizeof("\\u") - 1) ||
            !read_hexadecimal_escape(parser, &low_surrogate) ||
            low_surrogate < UNICODE_LOW_SURROGATE || low_surrogate > UNICODE_SURROGATE_END) {
            return false;
        }
        code_point = UNICODE_SUPPLEMENTARY_START +
                     ((code_point - UNICODE_HIGH_SURROGATE) << UNICODE_SURROGATE_BITS) +
                     low_surrogate - UNICODE_LOW_SURROGATE;
    }
    *output = code_point;
    return true;
}

static bool read_escape(JsonParser *parser, uint32_t *output, bool allow_null)
{
    if (parser->cursor == parser->end) {
        return false;
    }
    unsigned char character = *parser->cursor++;
    switch (character) {
        case '"':
        case '\\':
        case '/': *output = character; return true;
        case 'b': *output = '\b'; return true;
        case 'f': *output = '\f'; return true;
        case 'n': *output = '\n'; return true;
        case 'r': *output = '\r'; return true;
        case 't': *output = '\t'; return true;
        case 'u': return read_unicode_escape(parser, output, allow_null);
        default: return false;
    }
}

static bool read_utf8(JsonParser *parser, unsigned char leading, uint32_t *output)
{
    uint32_t minimum;
    uint32_t code_point;
    size_t continuation_count;
    if (leading < UTF8_TWO_BYTE_PREFIX || leading > UTF8_MAX_LEADING_BYTE) {
        return false;
    }
    if (leading < UTF8_THREE_BYTE_PREFIX) {
        minimum = UTF8_ASCII_MAX + 1;
        continuation_count = 1;
        code_point = leading - UTF8_TWO_BYTE_PREFIX;
    } else if (leading < UTF8_FOUR_BYTE_PREFIX) {
        minimum = UTF8_TWO_BYTE_MAX + 1;
        continuation_count = 2;
        code_point = leading - UTF8_THREE_BYTE_PREFIX;
    } else {
        minimum = UTF8_THREE_BYTE_MAX + 1;
        continuation_count = 3;
        code_point = leading - UTF8_FOUR_BYTE_PREFIX;
    }
    if ((size_t)(parser->end - parser->cursor) < continuation_count) {
        return false;
    }
    for (size_t index = 0; index < continuation_count; ++index) {
        unsigned char character = *parser->cursor++;
        if ((character & ~UTF8_PAYLOAD_MASK) != UTF8_CONTINUATION_PREFIX) {
            return false;
        }
        code_point = (code_point << UTF8_PAYLOAD_BITS) | (character & UTF8_PAYLOAD_MASK);
    }
    if (code_point < minimum || code_point > UNICODE_MAX_CODE_POINT ||
        (code_point >= UNICODE_HIGH_SURROGATE && code_point <= UNICODE_SURROGATE_END)) {
        return false;
    }
    *output = code_point;
    return true;
}

static bool append_utf8(uint32_t code_point, char *output, size_t capacity, size_t *length)
{
    static const unsigned char prefixes[] = { 0, UTF8_TWO_BYTE_PREFIX, UTF8_THREE_BYTE_PREFIX, UTF8_FOUR_BYTE_PREFIX };
    size_t width = code_point <= UTF8_ASCII_MAX ? 1 :
                   code_point <= UTF8_TWO_BYTE_MAX ? 2 :
                   code_point <= UTF8_THREE_BYTE_MAX ? 3 : UTF8_MAX_BYTES;
    if (width >= capacity - *length) {
        return false;
    }
    unsigned char *encoded = (unsigned char *)output + *length;
    for (size_t index = width - 1; index > 0; --index) {
        encoded[index] = (unsigned char)(UTF8_CONTINUATION_PREFIX | (code_point & UTF8_PAYLOAD_MASK));
        code_point >>= UTF8_PAYLOAD_BITS;
    }
    encoded[0] = (unsigned char)(prefixes[width - 1] | code_point);
    *length += width;
    return true;
}

RuntimeStatus json_read_string(JsonParser *parser, char *output, size_t capacity)
{
    if (!json_take(parser, '"')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    size_t length = 0;
    while (parser->cursor != parser->end) {
        unsigned char character = *parser->cursor++;
        if (character == '"') {
            if (output)
                output[length] = '\0';
            return RUNTIME_STATUS_OK;
        }
        if (character < JSON_CONTROL_LIMIT) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        uint32_t code_point = character;
        if ((character == '\\' && !read_escape(parser, &code_point, output == NULL)) ||
            (character > UTF8_ASCII_MAX && !read_utf8(parser, character, &code_point))) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        if (output && !append_utf8(code_point, output, capacity, &length)) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
    }
    return RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus json_read_boolean(JsonParser *parser, bool *output)
{
    skip_whitespace(parser);
    if (consume_literal(parser, "true", sizeof("true") - 1)) {
        *output = true;
        return RUNTIME_STATUS_OK;
    }
    if (consume_literal(parser, "false", sizeof("false") - 1)) {
        *output = false;
        return RUNTIME_STATUS_OK;
    }
    return RUNTIME_STATUS_INVALID_ARGUMENT;
}

static bool read_integer(JsonParser *parser, uint32_t *magnitude, bool *negative)
{
    *negative = json_take(parser, '-');
    *magnitude = 0;
    if (parser->cursor == parser->end || !is_decimal_digit(*parser->cursor)) {
        return false;
    }
    if (*parser->cursor == '0') {
        ++parser->cursor;
        return parser->cursor == parser->end || !is_decimal_digit(*parser->cursor);
    }
    while (parser->cursor != parser->end && is_decimal_digit(*parser->cursor)) {
        uint32_t digit = (uint32_t)(*parser->cursor++ - '0');
        if (*magnitude > (UINT32_MAX - digit) / DECIMAL_RADIX) {
            *magnitude = UINT32_MAX;
        } else {
            *magnitude = *magnitude * DECIMAL_RADIX + digit;
        }
    }
    return true;
}

RuntimeStatus json_read_bounded_integer(JsonParser *parser, uint32_t minimum, uint32_t maximum, uint32_t *output)
{
    uint32_t magnitude;
    bool negative;
    if (!read_integer(parser, &magnitude, &negative)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (negative || magnitude < minimum) {
        *output = minimum;
    } else {
        *output = magnitude > maximum ? maximum : magnitude;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus json_read_uint16(JsonParser *parser, uint16_t *output)
{
    uint32_t magnitude;
    bool negative;
    if (!read_integer(parser, &magnitude, &negative) ||
        (negative && magnitude != 0) || magnitude > UINT16_MAX) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *output = (uint16_t)magnitude;
    return RUNTIME_STATUS_OK;
}

static bool skip_digits(JsonParser *parser)
{
    const unsigned char *start = parser->cursor;
    while (parser->cursor != parser->end && is_decimal_digit(*parser->cursor))
        ++parser->cursor;
    return start != parser->cursor;
}

static bool skip_number(JsonParser *parser)
{
    if (*parser->cursor == '-')
        ++parser->cursor;
    if (parser->cursor != parser->end && *parser->cursor == '0')
        ++parser->cursor;
    else if (!skip_digits(parser))
        return false;
    if (parser->cursor != parser->end && *parser->cursor == '.') {
        ++parser->cursor;
        if (!skip_digits(parser))
            return false;
    }
    if (parser->cursor == parser->end || (*parser->cursor != 'e' && *parser->cursor != 'E'))
        return true;
    ++parser->cursor;
    if (parser->cursor != parser->end && (*parser->cursor == '+' || *parser->cursor == '-'))
        ++parser->cursor;
    return skip_digits(parser);
}

static RuntimeStatus skip_value(JsonParser *parser, unsigned depth);

static RuntimeStatus skip_container(JsonParser *parser, unsigned char closing, unsigned depth)
{
    if (depth == JSON_MAX_NESTING)
        return RUNTIME_STATUS_LIMIT_REACHED;
    for (uint32_t count = 0;; ++count) {
        bool has_entry;
        RuntimeStatus status = json_next_entry(parser, closing, count, &has_entry);
        if (status != RUNTIME_STATUS_OK || !has_entry)
            return status;
        if (closing == '}' &&
            (json_read_string(parser, NULL, 0) != RUNTIME_STATUS_OK || !json_take(parser, ':')))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        status = skip_value(parser, depth + 1);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
}

static RuntimeStatus skip_value(JsonParser *parser, unsigned depth)
{
    skip_whitespace(parser);
    if (parser->cursor == parser->end)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    switch (*parser->cursor) {
    case '{':
        ++parser->cursor;
        return skip_container(parser, '}', depth);
    case '[':
        ++parser->cursor;
        return skip_container(parser, ']', depth);
    case '"':
        return json_read_string(parser, NULL, 0);
    case 't':
        return consume_literal(parser, "true", 4) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
    case 'f':
        return consume_literal(parser, "false", 5) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
    case 'n':
        return consume_literal(parser, "null", 4) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
    default:
        return skip_number(parser) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
    }
}

RuntimeStatus json_skip_value(JsonParser *parser)
{
    return skip_value(parser, 0);
}
