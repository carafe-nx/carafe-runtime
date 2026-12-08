#ifndef CARAFE_PROCESSES_INTERNAL_H
#define CARAFE_PROCESSES_INTERNAL_H

#include <pthread.h>

#include "processes.h"
#include "runtime.h"
#include "synchronization.h"

typedef struct ProcessesDomain ProcessesDomain;
typedef struct GuestThread GuestThread;
typedef struct GuestUserApc GuestUserApc;

typedef struct GuestExitState {
    bool signaled;
} GuestExitState;

typedef struct GuestExitCleanup {
    struct GuestExitCleanup *next;
    void (*run)(void *);
    void *data;
} GuestExitCleanup;

typedef enum GuestHandleKind {
    GUEST_HANDLE_OBJECT,
    GUEST_HANDLE_PROCESS,
    GUEST_HANDLE_THREAD
} GuestHandleKind;

typedef struct GuestHandleEntry {
    struct GuestHandleEntry *next;
    ServerHandle guest_handle;
    ServerHandle core_handle;
    uint32_t access;
    bool inheritable;
    GuestHandleKind kind;
    void *record;
} GuestHandleEntry;

typedef struct GuestHandleTable {
    HandleTable *objects;
    GuestHandleEntry *entries;
} GuestHandleTable;

struct GuestProcess {
    GuestExitState wait_state;
    GuestProcessRecord record;
    RuntimeContext *runtime;
    GuestProcess *next;
    ServerObject *waitable;
    GuestHandleTable handles;
    GuestExitCleanup *exit_cleanup;
    GuestThread *threads;
    uint32_t last_thread_exit_code;
    int64_t start_time;
    uint16_t image_name_bytes;
    bool armed;
    bool publishing;
    bool finalizing;
    uint16_t image_name[];
};

struct GuestThread {
    GuestExitState wait_state;
    GuestThreadRecord record;
    GuestThread *next;
    GuestProcess *process;
    ServerObject *waitable;
    SynchronizationThread *synchronization;
    GuestUserApc *first_apc;
    GuestUserApc *last_apc;
    void (*request_checkpoint)(void *);
    void (*wake_on_termination)(void *);
    void *termination_wait;
    void *checkpoint_context;
    void *stopped_context;
    uint32_t requested_exit_code;
    bool is_system;
    bool initialized;
    bool self_exit_requested;
    bool stopped;
};

struct ProcessesDomain {
    ProcessesDomain *next;
    RuntimeContext *runtime;
    SynchronizationDomain *synchronization;
    pthread_mutex_t lock;
    pthread_mutex_t notifications;
    pthread_cond_t runnable;
    GuestProcess *processes;
    uint32_t next_client_id;
    uint32_t root_process_id;
    ServerHandle next_handle;
};

RuntimeStatus processes_domain_start(RuntimeContext *runtime);
void processes_domain_stop(RuntimeContext *runtime);
RuntimeStatus processes_domain_acquire(RuntimeContext *runtime, ProcessesDomain **out_domain);
void processes_domain_lock(ProcessesDomain *domain);
void processes_domain_unlock(ProcessesDomain *domain);
void processes_wake_gate_locked(ProcessesDomain *domain);
RuntimeStatus processes_allocate_client_id_locked(ProcessesDomain *domain, uint32_t *out_id);
RuntimeStatus processes_get_start_time(int64_t *out_time);
GuestProcess *processes_find_process_locked(const ProcessesDomain *domain, uint32_t process_id);
GuestProcess *processes_find_process_record_locked(const ProcessesDomain *domain, uint32_t process_id);
GuestProcess *processes_find_caller_locked(const ProcessesDomain *domain, uint32_t caller_id);
GuestThread *processes_find_thread_locked(const ProcessesDomain *domain, uint32_t thread_id);
bool processes_process_accepts_handles(const GuestProcess *process);
bool processes_exit_ready(void *state, const SynchronizationThread *thread);
bool processes_exit_consume(void *state, SynchronizationThread *thread);
void processes_signal_exit(ServerObject *object);
void processes_finalize_locked(ProcessesDomain *domain, GuestProcess *process);
void processes_thread_request_exit_locked(GuestThread *thread, uint32_t exit_code);

GuestHandleEntry *processes_find_handle_locked(const GuestHandleTable *table, ServerHandle handle);
RuntimeStatus processes_allocate_handle_locked(ProcessesDomain *domain, GuestProcess *owner,
                                               ServerObject *object, GuestHandleKind kind, void *record,
                                               uint32_t access, bool inheritable, ServerHandle *out_handle);
RuntimeStatus processes_close_handle_locked(GuestHandleTable *table, ServerHandle handle);
void processes_destroy_handles(GuestHandleTable table);
RuntimeStatus processes_resolve_process_locked(GuestProcess *caller, ServerHandle handle, uint32_t access,
                                               GuestProcess **out_process);
RuntimeStatus processes_resolve_thread_locked(ProcessesDomain *domain, GuestProcess *caller, ServerHandle handle,
                                              uint32_t calling_thread_id, uint32_t access, GuestThread **out_thread);
RuntimeStatus processes_thread_query_for_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                const GuestThreadHandleRequest *request, GuestThreadRecord *out_thread);
RuntimeStatus processes_thread_create_for_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                 const GuestThreadCreateRequest *request,
                                                 GuestObjectHandle *out_thread);
RuntimeStatus processes_thread_operation_for_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                    uint32_t opcode, const GuestThreadHandleRequest *request,
                                                    uint32_t exit_code, uint32_t *out_previous);
RuntimeStatus processes_register_server(ServerBus *bus);

#endif
