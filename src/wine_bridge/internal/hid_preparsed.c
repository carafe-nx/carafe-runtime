#include "hid_devices.h"

#include <string.h>

enum {
    HID_ITEM_INPUT = 0x80,
    HID_ITEM_COLLECTION = 0xa0,
    HID_ITEM_END_COLLECTION = 0xc0,
    HID_ITEM_USAGE_PAGE = 0x04,
    HID_ITEM_LOGICAL_MIN = 0x14,
    HID_ITEM_LOGICAL_MAX = 0x24,
    HID_ITEM_PHYSICAL_MIN = 0x34,
    HID_ITEM_PHYSICAL_MAX = 0x44,
    HID_ITEM_UNITS_EXPONENT = 0x54,
    HID_ITEM_UNITS = 0x64,
    HID_ITEM_REPORT_SIZE = 0x74,
    HID_ITEM_REPORT_ID = 0x84,
    HID_ITEM_REPORT_COUNT = 0x94,
    HID_ITEM_USAGE = 0x08,
    HID_ITEM_USAGE_MIN = 0x18,
    HID_ITEM_USAGE_MAX = 0x28,
    HID_INPUT_CONSTANT = 1,
    HID_INPUT_VARIABLE = 2,
    HID_INPUT_RELATIVE = 4,
    HID_INPUT_NULL = 0x40,
    HID_CAP_CONSTANT = 2,
    HID_CAP_BUTTON = 4,
    HID_CAP_ABSOLUTE = 8,
    HID_CAP_RANGE = 16,
    HID_MAX_FIELDS = 16,
    HID_MAX_COLLECTIONS = 8,
    HID_MAX_USAGES_PER_ITEM = 4,
    HID_BITS_PER_BYTE = 8
};

typedef struct WineHidValueCaps {
    uint16_t usage_page;
    uint8_t report_id, start_bit;
    uint16_t bit_size, report_count, start_byte, total_bits;
    uint32_t bit_field;
    uint16_t end_byte, link_collection, link_usage_page, link_usage;
    uint32_t flags, reserved[8];
    uint16_t usage_min, usage_max, string_min, string_max, designator_min, designator_max;
    uint16_t data_index_min, data_index_max, null_value, unknown;
    int32_t logical_min, logical_max, physical_min, physical_max, units, units_exp;
} WineHidValueCaps;

typedef struct WineHidCollectionNode {
    uint16_t usage, usage_page, parent, number_of_children, next_sibling, first_child;
    uint32_t collection_type;
} WineHidCollectionNode;

typedef struct WineHidPreparsedHeader {
    char magic[8];
    uint16_t usage, usage_page, reserved[2];
    uint16_t input_start, input_count, input_end, input_size;
    uint16_t output_start, output_count, output_end, output_size;
    uint16_t feature_start, feature_count, feature_end, feature_size;
    uint16_t caps_size, collection_count;
} WineHidPreparsedHeader;

_Static_assert(sizeof(WineHidValueCaps) == 104, "Wine HID value caps width");
_Static_assert(sizeof(WineHidCollectionNode) == 16, "Wine HID collection node width");
_Static_assert(sizeof(WineHidPreparsedHeader) == 44, "Wine HID preparsed header width");

typedef struct HidInputLayout {
    WineHidValueCaps current, fields[HID_MAX_FIELDS];
    WineHidCollectionNode collections[HID_MAX_COLLECTIONS];
    uint16_t usages[HID_MAX_USAGES_PER_ITEM], usage_min, usage_max;
    uint16_t usage_count, field_count, bit_offset, next_data_index;
    uint16_t collection_count, collection, collection_depth;
    bool range;
} HidInputLayout;

static void reset_local_items(HidInputLayout *layout)
{
    layout->usage_count = layout->usage_min = layout->usage_max = 0;
    layout->range = false;
}

static bool add_collection(HidInputLayout *layout, uint32_t type)
{
    if (layout->collection_count == HID_MAX_COLLECTIONS)
        return false;
    uint16_t index = layout->collection_count++;
    WineHidCollectionNode *node = &layout->collections[index];
    *node = (WineHidCollectionNode){.usage = layout->usage_count ? layout->usages[0] : 0,
        .usage_page = layout->current.usage_page, .parent = layout->collection, .collection_type = type};
    if (index) {
        WineHidCollectionNode *parent = &layout->collections[layout->collection];
        node->next_sibling = parent->first_child;
        parent->first_child = index;
        ++parent->number_of_children;
    }
    layout->collection = index;
    ++layout->collection_depth;
    reset_local_items(layout);
    return true;
}

