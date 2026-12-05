#include "windowing_internal.h"

enum {
    KEYBOARD_ROWS = 5, KEYBOARD_COLUMNS = 15, KEYBOARD_QUARTERS = 4,
    KEYBOARD_WIDTH_AT_720 = 984, KEYBOARD_HEIGHT_AT_720 = 328, KEYBOARD_MARGIN_AT_720 = 12,
    KEYBOARD_LABEL_ROWS = 7, KEYBOARD_LABEL_COLUMNS = 5,
    KEYBOARD_VK_BACKSPACE = 0x08, KEYBOARD_VK_TAB = 0x09, KEYBOARD_VK_RETURN = 0x0d,
    KEYBOARD_VK_SHIFT = 0x10, KEYBOARD_VK_ESCAPE = 0x1b, KEYBOARD_VK_SPACE = 0x20,
    KEYBOARD_VK_LEFT = 0x25, KEYBOARD_VK_UP = 0x26, KEYBOARD_VK_RIGHT = 0x27,
    KEYBOARD_VK_DOWN = 0x28, KEYBOARD_VK_DELETE = 0x2e,
    KEYBOARD_VK_SEMICOLON = 0xba, KEYBOARD_VK_EQUALS = 0xbb, KEYBOARD_VK_COMMA = 0xbc,
    KEYBOARD_VK_MINUS = 0xbd, KEYBOARD_VK_PERIOD = 0xbe, KEYBOARD_VK_SLASH = 0xbf,
    KEYBOARD_VK_GRAVE = 0xc0, KEYBOARD_VK_LEFT_BRACKET = 0xdb, KEYBOARD_VK_BACKSLASH = 0xdc,
    KEYBOARD_VK_RIGHT_BRACKET = 0xdd, KEYBOARD_VK_APOSTROPHE = 0xde,
    KEYBOARD_KEY_NS = 40000000, KEYBOARD_KEY_GAP_NS = 10000000,
    KEYBOARD_REPEAT_DELAY_NS = 350000000, KEYBOARD_REPEAT_NS = 90000000,
    KEYBOARD_STICK_THRESHOLD = 16384
};

typedef enum KeyboardKeyKind {
    KEYBOARD_CHARACTER, KEYBOARD_ACTION, KEYBOARD_SHIFT, KEYBOARD_CAPS, KEYBOARD_CLOSE
} KeyboardKeyKind;

typedef struct KeyboardKey {
    const char *label, *shifted;
    uint16_t code;
    uint8_t quarters;
    KeyboardKeyKind kind;
} KeyboardKey;

#define CHARACTER(label, shifted, code) {label, shifted, code, KEYBOARD_QUARTERS, KEYBOARD_CHARACTER}
#define ACTION(label, code, quarters) {label, NULL, code, quarters, KEYBOARD_ACTION}

