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
#define CARAFE_CONFIG_PACKAGED_PATH "romfs:/carafe/carafe.json"
#define CARAFE_CONFIG_SAVE_OVERRIDE_PATH "save:/carafe.json"

enum {
    CARAFE_CONFIG_DOCUMENT_LIMIT = 64 * 1024,
    CARAFE_CONFIG_PATH_CAPACITY = 1024,
    CARAFE_CONFIG_ARGUMENT_CAPACITY = 256,
    CARAFE_CONFIG_NAME_CAPACITY = 64,
    CARAFE_CONFIG_ENVIRONMENT_VALUE_CAPACITY = 512,
    CARAFE_CONFIG_MAX_ARGUMENTS = 32,
    CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES = 32,
    CARAFE_CONFIG_MAX_OPTIONS = 128,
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

typedef enum CarafeConfigUpscaling {
    CARAFE_CONFIG_UPSCALING_OFF,
    CARAFE_CONFIG_UPSCALING_FSR,
    CARAFE_CONFIG_UPSCALING_INTEGER,
    CARAFE_CONFIG_UPSCALING_COUNT
} CarafeConfigUpscaling;

typedef enum CarafeConfigHud {
    CARAFE_CONFIG_HUD_OFF,
    CARAFE_CONFIG_HUD_FPS,
    CARAFE_CONFIG_HUD_COMPACT,
    CARAFE_CONFIG_HUD_FULL,
    CARAFE_CONFIG_HUD_COUNT
} CarafeConfigHud;

typedef enum CarafeConfigFlow {
    CARAFE_CONFIG_FLOW_EIGHTH,
    CARAFE_CONFIG_FLOW_QUARTER,
    CARAFE_CONFIG_FLOW_HALF,
    CARAFE_CONFIG_FLOW_COUNT
} CarafeConfigFlow;

typedef enum CarafeConfigWindowOutput {
    CARAFE_CONFIG_WINDOW_AUTO,
    CARAFE_CONFIG_WINDOW_FRAMEBUFFER,
    CARAFE_CONFIG_WINDOW_COMPOSITOR,
    CARAFE_CONFIG_WINDOW_COUNT
} CarafeConfigWindowOutput;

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
    CarafeConfigUpscaling upscaling;
    uint32_t sharpness_percent;
    CarafeConfigHud hud;
    bool lsfg;
    bool lsfg_performance;
    CarafeConfigFlow lsfg_flow;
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
    bool keyboard_auto;
    uint32_t gyro_mode;
    uint32_t gyro_button;
    bool gyro_detached;
    uint32_t gyro_joycon;
    uint32_t gyro_sensitivity;
    uint32_t pointer_visible;
    uint32_t controller_binding_count;
    CarafeConfigControllerBinding controller_mapping[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS];
    uint32_t keyboard_binding_count;
    CarafeConfigControllerBinding keyboard_mapping[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS];
    uint32_t pad_binding_count;
    CarafeConfigControllerBinding pad_mapping[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS];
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

typedef struct CarafeConfigOption {
    char name[CARAFE_CONFIG_NAME_CAPACITY];
    char value[CARAFE_CONFIG_NAME_CAPACITY];
} CarafeConfigOption;

/* Static catalog entry; NULL values represent the default supplied by the backend. */
typedef struct CarafeConfigOptionSpec {
    const char *name;
    const char *runtime_key;
    const char *const *values;
    size_t value_count;
    size_t default_index;
} CarafeConfigOptionSpec;

/* Owns all values inline. Strings are NUL-terminated UTF-8. Empty paths and profile
 * select caller policy. Arguments exclude argv[0]. A zero frame rate is unlimited,
 * zero audio latency is automatic, and zero log budget disables log retention.
 */
typedef struct CarafeConfig {
    char title[CARAFE_CONFIG_PATH_CAPACITY];
    char language[CARAFE_CONFIG_NAME_CAPACITY];
    char source_folder[CARAFE_CONFIG_PATH_CAPACITY];
    char source_executable[CARAFE_CONFIG_PATH_CAPACITY];
    char executable_path[CARAFE_CONFIG_PATH_CAPACITY];
    char working_directory[CARAFE_CONFIG_PATH_CAPACITY];
    char save_path[CARAFE_CONFIG_PATH_CAPACITY];
    char overlay_path[CARAFE_CONFIG_PATH_CAPACITY];
    uint32_t argument_count;
    char arguments[CARAFE_CONFIG_MAX_ARGUMENTS][CARAFE_CONFIG_ARGUMENT_CAPACITY];
    uint32_t environment_count;
    CarafeConfigEnvironmentOverride environment[CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES];
    uint32_t option_count;
    CarafeConfigOption options[CARAFE_CONFIG_MAX_OPTIONS];
    CarafeConfigGraphics graphics;
    CarafeConfigInput input;
    CarafeConfigWindowOutput window_output;
    bool verbose;
    bool profile;
    CarafeConfigAudio audio;
    CarafeConfigLogging logging;
    bool legacy_trial_pending;
    uint32_t legacy_failure_count;
} CarafeConfig;

/* Fills caller-owned storage with defaults: 1280x720, VSync on, automatic
 * renderer, FSR at 40%, controller mode with 5% stick deadzones, full volume, automatic
 * audio latency, info logging and the maximum log budget. NULL is invalid.
 */
RuntimeStatus config_defaults(CarafeConfig *out_config);

/* Reads exactly length bytes from a borrowed UTF-8 JSON object. Arguments are a string array. Environment
 * is an object of exact, nonempty names without '=' mapped to strings. Controller
 * mapping is an object of nonempty source names mapped to uint16 code arrays
 * (empty unbinds).
 * Input modes are controller and keyboardMouse (also keyboard_mouse).
 * Omitted fields keep defaults. Legacy integer settings clamp to the published bounds.
 * The desktop build-record settings, metadata and source objects are accepted.
 * Switch save_path, when supplied, must be on save:/.
 * Unknown fields are ignored. Invalid syntax, duplicate known keys and wrong
 * types return INVALID_ARGUMENT.
 * Capacity overflow returns LIMIT_REACHED. Any failure leaves defaults in out_config.
 * The input and output must not overlap.
 */
RuntimeStatus config_parse(const char *json, size_t length, CarafeConfig *out_config);

/* Opens path or the platform default. On host, NULL selects carafe.json in the current
 * directory. On Switch, NULL selects the packaged JSON or RomFS companion files before
 * falling back to the current directory. The title's save override is applied over these
 * defaults or the explicit packaged JSON path. A missing file does not fail the load.
 * An invalid override leaves the parsed base intact and returns its error.
 * Path must not alias output.
 */
RuntimeStatus config_load(const char *path, CarafeConfig *out_config);

/* Reads carafe/argv, carafe/title and the packaged executable's companion files.
 * NULL root selects romfs:. An unmarked package returns NOT_FOUND with defaults.
 */
RuntimeStatus config_load_packaged(const char *romfs_root, CarafeConfig *out_config);

/* Layers legacy settings for the packaged executable over config. The save root is borrowed.
 * Apply the current JSON override afterwards. If supplied, trial_config receives the
 * pre-trial settings when a trial exists, otherwise the effective settings. It must not alias config.
 * The Switch title save falls back to the same Program ID's SD trial and failure files.
 * Does not modify legacy files or change either output on failure.
 */
RuntimeStatus config_import_legacy(const char *save_root, CarafeConfig *config, CarafeConfig *trial_config);

/* Applies a JSON override transactionally. Omitted fields keep their values.
 * Options and named override maps merge by key, and null removes a named entry.
 * Arguments and complete binding layouts replace the corresponding arrays.
 */
RuntimeStatus config_apply_override(CarafeConfig *config, const char *json, size_t length);

/* Writes the runtime settings as JSON. NULL buffer queries the length, excluding NUL. */
RuntimeStatus config_serialize(const CarafeConfig *config, char *buffer, size_t capacity, size_t *out_length);

/* Writes changed settings relative to base. NULL buffer queries length, excluding NUL. */
RuntimeStatus config_serialize_delta(const CarafeConfig *config, const CarafeConfig *base,
                                      char *buffer, size_t capacity, size_t *out_length);

/* Atomically replaces a settings file. On Switch path must live on save:/ and only
 * settings differing from the title's packaged and legacy settings are written.
 * NULL selects the current directory on host or the title's save device on Switch.
 * Serialize calls targeting the same path. Success on Switch includes a device commit.
 */
RuntimeStatus config_save(const char *path, const CarafeConfig *config);

#ifdef __SWITCH__
/* Loads the packaged and legacy title settings without the live override or trial snapshot. */
RuntimeStatus config_load_title_base(const char *path, CarafeConfig *out_config);

/* Writes the title override against a borrowed startup base and queues its device commit. */
RuntimeStatus config_stage_title_override(RuntimeContext *runtime, const CarafeConfig *config, const CarafeConfig *base);

/* Persists or reads the effective settings that preceded a trial. */
RuntimeStatus config_save_trial_snapshot(const CarafeConfig *config);
RuntimeStatus config_load_trial_snapshot(CarafeConfig *out_config);
/* Clears either trial or consecutive failure state on the same title's storage. */
RuntimeStatus config_clear_trial(void);
RuntimeStatus config_clear_failures(void);
/* Persists one failed launch and returns the saturated consecutive failure count. */
RuntimeStatus config_record_failure(uint32_t previous, uint32_t *out_count);
#endif

/* Returns whether the path names a canonical location within the title's save device. */
bool config_is_switch_save_path(const char *path);

/* Returns the configured option or NULL, borrowing storage from config. */
const char *config_option(const CarafeConfig *config, const char *name);

/* Borrows the reference FEX and DXVK catalog for the lifetime of the program. */
const CarafeConfigOptionSpec *config_option_catalog(size_t *out_count);

/* Sets a catalog value or clears the override when value is NULL. */
RuntimeStatus config_set_option(CarafeConfig *config, const char *name, const char *value);

/* Returns the DXVK HUD expression for a valid HUD mode, or NULL. */
const char *config_hud_expression(CarafeConfigHud mode);

/* These are the frame rates published by the Carafe settings menu, in display order. */
extern const uint32_t carafe_config_frame_limits[];
extern const size_t carafe_config_frame_limit_count;

/* Static descriptor for hosts that register modules explicitly. */
extern const RuntimeModule carafe_config_module;

#ifdef __cplusplus
}
#endif

#endif
