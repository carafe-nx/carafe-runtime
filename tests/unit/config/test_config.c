#ifdef NDEBUG
#undef NDEBUG
#endif

#include "config.h"
#include "runtime.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void assert_defaults(const CarafeConfig *config)
{
    assert(config->executable_path[0] == '\0');
    assert(config->working_directory[0] == '\0');
    assert(config->save_path[0] == '\0');
    assert(config->overlay_path[0] == '\0');
    assert(config->argument_count == 0);
    assert(config->environment_count == 0);
    assert(config->graphics.width == 1280);
    assert(config->graphics.height == 720);
    assert(config->graphics.frame_rate_limit == 0);
    assert(config->graphics.vsync);
    assert(config->graphics.renderer == CARAFE_CONFIG_RENDERER_AUTO);
    assert(config->input.profile[0] == '\0');
    assert(config->input.mode == CARAFE_CONFIG_INPUT_CONTROLLER);
    assert(config->input.left_deadzone_percent == 15);
    assert(config->input.right_deadzone_percent == 15);
    assert(config->input.controller_binding_count == 0);
    assert(config->audio.volume_percent == 100);
    assert(config->audio.latency_ms == 0);
    assert(config->logging.level == CARAFE_CONFIG_LOG_INFO);
    assert(config->logging.budget_bytes == CARAFE_CONFIG_MAX_LOG_BUDGET_BYTES);
}

static void test_defaults(void)
{
    CarafeConfig config;
    memset(&config, 0xff, sizeof(config));
    assert(config_defaults(&config) == RUNTIME_STATUS_OK);
    assert_defaults(&config);
    assert(config_parse(" \r\n\t{}", sizeof(" \r\n\t{}") - 1, &config) == RUNTIME_STATUS_OK);
    assert_defaults(&config);
    static const char partial[] = "{\"graphics\":{\"vsync\":true},\"input\":{},\"arguments\":[],\"environment\":{}}";
    assert(config_parse(partial, sizeof(partial) - 1, &config) == RUNTIME_STATUS_OK);
    assert_defaults(&config);
}

static void write_fixture(const char *text, size_t length)
{
    FILE *file = fopen(CARAFE_CONFIG_FILENAME, "wb");
    assert(file != NULL);
    assert(fwrite(text, 1, length, file) == length);
    assert(fclose(file) == 0);
}

