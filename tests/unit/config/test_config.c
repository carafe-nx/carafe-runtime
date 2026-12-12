#ifdef NDEBUG
#undef NDEBUG
#endif

#include "config.h"
#include "runtime.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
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
    assert(config->input.left_deadzone_percent == 5);
    assert(config->input.right_deadzone_percent == 5);
    assert(config->input.keyboard_auto);
    assert(config->input.gyro_mode == 0);
    assert(config->input.gyro_button == 0);
    assert(!config->input.gyro_detached);
    assert(config->input.gyro_joycon == 2);
    assert(config->input.gyro_sensitivity == 100);
    assert(config->input.pointer_visible == 0);
    assert(config->input.keyboard_binding_count == CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS);
    assert(config->input.pad_binding_count == CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS);
    assert(config->input.keyboard_mapping[0].codes[0] == 0x100);
    assert(config->input.pad_mapping[0].codes[0] == 2);
    assert(config->graphics.upscaling == CARAFE_CONFIG_UPSCALING_FSR);
    assert(config->graphics.sharpness_percent == 40);
    assert(config->graphics.hud == CARAFE_CONFIG_HUD_OFF);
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
        "{\"logging\":{\"budget_bytes\":8,\"unknown\":01}}",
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

static void test_carafe_record(void)
{
    static const char document[] =
        "{\"formatVersion\":1,\"metadata\":{\"title\":\"A game\",\"icon\":{\"type\":\"default\"}},"
        "\"source\":{\"folder\":\"D:\\\\Games\\\\Test\",\"executable\":\"bin\\\\test.exe\",\"arch\":\"x64\","
        "\"arguments\":[\"quoted \\\"test\\\"\",\"\"]},"
        "\"settings\":{\"graphics\":{\"frameLimit\":45,\"vsync\":false,\"upscaling\":\"integer\","
        "\"sharpness\":60,\"hud\":\"compact\",\"lsfg\":true,\"lsfgPerformance\":false,\"lsfgFlow\":\"half\"},"
        "\"input\":{\"mode\":\"keyboardMouse\",\"leftDeadzone\":8,\"rightDeadzone\":10,\"keyboardAuto\":false,"
        "\"keys\":[{\"button\":\"A\",\"codes\":[256,32]}],\"pad\":[{\"button\":\"A\",\"codes\":[4]}]},"
        "\"system\":{\"windows\":\"framebuffer\"},\"debug\":{\"verbose\":true,\"profile\":true},"
        "\"options\":{\"fex-maxinst\":\"5000\",\"dxgi-maxDeviceMemory\":\"768\",\"fex-tso\":\"invalid\","
        "\"retired-option\":\"1\"},\"registry\":{\"future\":[null,true,-4.2e+5,{\"text\":\"\\u0000\"}]}}}";
    CarafeConfig config;
    assert(config_parse(document, sizeof(document) - 1, &config) == RUNTIME_STATUS_OK);
    assert(strcmp(config.title, "A game") == 0);
    assert(strcmp(config.source_folder, "D:\\Games\\Test") == 0);
    assert(strcmp(config.source_executable, "bin\\test.exe") == 0);
    assert(!config.executable_path[0]);
    assert(config.argument_count == 2);
    assert(strcmp(config.arguments[0], "quoted \"test\"") == 0);
    assert(config.graphics.frame_rate_limit == 45 && !config.graphics.vsync && config.graphics.lsfg);
    assert(config.graphics.upscaling == CARAFE_CONFIG_UPSCALING_INTEGER && config.graphics.sharpness_percent == 60);
    assert(config.graphics.hud == CARAFE_CONFIG_HUD_COMPACT && !config.graphics.lsfg_performance);
    assert(strcmp(config_hud_expression(config.graphics.hud), "api,fps,frametimes") == 0);
    assert(config.graphics.lsfg_flow == CARAFE_CONFIG_FLOW_HALF);
    assert(config.input.mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE && !config.input.keyboard_auto);
    assert(config.input.left_deadzone_percent == 8 && config.input.right_deadzone_percent == 10);
    assert(config.input.keyboard_binding_count == 1 && config.input.keyboard_mapping[0].codes[0] == 256);
    assert(config.input.pad_binding_count == 1 && config.input.pad_mapping[0].codes[0] == 4);
    assert(config.window_output == CARAFE_CONFIG_WINDOW_FRAMEBUFFER && config.verbose && config.profile);
    assert(strcmp(config_option(&config, "fex-maxinst"), "5000") == 0);
    assert(strcmp(config_option(&config, "dxgi-maxDeviceMemory"), "768") == 0);
    assert(config_option(&config, "fex-tso") == NULL);
    assert(config.option_count == 2);
    assert(config_set_option(&config, "fex-tso", "2") == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(config_set_option(&config, "fex-tso", "1") == RUNTIME_STATUS_OK);
    assert(strcmp(config_option(&config, "fex-tso"), "1") == 0);
    assert(config_set_option(&config, "fex-maxinst", NULL) == RUNTIME_STATUS_OK);
    assert(config_option(&config, "fex-maxinst") == NULL && config.option_count == 2);
}

static void test_runtime_overrides_and_round_trip(void)
{
    static const char base[] = "{\"title\":\"Mystery\",\"exe\":\"C:\\\\Games\\\\test.exe\","
        "\"args\":[\"two words\",\"line\\nquote\\\"\"],\"frameLimit\":60,\"fsr\":false,"
        "\"options\":{\"d3d9-forceAspectRatio\":\"\\\"16:9\\\"\"},\"save_path\":\"save:/game\"}";
    static const char override[] = "{\"lang\":\"pt-BR\",\"frameLimit\":40,\"vsync\":false,"
        "\"hud\":\"full\",\"input\":{\"mode\":\"keyboardMouse\"},\"unknown\":0.125}";
    static const char invalid_override[] = "{\"title\":\"Changed\",\"vsync\":true,\"hud\":\"invalid\"}";
    CarafeConfig config;
    assert(config_parse(base, sizeof(base) - 1, &config) == RUNTIME_STATUS_OK);
    assert(config_apply_override(&config, override, sizeof(override) - 1) == RUNTIME_STATUS_OK);
    assert(config_apply_override(&config, invalid_override, sizeof(invalid_override) - 1) ==
           RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(strcmp(config.title, "Mystery") == 0 && !config.graphics.vsync);
    assert(config.graphics.frame_rate_limit == 40 && config.graphics.upscaling == CARAFE_CONFIG_UPSCALING_OFF);
    assert(config.input.mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE);
    assert(config_save("", &config) == RUNTIME_STATUS_INVALID_ARGUMENT);

    size_t written;
    assert(config_serialize(&config, NULL, 0, &written) == RUNTIME_STATUS_OK);
    char *json = malloc(written + 1);
    assert(json != NULL);
    assert(config_serialize(&config, json, written, &written) == RUNTIME_STATUS_LIMIT_REACHED);
    assert(config_serialize(&config, json, written + 1, &written) == RUNTIME_STATUS_OK);
    assert(strlen(json) == written);
    CarafeConfig restored;
    assert(config_parse(json, written, &restored) == RUNTIME_STATUS_OK);
    assert(strcmp(config.arguments[1], restored.arguments[1]) == 0);
    assert(strcmp(config_option(&restored, "d3d9-forceAspectRatio"), "\"16:9\"") == 0);
    assert(strcmp(restored.language, "pt-BR") == 0);
    assert(restored.graphics.hud == CARAFE_CONFIG_HUD_FULL);
    assert(config_save(NULL, &config) == RUNTIME_STATUS_OK);
    assert(config_load(NULL, &restored) == RUNTIME_STATUS_OK);
    assert(strcmp(restored.executable_path, config.executable_path) == 0 && !restored.graphics.vsync);
    config.graphics.frame_rate_limit = 0;
    assert(config_save(NULL, &config) == RUNTIME_STATUS_OK);
    assert(config_load(NULL, &restored) == RUNTIME_STATUS_OK && restored.graphics.frame_rate_limit == 0);
    assert(remove(CARAFE_CONFIG_FILENAME) == 0);
    free(json);
}

static void test_packaged_carafe_files(void)
{
    CarafeConfig config;
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(strcmp(config.title, "Example Game") == 0);
    assert(strcmp(config.executable_path, "sdmc:/switch/wine/drive_c/Games/Example Game/bin/Demo.EXE") == 0);
    assert(config.argument_count == 5 && config.arguments[1][0] == '\0');
    assert(strcmp(config.arguments[2], "with spaces") == 0);
    assert(strcmp(config.arguments[3], "quoted\"text") == 0);
    assert(strcmp(config.arguments[4], "C:\\Game path\\") == 0);
    assert(config.graphics.frame_rate_limit == 45 && !config.graphics.vsync);
    assert(config.graphics.upscaling == CARAFE_CONFIG_UPSCALING_INTEGER && config.graphics.sharpness_percent == 80);
    assert(config.graphics.hud == CARAFE_CONFIG_HUD_COMPACT && config.graphics.lsfg);
    assert(!config.graphics.lsfg_performance && config.graphics.lsfg_flow == CARAFE_CONFIG_FLOW_HALF);
    assert(config.window_output == CARAFE_CONFIG_WINDOW_COMPOSITOR && config.verbose);
    assert(config.input.mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE && !config.input.keyboard_auto);
    assert(config.input.left_deadzone_percent == 8 && config.input.right_deadzone_percent == 10);
    assert(config.input.keyboard_mapping[0].code_count == 2 && config.input.keyboard_mapping[0].codes[1] == 0x100);
    assert(config.input.keyboard_mapping[1].code_count == 0 && config.input.pad_mapping[0].codes[0] == 4);
    assert(strcmp(config_option(&config, "fex-maxinst"), "5000") == 0);
    assert(strcmp(config_option(&config, "d3d9-forceAspectRatio"), "\"16:9\"") == 0);
    assert(config_load_packaged("package-that-is-not-installed", &config) == RUNTIME_STATUS_NOT_FOUND);
    assert_defaults(&config);
}

static void test_carafe_validation(void)
{
    const char *invalid[] = {
        "{\"frameLimit\":50}", "{\"frameLimit\":-30}", "{\"fsr\":1}", "{\"graphics\":{\"sharpness\":99}}",
        "{\"lang\":\"unknown\"}", "{\"input\":{\"leftDeadzone\":26}}",
        "{\"input\":{\"keys\":[{\"button\":\"A\",\"codes\":[1,1]}]}}",
        "{\"input\":{\"pad\":[{\"button\":\"A\",\"codes\":[25]}]}}",
        "{\"input\":{\"pad\":[{\"button\":\"UNKNOWN\",\"codes\":[]}]}}",
        "{\"options\":{\"fex-tso\":\"0\",\"fex-tso\":\"1\"}}"
    };
    CarafeConfig config;
    for (size_t index = 0; index < sizeof(invalid) / sizeof(invalid[0]); ++index) {
        assert(config_parse(invalid[index], strlen(invalid[index]), &config) == RUNTIME_STATUS_INVALID_ARGUMENT);
        assert_defaults(&config);
    }
    assert(config_is_switch_save_path("save:/") && config_is_switch_save_path("save:/Games/demo.sav"));
    assert(!config_is_switch_save_path("sdmc:/Games/demo.sav") && !config_is_switch_save_path("save:/../demo.sav"));
    assert(!config_is_switch_save_path("save:/sdmc:/demo.sav") && !config_is_switch_save_path("save:/a\\b"));
}

static void write_legacy_fixture(const char *path, const char *contents)
{
    FILE *file = fopen(path, "wb");
    assert(file);
    assert(fputs(contents, file) >= 0);
    assert(fclose(file) == 0);
}

static void assert_legacy_fixture(const char *path, const char *contents)
{
    FILE *file = fopen(path, "rb");
    assert(file);
    for (const char *character = contents; *character; ++character)
        assert(fgetc(file) == (unsigned char)*character);
    assert(fgetc(file) == EOF && !ferror(file));
    assert(fclose(file) == 0);
}

static void test_legacy_config_import(void)
{
    static const char changes_path[] = "legacy/switch/wine/carafe/changes.txt";
    static const char trial_path[] = "legacy/switch/wine/carafe/trial.txt";
    static const char failures_path[] = "legacy/switch/wine/carafe/failures.txt";
    static const char merged_path[] = "legacy/switch/wine/carafe/merged";
    static const char program_path[] = "legacy/switch/wine/drive_c/Games/Example Game/bin/Demo.wine-nx.txt";
    static const char keys_path[] = "legacy/switch/wine/drive_c/Games/Example Game/bin/Demo.keys.txt";
    static const char program[] = "frame-limit=120\nFEX_MAXINST=7500\nd3d9.forceAspectRatio=\"4:3\"\n"
        "dxvk.customOption=Auto\n";
    static const char keys[] = "left-deadzone=19\nkey.A=0x13\nkey.B=0x44\n";
    static const char changes[] =
        "carafe-changes\t1\r\n"
        "program\tframe-limit\t-\r\n"
        "program\td3d9.forceAspectRatio\t-\n"
        "program\tFEX_TSOENABLED\t1\n"
        "program\tFEX_X87FASTSTACK\t0\n"
        "program\tdxvk.customOption\tTrue\n"
        "program\tupscaling\toff\n"
        "keys\tkey.A\t-\n"
        "keys\tpad.A\tnone\n"
        "box64\tBOX64_DYNAREC\t0\n";
    static const char trial[] = "carafe-changes\t1\nprogram\tframe-limit\t60\nkeys\tkey.A\t0x12";
    write_legacy_fixture(changes_path, changes);
    write_legacy_fixture(trial_path, trial);
    write_legacy_fixture(failures_path, "13\r\n");
    write_legacy_fixture(merged_path, "");
    write_legacy_fixture(program_path, program);
    write_legacy_fixture(keys_path, keys);

    CarafeConfig config, rollback;
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, &rollback) == RUNTIME_STATUS_OK);
    assert(config.graphics.frame_rate_limit == 45 && config.graphics.upscaling == CARAFE_CONFIG_UPSCALING_OFF);
    assert(config.input.left_deadzone_percent == 19);
    assert(config.input.keyboard_mapping[0].code_count == 2 && config.input.keyboard_mapping[0].codes[0] == 0x11);
    assert(config.input.pad_mapping[0].code_count == 0 && config.input.keyboard_mapping[1].codes[0] == 0x44);
    assert(strcmp(config_option(&config, "d3d9-forceAspectRatio"), "\"16:9\"") == 0);
    assert(strcmp(config_option(&config, "fex-tso"), "1") == 0);
    assert(strcmp(config_option(&config, "FEX_MAXINST"), "7500") == 0);
    assert(strcmp(config_option(&config, "FEX_X87FASTSTACK"), "0") == 0);
    assert(strcmp(config_option(&config, "dxvk.customOption"), "True") == 0);
    assert(config.legacy_trial_pending && config.legacy_failure_count == 13);
    assert(rollback.graphics.frame_rate_limit == 60 && rollback.input.keyboard_mapping[0].codes[0] == 0x12);

    CarafeConfig repeated;
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &repeated) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &repeated, NULL) == RUNTIME_STATUS_OK);
    assert(memcmp(&config, &repeated, sizeof(config)) == 0);
    static const char choices[] = "{\"frameLimit\":75,\"options\":{\"fex-tso\":\"0\"},"
        "\"input\":{\"key_overrides\":{\"A\":[17]}}}";
    assert(config_apply_override(&repeated, choices, sizeof(choices) - 1) == RUNTIME_STATUS_OK);
    assert(repeated.graphics.frame_rate_limit == 75 && repeated.input.keyboard_mapping[0].codes[0] == 17);
    assert(strcmp(config_option(&repeated, "fex-tso"), "0") == 0);
    assert(strcmp(config_option(&repeated, "FEX_MAXINST"), "7500") == 0);
    assert_legacy_fixture(changes_path, changes);
    assert_legacy_fixture(trial_path, trial);
    assert_legacy_fixture(failures_path, "13\r\n");
    assert_legacy_fixture(program_path, program);

    size_t snapshot_length;
    assert(config_serialize(&repeated, NULL, 0, &snapshot_length) == RUNTIME_STATUS_OK);
    char *snapshot = malloc(snapshot_length + 1);
    assert(snapshot);
    assert(config_serialize(&repeated, snapshot, snapshot_length + 1, &snapshot_length) == RUNTIME_STATUS_OK);
    write_legacy_fixture(trial_path, snapshot);
    free(snapshot);
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, &rollback) == RUNTIME_STATUS_OK);
    assert(config.legacy_trial_pending && config.legacy_failure_count == 13 && config.graphics.frame_rate_limit == 45);
    assert(rollback.graphics.frame_rate_limit == 75 && rollback.input.keyboard_mapping[0].codes[0] == 17);
    assert(strcmp(config_option(&rollback, "fex-tso"), "0") == 0);
    assert(strcmp(config_option(&rollback, "FEX_MAXINST"), "7500") == 0);
    assert(strcmp(config_option(&rollback, "FEX_X87FASTSTACK"), "0") == 0);
    assert(strcmp(config_option(&rollback, "dxvk.customOption"), "True") == 0);

    static const char damaged_changes[] = "invalid header\nprogram\tframe-limit\t60\n";
    write_legacy_fixture(changes_path, damaged_changes);
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, NULL) == RUNTIME_STATUS_OK);
    assert(config.graphics.frame_rate_limit == 120);
    assert(strcmp(config_option(&config, "dxvk.customOption"), "Auto") == 0);
    assert_legacy_fixture(changes_path, damaged_changes);
    assert(remove(changes_path) == 0);
    assert(remove(failures_path) == 0);
    assert(remove(trial_path) == 0);
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, NULL) == RUNTIME_STATUS_OK);
    assert(config.graphics.frame_rate_limit == 120 && config.input.left_deadzone_percent == 19);
    assert(!config.legacy_trial_pending && config.legacy_failure_count == 0);

    assert(remove(merged_path) == 0);
    write_legacy_fixture(trial_path, "");
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, &rollback) == RUNTIME_STATUS_OK);
    assert(config.graphics.frame_rate_limit == 120 && config.input.left_deadzone_percent == 19);
    assert(config.input.keyboard_mapping[1].codes[0] == 0x44);
    assert(config.legacy_trial_pending && rollback.graphics.frame_rate_limit == 45);
    assert_legacy_fixture(keys_path, keys);
    write_legacy_fixture(changes_path, "carafe-changes\t1\nprogram\tframe-limit\t60\n");
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, NULL) == RUNTIME_STATUS_OK);
    assert(config.graphics.frame_rate_limit == 60 && config.input.left_deadzone_percent == 19);
    assert(remove(changes_path) == 0);
    assert(remove(program_path) == 0 && remove(keys_path) == 0);
}