static const KeyboardKey keyboard_rows[KEYBOARD_ROWS][KEYBOARD_COLUMNS] = {
    {CHARACTER("\x60", "~", KEYBOARD_VK_GRAVE), CHARACTER("1", "!", '1'), CHARACTER("2", "@", '2'),
     CHARACTER("3", "#", '3'), CHARACTER("4", "$", '4'), CHARACTER("5", "%", '5'),
     CHARACTER("6", "^", '6'), CHARACTER("7", "&", '7'), CHARACTER("8", "*", '8'),
     CHARACTER("9", "(", '9'), CHARACTER("0", ")", '0'), CHARACTER("-", "_", KEYBOARD_VK_MINUS),
     CHARACTER("=", "+", KEYBOARD_VK_EQUALS), ACTION("BACK", KEYBOARD_VK_BACKSPACE, 8)},
    {ACTION("TAB", KEYBOARD_VK_TAB, 6), CHARACTER("Q", "Q", 'Q'), CHARACTER("W", "W", 'W'),
     CHARACTER("E", "E", 'E'), CHARACTER("R", "R", 'R'), CHARACTER("T", "T", 'T'),
     CHARACTER("Y", "Y", 'Y'), CHARACTER("U", "U", 'U'), CHARACTER("I", "I", 'I'),
     CHARACTER("O", "O", 'O'), CHARACTER("P", "P", 'P'),
     CHARACTER("[", "{", KEYBOARD_VK_LEFT_BRACKET), CHARACTER("]", "}", KEYBOARD_VK_RIGHT_BRACKET),
     {"\\", "|", KEYBOARD_VK_BACKSLASH, 6, KEYBOARD_CHARACTER}},
    {{"CAPS", NULL, 0, 7, KEYBOARD_CAPS}, CHARACTER("A", "A", 'A'), CHARACTER("S", "S", 'S'),
     CHARACTER("D", "D", 'D'), CHARACTER("F", "F", 'F'), CHARACTER("G", "G", 'G'),
     CHARACTER("H", "H", 'H'), CHARACTER("J", "J", 'J'), CHARACTER("K", "K", 'K'),
     CHARACTER("L", "L", 'L'), CHARACTER(";", ":", KEYBOARD_VK_SEMICOLON),
     CHARACTER("'", "\"", KEYBOARD_VK_APOSTROPHE), ACTION("ENTER", KEYBOARD_VK_RETURN, 9)},
    {{"SHIFT", NULL, 0, 9, KEYBOARD_SHIFT}, CHARACTER("Z", "Z", 'Z'), CHARACTER("X", "X", 'X'),
     CHARACTER("C", "C", 'C'), CHARACTER("V", "V", 'V'), CHARACTER("B", "B", 'B'),
     CHARACTER("N", "N", 'N'), CHARACTER("M", "M", 'M'), CHARACTER(",", "<", KEYBOARD_VK_COMMA),
     CHARACTER(".", ">", KEYBOARD_VK_PERIOD), CHARACTER("/", "?", KEYBOARD_VK_SLASH),
     {"SHIFT", NULL, 0, 11, KEYBOARD_SHIFT}},
    {ACTION("ESC", KEYBOARD_VK_ESCAPE, 6), ACTION("SPACE", KEYBOARD_VK_SPACE, 24),
     ACTION("<", KEYBOARD_VK_LEFT, 4), ACTION("V", KEYBOARD_VK_DOWN, 4), ACTION("^", KEYBOARD_VK_UP, 4),
     ACTION(">", KEYBOARD_VK_RIGHT, 4), ACTION("DEL", KEYBOARD_VK_DELETE, 6),
     {"CLOSE", NULL, 0, 8, KEYBOARD_CLOSE}}
};