static bool add_input_field(HidInputLayout *layout, uint32_t flags)
{
    uint16_t fields = layout->usage_count ? layout->usage_count : 1;
    uint16_t count = layout->current.report_count;
    if (!layout->collection_depth || !layout->current.bit_size || count < fields ||
        fields > HID_MAX_FIELDS - layout->field_count)
        return false;
    uint16_t end = layout->field_count + fields;
    layout->bit_offset += count * layout->current.bit_size;
    uint16_t start = layout->bit_offset;
    for (uint16_t index = fields; index; --index) {
        WineHidValueCaps field = layout->current;
        WineHidCollectionNode node = layout->collections[layout->collection];
        field.bit_field = flags;
        field.flags = (flags & HID_INPUT_CONSTANT ? HID_CAP_CONSTANT : 0) |
                      (flags & HID_INPUT_RELATIVE ? 0 : HID_CAP_ABSOLUTE) |
                      (layout->range ? HID_CAP_RANGE : 0);
        field.link_collection = layout->collection;
        field.link_usage_page = node.usage_page;
        field.link_usage = node.usage;
        field.report_count = index == fields ? count - fields + 1 : 1;
        field.total_bits = field.report_count * field.bit_size;
        field.end_byte = (start + HID_BITS_PER_BYTE - 1) / HID_BITS_PER_BYTE;
        start -= field.total_bits;
        field.start_byte = start / HID_BITS_PER_BYTE;
        field.start_bit = start % HID_BITS_PER_BYTE;
        field.usage_min = layout->range ? layout->usage_min : layout->usage_count ? layout->usages[index - 1] : 0;
        field.usage_max = layout->range ? layout->usage_max : field.usage_min;
        field.data_index_min = layout->next_data_index;
        if (field.usage_max)
            layout->next_data_index += field.usage_max - field.usage_min + 1;
        field.data_index_max = layout->next_data_index - 1;
        field.null_value = flags & HID_INPUT_NULL ? 1 : 0;
        if (field.bit_size == 1 || !(flags & HID_INPUT_VARIABLE)) {
            field.flags |= HID_CAP_BUTTON;
            field.logical_min = field.logical_max = field.physical_min = field.physical_max = 0;
        }
        layout->fields[end - fields + index - 1] = field;
    }
    layout->field_count = end;
    reset_local_items(layout);
    return true;
}

static bool parse_item(HidInputLayout *layout, uint8_t tag, uint32_t value, int32_t signed_value)
{
    WineHidValueCaps *current = &layout->current;
    switch (tag) {
    case HID_ITEM_INPUT: return add_input_field(layout, value);
    case HID_ITEM_COLLECTION: return add_collection(layout, value);
    case HID_ITEM_END_COLLECTION:
        if (!layout->collection_depth)
            return false;
        --layout->collection_depth;
        layout->collection = layout->collections[layout->collection].parent;
        reset_local_items(layout);
        break;
    case HID_ITEM_USAGE_PAGE: current->usage_page = (uint16_t)value; break;
    case HID_ITEM_LOGICAL_MIN: current->logical_min = signed_value; break;
    case HID_ITEM_LOGICAL_MAX: current->logical_max = current->logical_min < 0 ? signed_value : (int32_t)value; break;
    case HID_ITEM_PHYSICAL_MIN: current->physical_min = signed_value; break;
    case HID_ITEM_PHYSICAL_MAX: current->physical_max = current->physical_min < 0 ? signed_value : (int32_t)value; break;
    case HID_ITEM_UNITS: current->units = (int32_t)value; break;
    case HID_ITEM_UNITS_EXPONENT: current->units_exp = signed_value; break;
    case HID_ITEM_REPORT_SIZE: current->bit_size = (uint16_t)value; break;
    case HID_ITEM_REPORT_COUNT: current->report_count = (uint16_t)value; break;
    case HID_ITEM_REPORT_ID: current->report_id = (uint8_t)value; break;
    case HID_ITEM_USAGE:
        if (layout->usage_count == HID_MAX_USAGES_PER_ITEM)
            return false;
        layout->usages[layout->usage_count++] = (uint16_t)value;
        break;
    case HID_ITEM_USAGE_MIN: layout->range = true; layout->usage_min = (uint16_t)value; break;
    case HID_ITEM_USAGE_MAX: layout->range = true; layout->usage_max = (uint16_t)value; break;
    default: return false;
    }
    return true;
}

RuntimeStatus wine_hid_preparsed(const WindowingHidDescription *description, void *output, size_t capacity,
                                 size_t *written)
{
    if (!description || !written || (capacity && !output))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    HidInputLayout layout = {.bit_offset = HID_BITS_PER_BYTE};
    const uint8_t *descriptor = description->report_descriptor;
    for (size_t offset = 0; offset < description->descriptor_size;) {
        uint8_t item = descriptor[offset++];
        size_t bytes = item & 3u;
        if (bytes == 3)
            bytes = 4;
        if (bytes > description->descriptor_size - offset)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        uint32_t value = 0;
        for (size_t index = 0; index < bytes; ++index)
            value |= (uint32_t)descriptor[offset++] << (index * HID_BITS_PER_BYTE);
        int32_t signed_value = (int32_t)value;
        if (bytes && bytes < sizeof(value) && (value >> (bytes * HID_BITS_PER_BYTE - 1)))
            signed_value = (int32_t)(value | (UINT32_MAX << (bytes * HID_BITS_PER_BYTE)));
        if (!parse_item(&layout, item & 0xfcu, value, signed_value))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!layout.collection_count || layout.collection_depth ||
        (size_t)(layout.bit_offset + HID_BITS_PER_BYTE - 1) / HID_BITS_PER_BYTE != description->input_size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    size_t fields_size = layout.field_count * sizeof(*layout.fields);
    size_t collections_size = layout.collection_count * sizeof(*layout.collections);
    WineHidPreparsedHeader header = {.magic = {'H', 'i', 'd', 'P', ' ', 'K', 'D', 'R'}, .usage = layout.collections[0].usage,
        .usage_page = layout.collections[0].usage_page, .input_count = layout.field_count, .input_end = layout.field_count,
        .input_size = (uint16_t)description->input_size, .output_start = layout.field_count,
        .output_end = layout.field_count, .feature_start = layout.field_count, .feature_end = layout.field_count,
        .caps_size = (uint16_t)fields_size, .collection_count = layout.collection_count};
    *written = sizeof(header) + fields_size + collections_size;
    if (capacity < *written)
        return RUNTIME_STATUS_LIMIT_REACHED;
    uint8_t *bytes = output;
    memcpy(bytes, &header, sizeof(header));
    memcpy(bytes + sizeof(header), layout.fields, fields_size);
    memcpy(bytes + sizeof(header) + fields_size, layout.collections, collections_size);
    return RUNTIME_STATUS_OK;
}