static void test_gyro_and_pointer_settings_parsing(void)
{
    CarafeConfig config, rollback;
    const char *program_path = "legacy/switch/wine/drive_c/Games/Example Game/bin/Demo.wine-nx.txt";
    const char *keys_path = "legacy/switch/wine/drive_c/Games/Example Game/bin/Demo.keys.txt";
    const char *changes_path = "legacy/switch/wine/carafe/changes.txt";
    static const char keys[] =
        "gyro-mode = 2\n"
        "gyro-button = 3\n"
        "gyro-detached = 1\n"
        "gyro-joycon = 1\n"
        "gyro-sensitivity = 250\n"
        "pointer-visible = 2\n";
    static const char invalid_keys[] =
        "gyro-mode = 9\n"
        "gyro-button = 12\n"
        "gyro-detached = 2\n"
        "gyro-joycon = 5\n"
        "gyro-sensitivity = 5\n"
        "pointer-visible = 4\n";

    write_legacy_fixture(program_path, "renderer=dxvk\n");
    write_legacy_fixture(keys_path, keys);
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, &rollback) == RUNTIME_STATUS_OK);
    assert(config.input.gyro_mode == 2);
    assert(config.input.gyro_button == 3);
    assert(config.input.gyro_detached);
    assert(config.input.gyro_joycon == 1);
    assert(config.input.gyro_sensitivity == 250);
    assert(config.input.pointer_visible == 2);

    write_legacy_fixture(keys_path, invalid_keys);
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, NULL) == RUNTIME_STATUS_OK);
    assert(config.input.gyro_mode == 0);
    assert(config.input.gyro_button == 0);
    assert(!config.input.gyro_detached);
    assert(config.input.gyro_joycon == 2);
    assert(config.input.gyro_sensitivity == 100);
    assert(config.input.pointer_visible == 0);

    write_legacy_fixture(keys_path, keys);
    write_legacy_fixture(changes_path, "carafe-changes\t1\nkeys\tgyro-mode\t-\nkeys\tgyro-detached\t-\n");
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &config) == RUNTIME_STATUS_OK);
    assert(config_import_legacy("legacy", &config, NULL) == RUNTIME_STATUS_OK);
    assert(config.input.gyro_mode == 0);
    assert(!config.input.gyro_detached);
    assert(config.input.gyro_sensitivity == 250);
    assert(remove(changes_path) == 0);
    assert(remove(program_path) == 0 && remove(keys_path) == 0);
}