static void test_file_configuration(void)
{
    static const char document[] =
        "{\r\n"
        "  \"executable_path\": \"C:\\\\Games\\\\game.exe\",\n"
        "  \"working_directory\": \"C:\\\\Games\",\n"
        "  \"save_path\": \"sdmc:\\/save\",\n"
        "  \"overlay_path\": \"romfs:/overlay\",\n"
        "  \"arguments\": [\"--message=\\\"quoted\\\"\", \"\\b\\f\\n\\r\\t\", \"\", \"\\u00e9\\u4e2d\\ud83c\\udfae\"],\n"
        "  \"environment\": {\"PATH_OVERRIDE\": \"\xc3\xa9\xe4\xb8\xad\xf0\x9f\x8e\xae\", \"EMPTY\": \"\"},\n"
        "  \"graphics\": {\"width\":1920,\"height\":1080,\"frame_rate_limit\":60,\"v\\u0073ync\":false,"
        "\"renderer\":\"dxvk\"},\n"
        "  \"input\": {\"profile\":\"arcade\",\"mode\":\"keyboard_mouse\",\"left_deadzone_percent\":20,"
        "\"right_deadzone_percent\":10,\"controller_mapping\":{\"A\":[1,256,65535],\"B\":[]}},\n"
        "  \"audio\": {\"volume_percent\":75,\"latency_ms\":48},\n"
        "  \"logging\": {\"level\":\"debug\",\"budget_bytes\":1048576}\n"
        "}\t\r\n";

    CarafeConfig config;
    write_fixture(document, sizeof(document) - 1);
    assert(config_load(CARAFE_CONFIG_FILENAME, &config) == RUNTIME_STATUS_OK);
    assert(strcmp(config.executable_path, "C:\\Games\\game.exe") == 0);
    assert(strcmp(config.working_directory, "C:\\Games") == 0);
    assert(strcmp(config.save_path, "sdmc:/save") == 0);
    assert(strcmp(config.overlay_path, "romfs:/overlay") == 0);
    assert(config.argument_count == 4);
    assert(strcmp(config.arguments[0], "--message=\"quoted\"") == 0);
    assert(strcmp(config.arguments[1], "\b\f\n\r\t") == 0);
    assert(strcmp(config.arguments[2], "") == 0);
    assert(strcmp(config.arguments[3], "\xc3\xa9\xe4\xb8\xad\xf0\x9f\x8e\xae") == 0);
    assert(config.environment_count == 2);
    assert(strcmp(config.environment[0].name, "PATH_OVERRIDE") == 0);
    assert(strcmp(config.environment[0].value, config.arguments[3]) == 0);
    assert(strcmp(config.environment[1].name, "EMPTY") == 0);
    assert(strcmp(config.environment[1].value, "") == 0);
    assert(config.graphics.width == 1920);
    assert(config.graphics.height == 1080);
    assert(config.graphics.frame_rate_limit == 60);
    assert(!config.graphics.vsync);
    assert(config.graphics.renderer == CARAFE_CONFIG_RENDERER_DXVK);
    assert(strcmp(config.input.profile, "arcade") == 0);
    assert(config.input.mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE);
    assert(config.input.left_deadzone_percent == 20);
    assert(config.input.right_deadzone_percent == 10);
    assert(config.input.controller_binding_count == 2);
    assert(strcmp(config.input.controller_mapping[0].source, "A") == 0);
    assert(config.input.controller_mapping[0].code_count == 3);
    assert(config.input.controller_mapping[0].codes[0] == 1);
    assert(config.input.controller_mapping[0].codes[1] == 256);
    assert(config.input.controller_mapping[0].codes[2] == UINT16_MAX);
    assert(strcmp(config.input.controller_mapping[1].source, "B") == 0);
    assert(config.input.controller_mapping[1].code_count == 0);
    assert(config.audio.volume_percent == 75);
    assert(config.audio.latency_ms == 48);
    assert(config.logging.level == CARAFE_CONFIG_LOG_DEBUG);
    assert(config.logging.budget_bytes == 1024 * 1024);

    assert(remove(CARAFE_CONFIG_FILENAME) == 0);
    assert(config_load(NULL, &config) == RUNTIME_STATUS_OK);
    assert_defaults(&config);
}

