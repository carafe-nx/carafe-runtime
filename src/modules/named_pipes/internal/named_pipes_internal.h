#ifndef CARAFE_NAMED_PIPES_INTERNAL_H
#define CARAFE_NAMED_PIPES_INTERNAL_H

#include "named_pipes.h"

#include <pthread.h>
#include <stdatomic.h>

typedef struct PipeRing {
    unsigned char *storage;
    unsigned char *message_ends;
    uint32_t capacity;
    uint32_t head;
    uint32_t used;
    uint32_t messages;
} PipeRing;

typedef struct PipeDirectory PipeDirectory;
typedef struct PipeEndpoint PipeEndpoint;
typedef struct PipeRuntime PipeRuntime;

typedef struct PipeInstance {
    struct PipeInstance *next;
    PipeDirectory *directory;
    PipeEndpoint *server;
    PipeEndpoint *client;
    NamedPipeState state;
    bool message_type;
    PipeRing inbound;
    PipeRing outbound;
    atomic_uint references;
} PipeInstance;

struct PipeDirectory {
    PipeDirectory *next;
    PipeInstance *instances;
    uint32_t maximum_instances;
    uint32_t instance_count;
    uint32_t server_access;
    bool message_type;
    size_t name_length;
    uint16_t name[];
};

typedef struct PipeProcess {
    struct PipeProcess *next;
    GuestProcess *guest;
    uint32_t id;
    PipeEndpoint *endpoints;
} PipeProcess;

struct PipeEndpoint {
    PipeEndpoint *next;
    PipeEndpoint *side_next;
    PipeEndpoint *notification_next;
    PipeRuntime *runtime;
    PipeInstance *instance;
    ServerHandle handle;
    AsyncEndpointId readiness_id;
    uint32_t process_id;
    uint32_t access;
    uint32_t notification;
    bool server;
    bool overlapped;
    bool message_read;
    bool detached;
    bool closed;
    atomic_uint references;
};

struct PipeRuntime {
    PipeRuntime *next;
    RuntimeContext *context;
    AsyncQueue *queue;
    AsyncPoller *poller;
    pthread_mutex_t control_lock;
    pthread_mutex_t state_lock;
    pthread_cond_t available;
    pthread_cond_t changed;
    pthread_t dispatcher;
    PipeDirectory *directories;
    PipeProcess *processes;
    PipeEndpoint *notifications;
    PipeEndpoint **notification_tail;
    ServerHandle last_handle;
    bool stopping;
    atomic_uint references;
};

PipeRuntime *pipe_runtime_find(RuntimeContext *context);
void pipe_runtime_retain(PipeRuntime *runtime);
void pipe_runtime_release(PipeRuntime *runtime);
PipeProcess *pipe_find_process(PipeRuntime *runtime, GuestProcess *process);
PipeEndpoint *pipe_find_endpoint(PipeRuntime *runtime, GuestProcess *process, ServerHandle handle);
void pipe_close_process(PipeRuntime *runtime, PipeProcess *process);
void pipe_instance_release(PipeInstance *instance);

bool pipe_ring_initialize(PipeRing *ring, uint32_t capacity, bool message_type);
void pipe_ring_destroy(PipeRing *ring);
void pipe_ring_reset(PipeRing *ring);
uint32_t pipe_ring_space(const PipeRing *ring);
uint32_t pipe_ring_message_length(const PipeRing *ring, uint32_t limit);
uint32_t pipe_ring_peek(const PipeRing *ring, void *buffer, size_t size);
uint32_t pipe_ring_read(PipeRing *ring, void *buffer, size_t size);
uint32_t pipe_ring_write(PipeRing *ring, const void *buffer, size_t size);

PipeRing *pipe_input(const PipeEndpoint *endpoint);
PipeRing *pipe_output(const PipeEndpoint *endpoint);
PipeEndpoint *pipe_peer(const PipeEndpoint *endpoint);
AsyncNtStatus pipe_connection_status(const PipeEndpoint *endpoint);
AsyncNtStatus pipe_disconnect(PipeRuntime *runtime, GuestProcess *process, ServerHandle handle);
AsyncResult pipe_peek(PipeRuntime *runtime, GuestProcess *process, const NamedPipeIoctlRequest *request,
                     NamedPipePeek *out_peek);
AsyncNtStatus pipe_wait_available(PipeRuntime *runtime, NamedPipeName name, uint64_t timeout_nanoseconds);

RuntimeStatus pipe_register_async_endpoint(PipeEndpoint *endpoint);
void pipe_endpoint_retain(PipeEndpoint *endpoint);
void pipe_endpoint_release(void *context);
void pipe_schedule_ready(PipeEndpoint *endpoint, uint32_t directions);
void *pipe_dispatch_readiness(void *context);
int pipe_register_handlers(ServerBus *bus, HotPath *hot_path);

#endif