static const uint8_t glyphs[128][KEYBOARD_LABEL_ROWS] = {
    ['A'] = {14,17,17,31,17,17,17}, ['B'] = {30,17,17,30,17,17,30}, ['C'] = {14,17,16,16,16,17,14},
    ['D'] = {30,17,17,17,17,17,30}, ['E'] = {31,16,16,30,16,16,31}, ['F'] = {31,16,16,30,16,16,16},
    ['G'] = {14,17,16,23,17,17,15}, ['H'] = {17,17,17,31,17,17,17}, ['I'] = {14,4,4,4,4,4,14},
    ['J'] = {7,2,2,2,2,18,12}, ['K'] = {17,18,20,24,20,18,17}, ['L'] = {16,16,16,16,16,16,31},
    ['M'] = {17,27,21,21,17,17,17}, ['N'] = {17,25,21,19,17,17,17}, ['O'] = {14,17,17,17,17,17,14},
    ['P'] = {30,17,17,30,16,16,16}, ['Q'] = {14,17,17,17,21,18,13}, ['R'] = {30,17,17,30,20,18,17},
    ['S'] = {15,16,16,14,1,1,30}, ['T'] = {31,4,4,4,4,4,4}, ['U'] = {17,17,17,17,17,17,14},
    ['V'] = {17,17,17,17,17,10,4}, ['W'] = {17,17,17,21,21,21,10}, ['X'] = {17,17,10,4,10,17,17},
    ['Y'] = {17,17,10,4,4,4,4}, ['Z'] = {31,1,2,4,8,16,31}, ['0'] = {14,17,19,21,25,17,14},
    ['1'] = {4,12,4,4,4,4,14}, ['2'] = {14,17,1,2,4,8,31}, ['3'] = {30,1,1,14,1,1,30},
    ['4'] = {2,6,10,18,31,2,2}, ['5'] = {31,16,16,30,1,1,30}, ['6'] = {14,16,16,30,17,17,14},
    ['7'] = {31,1,2,4,8,8,8}, ['8'] = {14,17,17,14,17,17,14}, ['9'] = {14,17,17,15,1,1,14},
    ['!'] = {4,4,4,4,4,0,4}, ['@'] = {14,17,23,21,23,16,14}, ['#'] = {10,10,31,10,31,10,10},
    ['$'] = {4,15,20,14,5,30,4}, ['%'] = {25,26,2,4,8,11,19}, ['^'] = {4,10,17}, ['&'] = {12,18,20,8,21,18,13},
    ['*'] = {0,0,21,14,31,14,21}, ['('] = {2,4,8,8,8,4,2}, [')'] = {8,4,2,2,2,4,8},
    ['-'] = {0,0,0,31}, ['_'] = {0,0,0,0,0,0,31}, ['='] = {0,0,31,0,31}, ['+'] = {0,4,4,31,4,4},
    ['\x60'] = {8,4}, ['~'] = {0,0,8,21,2}, ['['] = {14,8,8,8,8,8,14}, [']'] = {14,2,2,2,2,2,14},
    ['{'] = {6,8,8,16,8,8,6}, ['}'] = {12,2,2,1,2,2,12}, ['\\'] = {16,8,8,4,2,2,1},
    ['|'] = {4,4,4,4,4,4,4}, [';'] = {0,0,4,0,4,4,8}, [':'] = {0,0,4,0,4},
    ['\''] = {4,4,8}, ['"'] = {10,10,20}, [','] = {0,0,0,0,4,4,8}, ['.'] = {0,0,0,0,0,0,4},
    ['<'] = {1,2,4,8,4,2,1}, ['>'] = {16,8,4,2,4,8,16}, ['/'] = {1,2,2,4,8,8,16},
    ['?'] = {14,17,1,2,4,0,4}
};

typedef struct KeyboardRectangle {
    uint32_t left, top, right, bottom;
} KeyboardRectangle;

static void keyboard_changed(WindowingState *state)
{
    ++state->osk.generation;
    if (!(uint32_t)state->osk.generation)
        ++state->osk.generation;
    ++state->display.generation;
}

void windowing_osk_visibility_locked(WindowingState *state, bool visible)
{
    if (state->osk.visible != visible) {
        state->osk.visible = visible;
        if (visible) {
            state->display.keyboard.selection_row = 2;
            state->display.keyboard.selection_column = 5;
            state->display.keyboard.shifted = false;
            state->display.keyboard.ignored = (uint32_t)state->display.pad_buttons;
        }
        state->display.keyboard.repeating = 0;
        state->display.swallowed_buttons |= state->display.pad_buttons;
        keyboard_changed(state);
    }
}

bool windowing_osk_layout(const WindowingState *state, uint32_t width, uint32_t height, WindowingOskFrame *frame)
{
    if (!state->osk.visible || width > INT32_MAX || height > INT32_MAX)
        return false;
    uint64_t panel_width = (uint64_t)KEYBOARD_WIDTH_AT_720 * height / WINDOWING_TOUCH_HEIGHT;
    if (panel_width > width)
        panel_width = width;
    uint32_t panel_height = (uint32_t)(KEYBOARD_HEIGHT_AT_720 * panel_width / KEYBOARD_WIDTH_AT_720);
    if (panel_width < KEYBOARD_COLUMNS * KEYBOARD_QUARTERS || panel_height < KEYBOARD_ROWS * KEYBOARD_QUARTERS)
        return false;
    uint32_t margin = (uint32_t)(KEYBOARD_MARGIN_AT_720 * panel_width / KEYBOARD_WIDTH_AT_720);
    *frame = (WindowingOskFrame){
        (int32_t)((width - panel_width) / 2),
        (int32_t)(state->display.keyboard.at_top ? margin : height - panel_height - margin),
        (uint32_t)panel_width, panel_height, (uint32_t)state->osk.generation
    };
    return true;
}

