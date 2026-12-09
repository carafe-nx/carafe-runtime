#ifndef CARAFE_ORCHESTRATOR_H
#define CARAFE_ORCHESTRATOR_H

#include <stdbool.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    ORCHESTRATOR_CORE_COUNT = 4,
    ORCHESTRATOR_APPLICATION_CORES = 0x7,
    ORCHESTRATOR_SYSTEM_CORE = 0x8,
    ORCHESTRATOR_ALL_CORES = ORCHESTRATOR_APPLICATION_CORES | ORCHESTRATOR_SYSTEM_CORE,
    ORCHESTRATOR_MAX_THREADS = 128,
    ORCHESTRATOR_FULL_CORE_PERMILLE = 1000
};

typedef struct Orchestrator Orchestrator;
typedef uint64_t OrchestratorThreadId;

typedef enum OrchestratorThreadRole {
    ORCHESTRATOR_GUEST_WORKER,
    ORCHESTRATOR_GAME_MAIN,
    ORCHESTRATOR_DXVK_COMPILER,
    ORCHESTRATOR_DXVK_QUEUE,
    ORCHESTRATOR_MESA_COMPILER,
    ORCHESTRATOR_MESA_QUEUE,
    ORCHESTRATOR_AUDIO,
    ORCHESTRATOR_IO,
    ORCHESTRATOR_FEX,
    ORCHESTRATOR_SERVER_CONNECTION
} OrchestratorThreadRole;

/* The process and native thread handle are borrowed until exit. IDs are nonzero and unique
 * among live threads. client_thread_id links a server connection to its client in the same process.
 * The current mask is nonempty and contained in allowed_core_mask. Fixed affinity is not changed.
 * Priorities use the Horizon scale (0 to 63). base_priority is the normal application priority
 * to restore after a boost or system-core placement. */
typedef struct OrchestratorThreadRegistration {
    GuestProcess *process;
    OrchestratorThreadId thread_id;
    uintptr_t native_thread;
    OrchestratorThreadRole role;
    OrchestratorThreadId client_thread_id;
    uint32_t allowed_core_mask;
    uint32_t current_core_mask;
    uint32_t base_priority;
    uint32_t current_priority;
    bool affinity_fixed;
} OrchestratorThreadRegistration;

/* Callbacks apply a change to a borrowed native handle, or return an error without changing it.
 * The affinity callback may also keep any guest-visible affinity representation in sync. */
typedef struct OrchestratorPlatformOps {
    RuntimeStatus (*set_affinity)(void *platform_data, uintptr_t native_thread,
                                  uint32_t preferred_core, uint32_t core_mask);
    RuntimeStatus (*set_priority)(void *platform_data, uintptr_t native_thread, uint32_t priority);
    RuntimeStatus (*get_affinity)(void *platform_data, uintptr_t native_thread,
                                  uint32_t *out_preferred_core, uint32_t *out_core_mask);
} OrchestratorPlatformOps;

#define ORCHESTRATOR_NO_PREFERRED_CORE UINT32_MAX

typedef enum OrchestratorMode {
    ORCHESTRATOR_WATCHING,
    ORCHESTRATOR_PLACING
} OrchestratorMode;

/* All available cores have a sample in [0, ORCHESTRATOR_FULL_CORE_PERMILLE]. */
typedef struct OrchestratorCoreSample {
    uint32_t busy_permille[ORCHESTRATOR_CORE_COUNT];
} OrchestratorCoreSample;

typedef struct OrchestratorRebalanceResult {
    OrchestratorMode mode;
    uint32_t busiest_core_permille;
    uint32_t planned_core_permille;
    uint32_t affinities_changed;
} OrchestratorRebalanceResult;

/* Creates an owned scheduler, copies ops, and borrows platform_data. Include at least one
 * application core. Platform callbacks are serialized and must not reenter the instance. */
RuntimeStatus orchestrator_create(const OrchestratorPlatformOps *ops, void *platform_data,
                                  uint32_t available_core_mask, Orchestrator **out_orchestrator);

