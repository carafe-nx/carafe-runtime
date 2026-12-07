#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch/services/applet.h>

#include "config.h"
#include "display_recovery.h"
#include "display_settings_abi.h"
#include "file_system.h"
#include "frontend_runtime_log.h"
#include "frontend_settings.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const char log_path[] = "carafe-runtime.log";
static char report_path[FILE_SYSTEM_PATH_CAPACITY];
static unsigned shown;
static WineDisplayRelaunch shown_recovery;
static WineDisplayRelaunch user_channel;
static bool channel_present;

AppletType appletGetAppletType(void)
{
    return AppletType_Application;
}

Result appletPopLaunchParameter(AppletStorage *storage, AppletLaunchParameterKind kind)
{
    CHECK(kind == AppletLaunchParameterKind_UserChannel);
    if (!channel_present)
        return 1;
    channel_present = false;
    storage->active = true;
    return 0;
}

Result appletStorageGetSize(AppletStorage *storage, s64 *size)
{
    CHECK(storage->active);
    *size = sizeof(user_channel);
    return 0;
}

Result appletStorageRead(AppletStorage *storage, s64 offset, void *output, size_t size)
{
    CHECK(storage->active && offset == 0 && size == sizeof(user_channel));
    memcpy(output, &user_channel, size);
    return 0;
}

void appletStorageClose(AppletStorage *storage)
{
    CHECK(storage->active);
    storage->active = false;
}

RuntimeStatus wine_frontend_locate_runtime_log(void)
{
    return RUNTIME_STATUS_OK;
}

const char *wine_frontend_runtime_log_path(void)
{
    return log_path;
}

RuntimeStatus wine_frontend_locate_recovery(char *path, size_t capacity)
{
    CHECK(strlen(report_path) < capacity);
    strcpy(path, report_path);
    return RUNTIME_STATUS_OK;
}

void wine_bridge_display_show_recovery(const WineFrontendLaunch *launch, const WineDisplayRelaunch *relaunch,
                                       const char *path)
{
    CHECK(launch->config->legacy_trial_pending && path == log_path);
    shown_recovery = *relaunch;
    ++shown;
}

static void format_path(char *path, size_t capacity, const char *root, const char *relative)
{
    int size = snprintf(path, capacity, "%s/%s", root, relative);
    CHECK(size >= 0 && (size_t)size < capacity);
}

static const char *const frontend_variables[] = {
    "FEX_TSOENABLED", "FEX_SMCCHECKS", "FEX_X87REDUCEDPRECISION", "WINE_NX_FEX_WIDE_HOST", "WINE_NX_VERBOSE"
};
enum { FRONTEND_VARIABLE_COUNT = sizeof(frontend_variables) / sizeof(*frontend_variables) };

static RuntimeStatus capture_frontend_variable(void *context, const char *name, const char *value)
{
    const char **values = context;
    for (size_t index = 0; index < FRONTEND_VARIABLE_COUNT; ++index)
        if (!strcmp(name, frontend_variables[index]))
            values[index] = value;
    return RUNTIME_STATUS_OK;
}

static void test_frontend_environment(void)
{
    static const char overrides[] =
        "{\"debug\":{\"verbose\":true},\"options\":{\"fex-tso\":\"1\",\"fex-smc\":\"mtrack\",\"FEX_SMCCHECKS\":\"full\"},"
        "\"environment\":{\"FEX_X87REDUCEDPRECISION\":\"0\",\"WINE_NX_FEX_WIDE_HOST\":\"0\"}}";
    const char *const expected[][FRONTEND_VARIABLE_COUNT] = {
        {"0", "none", "1", UINTPTR_MAX > UINT32_MAX ? "1" : "0", NULL},
        {"1", "full", "0", "0", "1"}
    };
    CarafeConfig config = {0};
    for (size_t pass = 0; pass < sizeof(expected) / sizeof(*expected); ++pass) {
        for (size_t index = 0; index < FRONTEND_VARIABLE_COUNT; ++index)
            CHECK(unsetenv(frontend_variables[index]) == 0);
        if (pass)
            CHECK(config_parse(overrides, sizeof(overrides) - 1, &config) == RUNTIME_STATUS_OK);
        const char *guest[FRONTEND_VARIABLE_COUNT] = {0};
        CHECK(wine_frontend_emit_environment(&config, capture_frontend_variable, guest) == RUNTIME_STATUS_OK);
        CHECK(wine_frontend_apply_compatibility_environment(&config) == RUNTIME_STATUS_OK);
        if (!pass) {
            size_t count;
            const CarafeConfigOptionSpec *catalog = config_option_catalog(&count);
            for (size_t index = 0; index < count; ++index) {
                if (strncmp(catalog[index].runtime_key, "FEX_", sizeof("FEX_") - 1))
                    continue;
                const char *host = getenv(catalog[index].runtime_key);
                CHECK(host && !strcmp(host, catalog[index].values[catalog[index].default_index]));
            }
        }
        for (size_t index = 0; index < FRONTEND_VARIABLE_COUNT; ++index) {
            const char *value = expected[pass][index];
            CHECK(value ? guest[index] && !strcmp(guest[index], value) : !guest[index]);
            if (index + 1 < FRONTEND_VARIABLE_COUNT) {
                const char *host = getenv(frontend_variables[index]);
                CHECK(host && !strcmp(host, value));
            }
        }
    }
    for (size_t index = 0; index < FRONTEND_VARIABLE_COUNT; ++index)
        CHECK(unsetenv(frontend_variables[index]) == 0);
}