static uint32_t row_length(uint32_t row)
{
    uint32_t length = 0;
    while (length < KEYBOARD_COLUMNS && keyboard_rows[row][length].label)
        ++length;
    return length;
}

static uint32_t left_quarter(uint32_t row, uint32_t column)
{
    uint32_t left = 0;
    for (uint32_t index = 0; index < column; ++index)
        left += keyboard_rows[row][index].quarters;
    return left;
}

static KeyboardRectangle key_rectangle(const WindowingOskFrame *frame, uint32_t row, uint32_t column)
{
    uint32_t gap = frame->width / 200;
    uint32_t left = left_quarter(row, column);
    uint32_t right = left + keyboard_rows[row][column].quarters;
    uint32_t grid_width = frame->width - gap;
    uint32_t grid_height = frame->height - gap;
    return (KeyboardRectangle){
        (uint32_t)((uint64_t)left * grid_width / (KEYBOARD_COLUMNS * KEYBOARD_QUARTERS)) + gap,
        (uint32_t)((uint64_t)row * grid_height / KEYBOARD_ROWS) + gap,
        (uint32_t)((uint64_t)right * grid_width / (KEYBOARD_COLUMNS * KEYBOARD_QUARTERS)),
        (uint32_t)((uint64_t)(row + 1) * grid_height / KEYBOARD_ROWS)
    };
}

static uint64_t key_deadline(uint64_t now, uint64_t delay)
{
    return now > UINT64_MAX - delay ? UINT64_MAX : now + delay;
}

static void push_key(WindowingFloatingKeyboard *keyboard, uint16_t code, bool down, uint64_t due)
{
    size_t index = (keyboard->read_key + keyboard->pending_keys) % WINDOWING_OSK_EVENT_CAPACITY;
    keyboard->keys[index] = (WindowingTimedKey){{code, down}, due};
    ++keyboard->pending_keys;
    keyboard->last_due = due;
}

static void tap_key(WindowingDisplayState *display, uint16_t code, bool shifted)
{
    WindowingFloatingKeyboard *keyboard = &display->keyboard;
    size_t event_count = shifted ? 4 : 2;
    if (event_count > WINDOWING_OSK_EVENT_CAPACITY - keyboard->pending_keys)
        return;
    uint64_t due = display->now_ns;
    if (keyboard->pending_keys && due <= keyboard->last_due)
        due = key_deadline(keyboard->last_due, KEYBOARD_KEY_GAP_NS);
    if (shifted)
        push_key(keyboard, KEYBOARD_VK_SHIFT, true, due);
    push_key(keyboard, code, true, due);
    due = key_deadline(due, KEYBOARD_KEY_NS);
    push_key(keyboard, code, false, due);
    if (shifted)
        push_key(keyboard, KEYBOARD_VK_SHIFT, false, due);
}

static void press_key(WindowingState *state, const KeyboardKey *key)
{
    WindowingFloatingKeyboard *keyboard = &state->display.keyboard;
    if (key->kind == KEYBOARD_CLOSE) {
        windowing_osk_visibility_locked(state, false);
        return;
    }
    if (key->kind == KEYBOARD_SHIFT) {
        keyboard->shifted = !keyboard->shifted;
        keyboard_changed(state);
    } else if (key->kind == KEYBOARD_CAPS) {
        keyboard->caps = !keyboard->caps;
        keyboard_changed(state);
    } else {
        bool letter = key->code >= 'A' && key->code <= 'Z';
        bool shifted = key->kind == KEYBOARD_CHARACTER && (keyboard->shifted != (letter && keyboard->caps));
        tap_key(&state->display, key->code, shifted);
        if (key->kind == KEYBOARD_CHARACTER && keyboard->shifted) {
            keyboard->shifted = false;
            keyboard_changed(state);
        }
    }
}

static uint32_t key_center(uint32_t row, uint32_t column)
{
    return left_quarter(row, column) * 2 + keyboard_rows[row][column].quarters;
}

