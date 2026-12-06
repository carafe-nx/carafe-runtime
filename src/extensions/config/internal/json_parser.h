#ifndef CARAFE_EXTENSION_JSON_PARSER_H
#define CARAFE_EXTENSION_JSON_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "status.h"

typedef struct JsonParser {
    const unsigned char *cursor;
    const unsigned char *end;
} JsonParser;

bool json_take(JsonParser *parser, unsigned char expected);
bool json_take_null(JsonParser *parser);
bool json_finished(JsonParser *parser);
RuntimeStatus json_skip_value(JsonParser *parser);
RuntimeStatus json_next_entry(JsonParser *parser, unsigned char closing, uint32_t count, bool *has_entry);
RuntimeStatus json_read_string(JsonParser *parser, char *output, size_t capacity);
RuntimeStatus json_read_boolean(JsonParser *parser, bool *output);
RuntimeStatus json_read_bounded_integer(JsonParser *parser, uint32_t minimum, uint32_t maximum, uint32_t *output);
RuntimeStatus json_read_uint16(JsonParser *parser, uint16_t *output);

#endif