/* Frees the instance after its threads have exited. Accepts NULL. */
void orchestrator_destroy(Orchestrator *orchestrator);

/* Records initial state without calling the platform. The scheduler owns affinity and priority
 * updates it applies while the registration is live. Returns ALREADY_EXISTS for a live ID or
 * native handle, LIMIT_REACHED when full, and NOT_FOUND for an unregistered server client. */
RuntimeStatus orchestrator_thread_created(Orchestrator *orchestrator,
                                          const OrchestratorThreadRegistration *registration);

/* Drops state for one thread or all threads of a process without using their native handles. */
RuntimeStatus orchestrator_thread_exited(Orchestrator *orchestrator, OrchestratorThreadId thread_id);
void orchestrator_process_exited(Orchestrator *orchestrator, GuestProcess *process);

/* Updates the thread's last interval load in [0, ORCHESTRATOR_FULL_CORE_PERMILLE]. */
RuntimeStatus orchestrator_thread_sample(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                         uint32_t load_permille);

/* A stalled thread contributes no demand until resumed. It remains registered. */
RuntimeStatus orchestrator_thread_stalled(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                          bool stalled);

/* Applies and preserves an explicit application affinity for a registered thread. */
RuntimeStatus orchestrator_set_thread_affinity(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                               uint32_t core_mask);

/* Reports a worker of a successfully registered Mesa queue. Only Mesa compiler and queue roles
 * are accepted. Placement is applied on the next rebalance. */
RuntimeStatus orchestrator_mesa_queue_registered(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                                 OrchestratorThreadRole role);

/* Maps a guest or runtime thread name to its orchestrator scheduling role. */
OrchestratorThreadRole orchestrator_role_for_thread_name(const char *name);

/* Updates a registered worker thread's role and applies its role-preferred placement. */
RuntimeStatus orchestrator_set_thread_role(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                           OrchestratorThreadRole role);

/* Notify before a contended wait and after it returns, including errors. Pair every successful
 * start with one end. Nested waits keep the boost until the last end. A failed end still consumes
 * the notification and a later rebalance can retry restoring priority. */
RuntimeStatus orchestrator_lock_wait_started(Orchestrator *orchestrator, OrchestratorThreadId thread_id);
RuntimeStatus orchestrator_lock_wait_ended(Orchestrator *orchestrator, OrchestratorThreadId thread_id);

/* Temporarily widen a registered application's affinity for pipeline compilation.
 * A zero token means affinity was not changed. End uses the same native thread;
 * successful tokens are one-shot. Runtime variants select the calling native thread. */
RuntimeStatus orchestrator_pipeline_begin(Orchestrator *, uintptr_t native_thread, uint32_t *out_token);
RuntimeStatus orchestrator_pipeline_end(Orchestrator *, uintptr_t native_thread, uint32_t token);
RuntimeStatus orchestrator_current_pipeline_begin(RuntimeContext *, uint32_t *out_token);
RuntimeStatus orchestrator_current_pipeline_end(RuntimeContext *, uint32_t token);

/* Plans and applies placement from the latest samples. Pass NULL for unmeasured core load or
 * to omit the result. Returns the first platform error and retries unapplied changes later. */
RuntimeStatus orchestrator_rebalance(Orchestrator *orchestrator, const OrchestratorCoreSample *sample,
                                      OrchestratorRebalanceResult *out_result);

/* Borrows the descriptor's scheduler for the active runtime, or returns NULL. The extension
 * serves one runtime at a time. Quiesce its users before runtime shutdown. */
Orchestrator *orchestrator_runtime_instance(const RuntimeContext *context);

/* Selects policy for the launch and starts native sampling if enabled. Call before guest threads start. */
RuntimeStatus orchestrator_start_launch(const RuntimeContext *context, bool enabled);

/* Returns the cores available to the policy, including core 3 when permitted. */
uint32_t orchestrator_available_cores(const Orchestrator *orchestrator);
extern const RuntimeModule carafe_extension_orchestrator_module;

#ifdef __cplusplus
}
#endif

#endif