static void move_selection(WindowingState *state, uint32_t direction)
{
    WindowingFloatingKeyboard *keyboard = &state->display.keyboard;
    uint32_t row = keyboard->selection_row, column = keyboard->selection_column;
    if (direction == WINDOWING_SWITCH_LEFT || direction == WINDOWING_SWITCH_RIGHT) {
        uint32_t length = row_length(row);
        column = (column + (direction == WINDOWING_SWITCH_RIGHT ? 1 : length - 1)) % length;
    } else {
        uint32_t center = key_center(row, column);
        row = (row + (direction == WINDOWING_SWITCH_DOWN ? 1 : KEYBOARD_ROWS - 1)) % KEYBOARD_ROWS;
        int32_t nearest = INT32_MAX;
        for (uint32_t index = 0; index < row_length(row); ++index) {
            int32_t distance = abs((int32_t)key_center(row, index) - (int32_t)center);
            if (distance < nearest) {
                column = index;
                nearest = distance;
            }
        }
    }
    keyboard->selection_row = row;
    keyboard->selection_column = column;
    keyboard_changed(state);
}

static void handle_button(WindowingState *state, uint32_t button)
{
    WindowingFloatingKeyboard *keyboard = &state->display.keyboard;
    switch (button) {
    case WINDOWING_SWITCH_LEFT: case WINDOWING_SWITCH_RIGHT: case WINDOWING_SWITCH_UP: case WINDOWING_SWITCH_DOWN:
        move_selection(state, button);
        break;
    case WINDOWING_SWITCH_A:
        press_key(state, &keyboard_rows[keyboard->selection_row][keyboard->selection_column]);
        break;
    case WINDOWING_SWITCH_B: tap_key(&state->display, KEYBOARD_VK_BACKSPACE, false); break;
    case WINDOWING_SWITCH_Y: tap_key(&state->display, KEYBOARD_VK_SPACE, false); break;
    case WINDOWING_SWITCH_L: tap_key(&state->display, KEYBOARD_VK_LEFT, false); break;
    case WINDOWING_SWITCH_R: tap_key(&state->display, KEYBOARD_VK_RIGHT, false); break;
    case WINDOWING_SWITCH_PLUS: tap_key(&state->display, KEYBOARD_VK_RETURN, false); break;
    case WINDOWING_SWITCH_MINUS: windowing_osk_visibility_locked(state, false); break;
    case WINDOWING_SWITCH_X:
        keyboard->shifted = !keyboard->shifted;
        keyboard_changed(state);
        break;
    case WINDOWING_SWITCH_ZL: case WINDOWING_SWITCH_ZR: {
        bool at_top = button == WINDOWING_SWITCH_ZL;
        if (keyboard->at_top != at_top) {
            keyboard->at_top = at_top;
            keyboard_changed(state);
        }
        break;
    }
    default: break;
    }
}

static bool consume_touch(WindowingState *state, const WindowingDisplaySample *sample)
{
    WindowingFloatingKeyboard *keyboard = &state->display.keyboard;
    if (!sample->touching) {
        keyboard->touch_consumed = false;
        return false;
    }
    if (keyboard->touch_consumed)
        return true;
    WindowingOskFrame frame;
    if (!windowing_osk_layout(state, WINDOWING_TOUCH_WIDTH, WINDOWING_TOUCH_HEIGHT, &frame) ||
        sample->touch_x < frame.x || sample->touch_y < frame.y)
        return false;
    uint32_t x = (uint32_t)(sample->touch_x - frame.x), y = (uint32_t)(sample->touch_y - frame.y);
    if (x >= frame.width || y >= frame.height)
        return false;
    keyboard->touch_consumed = true;
    for (uint32_t row = 0; row < KEYBOARD_ROWS; ++row) {
        for (uint32_t column = 0; column < row_length(row); ++column) {
            KeyboardRectangle key = key_rectangle(&frame, row, column);
            if (x >= key.left && x < key.right && y >= key.top && y < key.bottom) {
                keyboard->selection_row = row;
                keyboard->selection_column = column;
                keyboard_changed(state);
                press_key(state, &keyboard_rows[row][column]);
                return true;
            }
        }
    }
    return true;
}

