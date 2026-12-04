#include "core/runtime.h"

#include <stdio.h>
#include <stdlib.h>

#if defined(CARAFE_WINE_BRIDGE_STARTUP)
extern RuntimeStatus CARAFE_WINE_BRIDGE_STARTUP(RuntimeContext *context, int argument_count, char **arguments);
#elif defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
extern RuntimeStatus wine_bridge_start(RuntimeContext *context, int argument_count, char **arguments)
    __attribute__((weak));
#endif

static RuntimeStatus run_wine_bridge(RuntimeContext *context, int argument_count, char **arguments)
{
#if defined(CARAFE_WINE_BRIDGE_STARTUP)
    return CARAFE_WINE_BRIDGE_STARTUP(context, argument_count, arguments);
#else
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
    if (wine_bridge_start) {
        return wine_bridge_start(context, argument_count, arguments);
    }
#else
    (void)context;
    (void)argument_count;
    (void)arguments;
#endif
    return RUNTIME_STATUS_OK;
#endif
}

static RuntimeStatus run_runtime(RuntimeContext *context, int argument_count, char **arguments)
{
    RuntimeStatus status = runtime_discover_modules(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    status = runtime_initialize(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    return run_wine_bridge(context, argument_count, arguments);
}

int main(int argument_count, char **arguments)
{
    RuntimeContext *context;
    RuntimeStatus status = runtime_create(&context);
    if (status == RUNTIME_STATUS_OK) {
        status = run_runtime(context, argument_count, arguments);
        RuntimeStatus cleanup_status = runtime_destroy(context);
        if (status == RUNTIME_STATUS_OK) {
            status = cleanup_status;
        }
    }

    if (status != RUNTIME_STATUS_OK) {
        fprintf(stderr, "carafe-runtime: %s\n", runtime_status_to_string(status));
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
