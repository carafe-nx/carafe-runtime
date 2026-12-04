#ifndef CARAFE_EXTENSION_CONFIG_H
#define CARAFE_EXTENSION_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CARAFE_CONFIG_FILENAME "carafe.json"

enum {
    CARAFE_CONFIG_DOCUMENT_LIMIT = 64 * 1024,
    CARAFE_CONFIG_PATH_CAPACITY = 1024,
    CARAFE_CONFIG_ARGUMENT_CAPACITY = 256,
    CARAFE_CONFIG_NAME_CAPACITY = 64,
    CARAFE_CONFIG_ENVIRONMENT_VALUE_CAPACITY = 512,
    CARAFE_CONFIG_MAX_ARGUMENTS = 32,
    CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES = 32,
    CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS = 24,
    CARAFE_CONFIG_MAX_CHORD_CODES = 4,
    CARAFE_CONFIG_MIN_WIDTH = 320,
    CARAFE_CONFIG_MAX_WIDTH = 3840,
    CARAFE_CONFIG_MIN_HEIGHT = 240,
    CARAFE_CONFIG_MAX_HEIGHT = 2160,
    CARAFE_CONFIG_MAX_FRAME_RATE = 120,
    CARAFE_CONFIG_MAX_PERCENT = 100,
    CARAFE_CONFIG_MAX_AUDIO_LATENCY_MS = 500,
    CARAFE_CONFIG_MAX_LOG_BUDGET_BYTES = 512 * 1024 * 1024
};

typedef enum CarafeConfigRenderer {
    CARAFE_CONFIG_RENDERER_AUTO,
    CARAFE_CONFIG_RENDERER_WINED3D,
    CARAFE_CONFIG_RENDERER_DXVK,
    CARAFE_CONFIG_RENDERER_DXVK_VKD3D
} CarafeConfigRenderer;

typedef enum CarafeConfigInputMode {
    CARAFE_CONFIG_INPUT_CONTROLLER,
    CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE
} CarafeConfigInputMode;

typedef enum CarafeConfigLogLevel {
    CARAFE_CONFIG_LOG_OFF,
    CARAFE_CONFIG_LOG_ERROR,
    CARAFE_CONFIG_LOG_WARN,
    CARAFE_CONFIG_LOG_INFO,
    CARAFE_CONFIG_LOG_DEBUG,
    CARAFE_CONFIG_LOG_TRACE
} CarafeConfigLogLevel;

typedef struct CarafeConfigGraphics {
    uint32_t width;
    uint32_t height;
    uint32_t frame_rate_limit;
    bool vsync;
    CarafeConfigRenderer renderer;
} CarafeConfigGraphics;

typedef struct CarafeConfigControllerBinding {
    char source[CARAFE_CONFIG_NAME_CAPACITY];
    uint32_t code_count;
    uint16_t codes[CARAFE_CONFIG_MAX_CHORD_CODES];
} CarafeConfigControllerBinding;

typedef struct CarafeConfigInput {
    char profile[CARAFE_CONFIG_NAME_CAPACITY];
    CarafeConfigInputMode mode;
    uint32_t left_deadzone_percent;
    uint32_t right_deadzone_percent;
    uint32_t controller_binding_count;
    CarafeConfigControllerBinding controller_mapping[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS];
} CarafeConfigInput;

typedef struct CarafeConfigAudio {
    uint32_t volume_percent;
    uint32_t latency_ms;
} CarafeConfigAudio;

typedef struct CarafeConfigLogging {
    CarafeConfigLogLevel level;
    uint32_t budget_bytes;
} CarafeConfigLogging;

typedef struct CarafeConfigEnvironmentOverride {
    char name[CARAFE_CONFIG_NAME_CAPACITY];
    char value[CARAFE_CONFIG_ENVIRONMENT_VALUE_CAPACITY];
} CarafeConfigEnvironmentOverride;

/* Owns all values inline. Strings are NUL-terminated UTF-8. Empty paths and profile
 * select caller policy. Arguments exclude argv[0]. A zero frame rate is unlimited,
 * zero audio latency is automatic, and zero log budget disables log retention.
 */
typedef struct CarafeConfig {
    char executable_path[CARAFE_CONFIG_PATH_CAPACITY];
    char working_directory[CARAFE_CONFIG_PATH_CAPACITY];
    char save_path[CARAFE_CONFIG_PATH_CAPACITY];
    char overlay_path[CARAFE_CONFIG_PATH_CAPACITY];
    uint32_t argument_count;
    char arguments[CARAFE_CONFIG_MAX_ARGUMENTS][CARAFE_CONFIG_ARGUMENT_CAPACITY];
    uint32_t environment_count;
    CarafeConfigEnvironmentOverride environment[CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES];
    CarafeConfigGraphics graphics;
    CarafeConfigInput input;
    CarafeConfigAudio audio;
    CarafeConfigLogging logging;
} CarafeConfig;

/* Fills caller-owned storage with defaults: 1280x720, VSync on, automatic
 * renderer, controller mode with 15% stick deadzones, full volume, automatic
 * audio latency, info logging and the maximum log budget. NULL is invalid.
 */
RuntimeStatus config_defaults(CarafeConfig *out_config);

/* Reads exactly length bytes from a borrowed UTF-8 JSON object. Keys match struct
 * fields except counts, which are derived. Arguments are a string array. Environment
 * is an object of exact, nonempty names without '=' mapped to strings. Controller
 * mapping is an object of nonempty source names mapped to uint16 code arrays
 * (empty unbinds).
 * Renderer values are auto, wined3d, dxvk and dxvk_vkd3d. Input modes are controller
 * and keyboard_mouse. Log levels are off, error, warn, info, debug and trace.
 * Omitted fields keep defaults. Integer settings clamp to the published bounds.
 * Invalid syntax, unknown or duplicate keys, and wrong types return INVALID_ARGUMENT.
 * Capacity overflow returns LIMIT_REACHED. Any failure leaves defaults in out_config.
 * The input and output must not overlap.
 */
RuntimeStatus config_parse(const char *json, size_t length, CarafeConfig *out_config);

/* Opens path (NULL selects carafe.json in the current directory). A missing file
 * succeeds with defaults. Permission and other I/O failures remain errors. The
 * result and parse errors otherwise follow config_parse. Path must not alias output.
 */
RuntimeStatus config_load(const char *path, CarafeConfig *out_config);

/* Static descriptor for hosts that register modules explicitly. */
extern const RuntimeModule carafe_config_module;

#ifdef __cplusplus
}
#endif

#endif