bool windowing_osk_sample_locked(WindowingState *state, const WindowingDisplaySample *sample, uint32_t pressed)
{
    WindowingFloatingKeyboard *keyboard = &state->display.keyboard;
    uint32_t held = (uint32_t)state->display.pad_buttons;
    keyboard->ignored &= held;
    held &= ~keyboard->ignored;
    pressed &= ~keyboard->ignored;
    uint32_t simulated = 0;
    if (sample->pad.connected) {
        if (sample->pad.left_x < -KEYBOARD_STICK_THRESHOLD) simulated |= WINDOWING_SWITCH_LEFT;
        if (sample->pad.left_x > KEYBOARD_STICK_THRESHOLD) simulated |= WINDOWING_SWITCH_RIGHT;
        if (sample->pad.left_y < -KEYBOARD_STICK_THRESHOLD) simulated |= WINDOWING_SWITCH_DOWN;
        if (sample->pad.left_y > KEYBOARD_STICK_THRESHOLD) simulated |= WINDOWING_SWITCH_UP;
    }
    held |= simulated;
    const uint32_t repeatable = WINDOWING_SWITCH_LEFT | WINDOWING_SWITCH_RIGHT | WINDOWING_SWITCH_UP |
        WINDOWING_SWITCH_DOWN | WINDOWING_SWITCH_B | WINDOWING_SWITCH_L | WINDOWING_SWITCH_R;
    uint32_t repeats = held & repeatable;
    uint32_t repeat = repeats & (0u - repeats);
    if (repeat != keyboard->repeating) {
        pressed |= repeat;
        keyboard->repeating = repeat;
        keyboard->repeat_at = key_deadline(state->display.now_ns, KEYBOARD_REPEAT_DELAY_NS);
    } else if (repeat && state->display.now_ns >= keyboard->repeat_at) {
        pressed |= repeat;
        keyboard->repeat_at = key_deadline(state->display.now_ns, KEYBOARD_REPEAT_NS);
    }
    while (pressed && state->osk.visible) {
        uint32_t button = pressed & (0u - pressed);
        handle_button(state, button);
        pressed &= ~button;
    }
    return consume_touch(state, sample);
}

static void fill_rectangle(void *pixels, size_t stride, KeyboardRectangle rectangle, uint32_t color)
{
    for (uint32_t y = rectangle.top; y < rectangle.bottom; ++y) {
        unsigned char *row = (unsigned char *)pixels + (size_t)y * stride;
        for (uint32_t x = rectangle.left; x < rectangle.right; ++x)
            memcpy(row + (size_t)x * sizeof(color), &color, sizeof(color));
    }
}

static void draw_label(void *pixels, size_t stride, KeyboardRectangle key, const char *label)
{
    uint32_t width = key.right - key.left, height = key.bottom - key.top;
    uint32_t columns = (uint32_t)strlen(label) * (KEYBOARD_LABEL_COLUMNS + 1) - 1;
    uint32_t scale = height / (KEYBOARD_LABEL_ROWS * 2);
    uint32_t horizontal_scale = width / (columns + 2);
    if (scale > horizontal_scale)
        scale = horizontal_scale;
    if (!scale)
        return;
    uint32_t left = key.left + (width - columns * scale) / 2;
    uint32_t top = key.top + (height - KEYBOARD_LABEL_ROWS * scale) / 2;
    for (; *label; ++label, left += (KEYBOARD_LABEL_COLUMNS + 1) * scale) {
        const uint8_t *glyph = glyphs[(unsigned char)*label];
        for (uint32_t y = 0; y < KEYBOARD_LABEL_ROWS; ++y)
            for (uint32_t x = 0; x < KEYBOARD_LABEL_COLUMNS; ++x)
                if (glyph[y] & (1u << (KEYBOARD_LABEL_COLUMNS - x - 1))) {
                    uint32_t start_x = left + x * scale, start_y = top + y * scale;
                    fill_rectangle(pixels, stride, (KeyboardRectangle){start_x, start_y, start_x + scale,
                                                                       start_y + scale}, UINT32_MAX);
                }
    }
}

