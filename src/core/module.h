#ifndef CARAFE_CORE_MODULE_H
#define CARAFE_CORE_MODULE_H

#include "status.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RuntimeContext RuntimeContext;
typedef struct ServerBus ServerBus;
typedef struct HotPath HotPath;
typedef struct GuestProcess GuestProcess;

/* Names and the optional NULL-terminated dependency list are borrowed.
 * Hooks are optional. Startup hooks return a RuntimeStatus as int.
 * A failing initialize hook must release its own partially initialized state.
 */
typedef struct RuntimeModule {
    const char *name;
    const char *const *dependencies;
    int (*initialize)(RuntimeContext *context);
    int (*register_handlers)(ServerBus *bus, HotPath *hot_path);
    void (*on_process_created)(RuntimeContext *context, GuestProcess *process);
    void (*on_process_exited)(RuntimeContext *context, GuestProcess *process);
    void (*shutdown)(RuntimeContext *context);
} RuntimeModule;

/* Registers a static-lifetime descriptor on ELF. Other hosts register it explicitly. */
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
#if defined(__clang__)
#define CARAFE_MODULE_SECTION_ENTRY __attribute__((used, section(".carafe_modules"), no_sanitize("address")))
#else
#define CARAFE_MODULE_SECTION_ENTRY __attribute__((used, section(".carafe_modules")))
#endif
#define CARAFE_REGISTER_MODULE(symbol) \
    static const RuntimeModule *const carafe_module_pointer_##symbol \
        CARAFE_MODULE_SECTION_ENTRY = &(symbol)
#elif defined(__GNUC__) || defined(__clang__)
#define CARAFE_REGISTER_MODULE(symbol) \
    static const RuntimeModule *const carafe_module_pointer_##symbol \
        __attribute__((unused)) = &(symbol)
#else
#define CARAFE_REGISTER_MODULE(symbol) \
    typedef char carafe_explicit_module_##symbol[sizeof(&(symbol)) > 0 ? 1 : -1]
#endif

#ifdef __cplusplus
}
#endif

#endif
