#include <stdlib.h>

#include "windowing.h"
#include "wine_bridge.h"

#if CARAFE_ENABLE_CONFIG
#include "config.h"
#endif

#if CARAFE_SWITCH_WINE_FRONTEND
#include <switch/result.h>
#include <switch/runtime/devices/romfs_dev.h>
#include <unistd.h>
#elif defined(__ELF__)
extern const WineFrontendOps *wine_bridge_linked_frontend(void) __attribute__((weak));
#endif

static RuntimeStatus invoke_frontend(const WineFrontendOps *operations, const WineFrontendLaunch *launch)
{
    if (!operations)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = operations->initialize ? operations->initialize(operations->context, launch) :
                                                   RUNTIME_STATUS_OK;
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = operations->run(operations->context, launch);
    if (operations->shutdown)
        operations->shutdown(operations->context, launch);
    return status;
}

#if CARAFE_ENABLE_CONFIG
static RuntimeStatus launch_configured(const WineFrontendOps *operations, WineFrontendLaunch launch)
{
    CarafeConfig *config = malloc(sizeof(*config));
    if (!config)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    const char *path = NULL;
#if CARAFE_SWITCH_WINE_FRONTEND
    static const char packaged_config[] = "romfs:/carafe/carafe.json";
    if (access(packaged_config, F_OK) == 0)
        path = packaged_config;
#endif
    RuntimeStatus status = config_load(path, config);
    if (status == RUNTIME_STATUS_OK)
        status = windowing_set_keyboard_mouse_mode(launch.runtime,
                                                    config->input.mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE);
    if (status == RUNTIME_STATUS_OK) {
        char *arguments[CARAFE_CONFIG_MAX_ARGUMENTS + 2];
        launch.config = config;
        if (config->executable_path[0] || config->argument_count) {
            arguments[0] = config->executable_path[0] ? config->executable_path :
                           launch.argc ? launch.argv[0] : NULL;
            if (!arguments[0]) {
                free(config);
                return RUNTIME_STATUS_INVALID_ARGUMENT;
            }
            for (size_t index = 0; index < config->argument_count; ++index)
                arguments[index + 1] = config->arguments[index];
            launch.argc = (int)config->argument_count + 1;
            arguments[launch.argc] = NULL;
            launch.argv = arguments;
        }
        status = invoke_frontend(operations, &launch);
    }
    free(config);
    return status;
}
#endif

RuntimeStatus wine_bridge_run_frontend(RuntimeContext *runtime, int argc, char **argv,
                                       const WineFrontendOps *operations)
{
    if (argc < 0 || (argc && !argv) || (operations && !operations->run))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    for (int index = 0; index < argc; ++index)
        if (!argv[index])
            return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = wine_bridge_wire_modules(runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WineFrontendLaunch launch = {.runtime = runtime, .argc = argc, .argv = argv};
#if CARAFE_ENABLE_CONFIG
    return launch_configured(operations, launch);
#else
    return invoke_frontend(operations, &launch);
#endif
}

RuntimeStatus wine_bridge_start(RuntimeContext *runtime, int argc, char **argv)
{
#if CARAFE_SWITCH_WINE_FRONTEND
    if (argc > 0 && !argv)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    bool mounted = R_SUCCEEDED(romfsMountFromCurrentProcess("romfs"));
    RuntimeStatus status = wine_bridge_run_frontend(runtime, argc > 0 ? argc - 1 : argc,
                                                   argc > 0 ? argv + 1 : argv,
                                                   wine_bridge_linked_frontend());
    if (mounted && romfsUnmount("romfs") != 0 && status == RUNTIME_STATUS_OK)
        return RUNTIME_STATUS_IO_ERROR;
    return status;
#else
    const WineFrontendOps *operations = NULL;
#if defined(__ELF__)
    if (wine_bridge_linked_frontend)
        operations = wine_bridge_linked_frontend();
#endif
    return wine_bridge_run_frontend(runtime, argc, argv, operations);
#endif
}