void windowing_draw_osk_locked(WindowingState *state, const WindowingOskFrame *frame, void *pixels,
                               size_t stride, bool rgba)
{
    const WindowingFloatingKeyboard *keyboard = &state->display.keyboard;
    fill_rectangle(pixels, stride, (KeyboardRectangle){0, 0, frame->width, frame->height}, UINT32_C(0xff202020));
    for (uint32_t row = 0; row < KEYBOARD_ROWS; ++row) {
        for (uint32_t column = 0; column < row_length(row); ++column) {
            const KeyboardKey *key = &keyboard_rows[row][column];
            KeyboardRectangle rectangle = key_rectangle(frame, row, column);
            bool selected = row == keyboard->selection_row && column == keyboard->selection_column;
            bool toggled = (keyboard->shifted && key->kind == KEYBOARD_SHIFT) ||
                           (keyboard->caps && key->kind == KEYBOARD_CAPS);
            uint32_t color = selected || toggled
                ? (rgba ? UINT32_C(0xffa05a20) : UINT32_C(0xff205aa0)) : UINT32_C(0xff454545);
            fill_rectangle(pixels, stride, rectangle, color);
            draw_label(pixels, stride, rectangle, keyboard->shifted && key->shifted ? key->shifted : key->label);
        }
    }
}

RuntimeStatus windowing_osk_frame(RuntimeContext *runtime, uint32_t width, uint32_t height,
                                  WindowingOskFrame *out_frame)
{
    if (!width || !height || !out_frame)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        if (!windowing_osk_layout(state, width, height, out_frame))
            status = RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_osk_copy(RuntimeContext *runtime, uint32_t width, uint32_t height, void *pixels,
                                 size_t stride, bool rgba, uint32_t *out_generation)
{
    if (!width || !height || !pixels || !out_generation)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        WindowingOskFrame frame;
        if (!windowing_osk_layout(state, width, height, &frame)) {
            status = RUNTIME_STATUS_NOT_FOUND;
        } else if (stride / sizeof(uint32_t) < frame.width || stride > SIZE_MAX / frame.height) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else {
            windowing_draw_osk_locked(state, &frame, pixels, stride, rgba);
            *out_generation = frame.generation;
        }
        windowing_unlock_state(state);
    }
    return status;
}

static void set_keyboard_opacity(uint32_t *pixels, size_t stride, const WindowingOskFrame *frame)
{
    const uint32_t alpha = UINT32_C(0xcc000000);
    const uint32_t rgb_mask = UINT32_C(0x00ffffff);
    for (uint32_t row = 0; row < frame->height; ++row) {
        uint32_t *line = pixels + row * stride;
        for (uint32_t column = 0; column < frame->width; ++column)
            line[column] = (line[column] & rgb_mask) | alpha;
    }
}

RuntimeStatus windowing_osk_copy_blended(RuntimeContext *runtime, uint32_t width, uint32_t height, void *pixels,
                                         size_t stride, bool full_size, uint32_t *out_generation)
{
    if (!width || !height || !pixels || !out_generation || stride % sizeof(uint32_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingOskFrame frame;
    if (!windowing_osk_layout(state, width, height, &frame)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        const uint32_t columns = full_size ? width : frame.width;
        const uint32_t rows = full_size ? height : frame.height;
        if (stride / sizeof(uint32_t) < columns || stride > SIZE_MAX / rows) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else {
            uint32_t *keyboard = pixels;
            if (full_size) {
                for (uint32_t row = 0; row < rows; ++row)
                    memset((uint8_t *)pixels + row * stride, 0, (size_t)columns * sizeof(uint32_t));
                keyboard += (size_t)frame.y * (stride / sizeof(uint32_t)) + frame.x;
            }
            windowing_draw_osk_locked(state, &frame, keyboard, stride, false);
            set_keyboard_opacity(keyboard, stride / sizeof(uint32_t), &frame);
            *out_generation = frame.generation;
        }
    }
    windowing_unlock_state(state);
    return status;
}