static void test_malformed_documents(void)
{
    static const char *const invalid[] = {
        "",
        "[]",
        "{}{}",
        "{/" "* comment *" "/}",
        "{\"arguments\" [\"a\"]}",
        "{\"arguments\":[\"a\" \"b\"]}",
        "{\"arguments\":[\"a\",]}",
        "{\"arguments\":[\"a\"",
        "{\"arguments\":[true]}",
        "{\"arguments\":[\"\\q\"]}",
        "{\"arguments\":[\"\\uD800\"]}",
        "{\"arguments\":[\"\\uDFFF\"]}",
        "{\"arguments\":[\"\\uD800\\u0001\"]}",
        "{\"arguments\":[\"\\uGGGG\"]}",
        "{\"arguments\":[\"\\u0000\"]}",
        "{\"arguments\":[\"line\nbreak\"]}",
        "{\"arguments\":[\"\xc0\x80\"]}",
        "{\"arguments\":[\"\xed\xa0\x80\"]}",
        "{\"arguments\":[\"\xf4\x90\x80\x80\"]}",
        "{\"arguments\":[\"\xe4",
        "{\"graphics\":{\"width\":01}}",
        "{\"graphics\":{\"width\":+320}}",
        "{\"graphics\":{\"width\":- 320}}",
        "{\"graphics\":{\"width\":320.0}}",
        "{\"graphics\":{\"width\":32e1}}",
        "{\"graphics\":{\"vsync\":1}}",
        "{\"graphics\":{\"vsync\":truex}}",
        "{\"graphics\":{\"renderer\":\"unknown\"}}",
        "{\"graphics\":{\"height\":null}}",
        "{\"graphics\":{\"width\":640,\"width\":720}}",
        "{\"audio\":{},\"\\u0061udio\":{}}",
        "{\"audio\":{},}",
        "{\"logging\":{\"budget_bytes\":8,\"unknown\":0}}",
        "{\"environment\":{\"NAME\":\"first\",\"N\\u0041ME\":\"second\"}}",
        "{\"environment\":{\"BAD=NAME\":\"value\"}}",
        "{\"environment\":{\"\":\"value\"}}",
        "{\"input\":{\"controller_mapping\":{\"A\":[-1]}}}",
        "{\"input\":{\"controller_mapping\":{\"A\":[65536]}}}",
        "{\"input\":{\"controller_mapping\":{\"A\":[],\"A\":[]}}}",
    };
    CarafeConfig config;
    for (size_t index = 0; index < sizeof(invalid) / sizeof(invalid[0]); ++index) {
        RuntimeStatus status = config_parse(invalid[index], strlen(invalid[index]), &config);
        if (status != RUNTIME_STATUS_INVALID_ARGUMENT) {
            fprintf(stderr, "Unexpected status %d for case %zu\n", (int)status, index);
        }
        assert(status == RUNTIME_STATUS_INVALID_ARGUMENT);
        assert_defaults(&config);
    }

    static const char embedded_null[] = "{}\0{}";
    assert(config_parse(embedded_null, sizeof(embedded_null) - 1, &config) == RUNTIME_STATUS_INVALID_ARGUMENT);
    static const char invalid_file[] = "{\"executable_path\":\"partial.exe\",\"input\":false}";
    write_fixture(invalid_file, sizeof(invalid_file) - 1);
    assert(config_load(NULL, &config) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert_defaults(&config);
    assert(remove(CARAFE_CONFIG_FILENAME) == 0);
}

static void test_clamping(void)
{
    static const char document[] =
        "{\"graphics\":{\"width\":-999999999999999999999,\"height\":999999999999999999999,"
        "\"frame_rate_limit\":121},\"input\":{\"left_deadzone_percent\":-1,\"right_deadzone_percent\":200},"
        "\"audio\":{\"volume_percent\":101,\"latency_ms\":501},\"logging\":{\"budget_bytes\":4294967296}}";
    CarafeConfig config;
    assert(config_parse(document, sizeof(document) - 1, &config) == RUNTIME_STATUS_OK);
    assert(config.graphics.width == CARAFE_CONFIG_MIN_WIDTH);
    assert(config.graphics.height == CARAFE_CONFIG_MAX_HEIGHT);
    assert(config.graphics.frame_rate_limit == CARAFE_CONFIG_MAX_FRAME_RATE);
    assert(config.input.left_deadzone_percent == 0);
    assert(config.input.right_deadzone_percent == CARAFE_CONFIG_MAX_PERCENT);
    assert(config.audio.volume_percent == CARAFE_CONFIG_MAX_PERCENT);
    assert(config.audio.latency_ms == CARAFE_CONFIG_MAX_AUDIO_LATENCY_MS);
    assert(config.logging.budget_bytes == CARAFE_CONFIG_MAX_LOG_BUDGET_BYTES);
}

static void test_file_size_limit(void)
{
    char document[CARAFE_CONFIG_DOCUMENT_LIMIT + 1];
    memset(document, ' ', sizeof(document));
    memcpy(document, "{}", sizeof("{}") - 1);
    CarafeConfig config;
    write_fixture(document, CARAFE_CONFIG_DOCUMENT_LIMIT);
    assert(config_load(NULL, &config) == RUNTIME_STATUS_OK);
    assert_defaults(&config);
    write_fixture(document, sizeof(document));
    assert(config_load(NULL, &config) == RUNTIME_STATUS_LIMIT_REACHED);
    assert_defaults(&config);
    assert(remove(CARAFE_CONFIG_FILENAME) == 0);
}

static void test_field_size_limits(void)
{
    static const char argument_start[] = "{\"arguments\":[\"";
    static const char argument_end[] = "\"]}";
    char document[sizeof(argument_start) + CARAFE_CONFIG_ARGUMENT_CAPACITY + sizeof(argument_end)];
    memcpy(document, argument_start, sizeof(argument_start) - 1);
    char *argument = document + sizeof(argument_start) - 1;
    memset(argument, 'a', CARAFE_CONFIG_ARGUMENT_CAPACITY);
    memcpy(argument + CARAFE_CONFIG_ARGUMENT_CAPACITY, argument_end, sizeof(argument_end));

    CarafeConfig config;
    assert(config_parse(document, strlen(document), &config) == RUNTIME_STATUS_LIMIT_REACHED);
    assert_defaults(&config);
    memcpy(argument + CARAFE_CONFIG_ARGUMENT_CAPACITY - 1, argument_end, sizeof(argument_end));
    assert(config_parse(document, strlen(document), &config) == RUNTIME_STATUS_OK);
    assert(strlen(config.arguments[0]) == CARAFE_CONFIG_ARGUMENT_CAPACITY - 1);

    static const char chord[] = "{\"input\":{\"controller_mapping\":{\"A\":[1,2,3,4,5]}}}";
    assert(config_parse(chord, sizeof(chord) - 1, &config) == RUNTIME_STATUS_LIMIT_REACHED);
    assert_defaults(&config);
}

static void test_argument_count_limit(void)
{
    static const char prefix[] = "{\"arguments\":[";
    static const char entry[] = "\"\",";
    static const char suffix[] = "]}";
    char document[sizeof(prefix) + (CARAFE_CONFIG_MAX_ARGUMENTS + 1) * (sizeof(entry) - 1) + sizeof(suffix)];
    memcpy(document, prefix, sizeof(prefix) - 1);
    char *end = document + sizeof(prefix) - 1;
    for (size_t index = 0; index < CARAFE_CONFIG_MAX_ARGUMENTS; ++index) {
        memcpy(end, entry, sizeof(entry) - 1);
        end += sizeof(entry) - 1;
    }

    CarafeConfig config;
    memcpy(end - 1, suffix, sizeof(suffix));
    assert(config_parse(document, strlen(document), &config) == RUNTIME_STATUS_OK);
    assert(config.argument_count == CARAFE_CONFIG_MAX_ARGUMENTS);

    end[-1] = ',';
    memcpy(end, entry, sizeof(entry) - 1);
    memcpy(end + sizeof(entry) - 2, suffix, sizeof(suffix));
    assert(config_parse(document, strlen(document), &config) == RUNTIME_STATUS_LIMIT_REACHED);
    assert_defaults(&config);
}

static void test_invalid_arguments(void)
{
    CarafeConfig config;
    assert(config_defaults(NULL) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(config_parse(NULL, 0, &config) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert_defaults(&config);
    assert(config_parse("{}", 2, NULL) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(config_load("", &config) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert_defaults(&config);
    assert(config_load(NULL, NULL) == RUNTIME_STATUS_INVALID_ARGUMENT);
}

static void test_module_registration(void)
{
    static const RuntimeModule logging = { .name = "logging" };
    RuntimeContext *context;
    assert(strcmp(carafe_config_module.name, "config") == 0);
    assert(strcmp(carafe_config_module.dependencies[0], "logging") == 0);
    assert(carafe_config_module.dependencies[1] == NULL);
    assert(runtime_create(&context) == RUNTIME_STATUS_OK);
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
    assert(runtime_discover_modules(context) == RUNTIME_STATUS_OK);
#else
    assert(runtime_register_module(context, &carafe_config_module) == RUNTIME_STATUS_OK);
#endif
    assert(runtime_initialize(context) == RUNTIME_STATUS_MISSING_DEPENDENCY);
    assert(runtime_register_module(context, &logging) == RUNTIME_STATUS_OK);
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

int main(void)
{
    test_defaults();
    test_file_configuration();
    test_malformed_documents();
    test_clamping();
    test_file_size_limit();
    test_field_size_limits();
    test_argument_count_limit();
    test_invalid_arguments();
    test_module_registration();
    return 0;
}