static void test_factory_update_after_saving_delta(void)
{
    CarafeConfig base, settings, updated;
    assert(config_load_packaged(CARAFE_TEST_PACKAGE, &base) == RUNTIME_STATUS_OK);
    static const char environment[] = "{\"environment\":{\"Retain\":\"base\",\"Remove\":\"base\"}}";
    assert(config_apply_override(&base, environment, sizeof(environment) - 1) == RUNTIME_STATUS_OK);
    char delta[1024];
    size_t written;
    assert(config_serialize_delta(&base, &base, delta, sizeof(delta), &written) == RUNTIME_STATUS_OK);
    assert(strcmp(delta, "{}\n") == 0);

    settings = base;
    static const char changes[] = "{\"frameLimit\":60,\"options\":{\"fex-maxinst\":null,\"fex-tso\":\"1\"},"
        "\"input\":{\"key_overrides\":{\"A\":[]}},\"environment_overrides\":{\"Remove\":null,\"User\":\"kept\"}}";
    assert(config_apply_override(&settings, changes, sizeof(changes) - 1) == RUNTIME_STATUS_OK);
    assert(config_serialize_delta(&settings, &base, delta, sizeof(delta), &written) == RUNTIME_STATUS_OK);
    assert(!strstr(delta, "arguments") && !strstr(delta, "vsync") && !strstr(delta, "forceAspectRatio"));
    assert(!strstr(delta, "Retain") && !strstr(delta, "left_deadzone_percent"));

    updated = base;
    static const char new_factory[] = "{\"arguments\":[\"new item\"],\"vsync\":true,\"frameLimit\":30,"
        "\"options\":{\"d3d9-forceAspectRatio\":\"\\\"4:3\\\"\"},"
        "\"input\":{\"key_overrides\":{\"B\":[24]}},"
        "\"environment\":{\"Retain\":\"factory update\",\"Remove\":\"new value\",\"New\":\"default\"}}";
    assert(config_apply_override(&updated, new_factory, sizeof(new_factory) - 1) == RUNTIME_STATUS_OK);
    assert(config_apply_override(&updated, delta, written) == RUNTIME_STATUS_OK);
    assert(updated.argument_count == 1 && strcmp(updated.arguments[0], "new item") == 0);
    assert(updated.graphics.vsync && updated.graphics.frame_rate_limit == 60);
    assert(updated.input.keyboard_mapping[0].code_count == 0 && updated.input.keyboard_mapping[1].codes[0] == 24);
    assert(config_option(&updated, "fex-maxinst") == NULL);
    assert(strcmp(config_option(&updated, "d3d9-forceAspectRatio"), "\"4:3\"") == 0);
    assert(strcmp(config_option(&updated, "fex-tso"), "1") == 0);
    assert(updated.environment_count == 3 && strcmp(updated.environment[0].value, "factory update") == 0);
    assert(strcmp(updated.environment[1].name, "New") == 0 && strcmp(updated.environment[2].name, "User") == 0);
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
    test_carafe_record();
    test_runtime_overrides_and_round_trip();
    test_packaged_carafe_files();
    test_carafe_validation();
    test_legacy_config_import();
    test_gyro_and_pointer_settings_parsing();
    test_factory_update_after_saving_delta();
    return 0;
}