void test_display_recovery(void)
{
    test_frontend_environment();
    char root[] = "trial-recovery-XXXXXX";
    CHECK(mkdtemp(root));
    const char *const directories[] = {"switch", "switch/wine", "switch/wine/carafe"};
    char path[FILE_SYSTEM_PATH_CAPACITY];
    for (size_t index = 0; index < sizeof(directories) / sizeof(*directories); ++index) {
        format_path(path, sizeof(path), root, directories[index]);
        CHECK(mkdir(path, 0700) == 0);
    }
    format_path(path, sizeof(path), root, "switch/wine/carafe/trial.txt");
    FILE *trial = fopen(path, "w");
    CHECK(trial && fputs("carafe-changes\t1\nprogram\tframe-limit\t60\n", trial) >= 0 && fclose(trial) == 0);
    CarafeConfig config = {.executable_path = "sdmc:/switch/wine/drive_c/Games/Example.exe"};
    CHECK(config_import_legacy(root, &config, NULL) == RUNTIME_STATUS_OK && config.legacy_trial_pending);
    WineFrontendLaunch launch = {.config = &config};
    format_path(report_path, sizeof(report_path), root, "carafe-error.txt");
    CHECK(!wine_bridge_display_recover_launch(&launch) && !shown);
    CHECK(wine_display_record_guest_failure(report_path, 0, 0) == RUNTIME_STATUS_OK);
    CHECK(!wine_bridge_display_recover_launch(&launch) && !shown);

    static const uint32_t guest_failure = UINT32_C(0xc0000005);
    CHECK(wine_display_record_guest_failure(report_path, guest_failure, 12) == RUNTIME_STATUS_OK);
    CHECK(wine_bridge_display_recover_launch(&launch) && shown == 1);
    CHECK(shown_recovery.kind == WINE_DISPLAY_RELAUNCH_GUEST_FAILURE &&
          shown_recovery.code == guest_failure && shown_recovery.elapsed_seconds == 12);
    CHECK(!wine_bridge_display_recover_launch(&launch) && shown == 1);

    user_channel = (WineDisplayRelaunch){.magic = WINE_DISPLAY_RELAUNCH_MAGIC, .kind = WINE_DISPLAY_RELAUNCH_TRIAL};
    channel_present = true;
    CHECK(!wine_bridge_display_recover_launch(&launch) && shown == 1 && !channel_present);
    user_channel = (WineDisplayRelaunch){.magic = WINE_DISPLAY_RELAUNCH_MAGIC, .kind = WINE_DISPLAY_RELAUNCH_NATIVE_FAULT,
        .code = 7, .elapsed_seconds = 22, .pc = 0x1234};
    channel_present = true;
    CHECK(wine_bridge_display_recover_launch(&launch) && shown == 2 && !channel_present);
    CHECK(shown_recovery.kind == WINE_DISPLAY_RELAUNCH_NATIVE_FAULT && shown_recovery.pc == user_channel.pc);

    CHECK(remove(path) == 0);
    for (size_t index = sizeof(directories) / sizeof(*directories); index > 0; --index) {
        format_path(path, sizeof(path), root, directories[index - 1]);
        CHECK(rmdir(path) == 0);
    }
    CHECK(rmdir(root) == 0);
}
