#include <stdlib.h>

#include "logging.h"
#include "protocol_codec_internal.h"

RuntimeStatus wire_registration(WireFrame *frame, WireAsyncData data, WireHandleKind kind, AsyncRegistration *out)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, data.handle, kind, &handle);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (handle.kind != WIRE_HANDLE_FILE && handle.kind != WIRE_HANDLE_PIPE &&
        handle.kind != WIRE_HANDLE_AFD && handle.kind != WIRE_HANDLE_NSI)
        return RUNTIME_STATUS_NOT_FOUND;
    WireHandle event = {0};
    if (data.event) {
        status = wire_lookup(frame, data.event, WIRE_HANDLE_WAITABLE, &event);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    *out = (AsyncRegistration){
        .handle = handle.native, .event = event.native, .iosb = data.iosb, .user = data.user,
        .apc = data.apc, .apc_context = data.apc_context, .thread_id = frame->connection->thread_id
    };
    return RUNTIME_STATUS_OK;
}

static void write_async_iosb(void *runtime, const AsyncOperation *operation, const AsyncResult *result)
{
    free(wire_take_process_pipe_write(runtime, operation->process_id, operation->id));
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.write_iosb)
        callbacks.write_iosb(context, operation, result);
}

static void reset_async_event(void *runtime, const AsyncOperation *operation)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.reset_event)
        callbacks.reset_event(context, operation);
}

static void signal_async_event(void *runtime, const AsyncOperation *operation)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.signal_event)
        callbacks.signal_event(context, operation);
}

static void queue_async_user_apc(void *runtime, const AsyncOperation *operation, const AsyncResult *result)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.queue_user_apc)
        callbacks.queue_user_apc(context, operation, result);
}

static void wake_async_select(void *runtime, const AsyncOperation *operation)
{
    RuntimeStatus status = wine_bridge_fd_wake_async(runtime, operation);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_PERMISSION_DENIED)
        (void)logging_write(runtime, "wine_bridge: failed to queue wire async APC");
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.wake_system_apc)
        callbacks.wake_system_apc(context, operation);
}

static bool supports_wire_async(WireFrame *frame, const AsyncRegistration *registration)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(frame->connection->runtime, wire_pid(frame), &context);
    return (!registration->iosb || callbacks.write_iosb) &&
        (!registration->event || (callbacks.reset_event && callbacks.signal_event)) &&
        (!registration->apc || callbacks.queue_user_apc) && registration->thread_id && registration->user;
}

RuntimeStatus wire_submit_async(WireFrame *frame, const AsyncRegistration *registration, AsyncSubmission *out)
{
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_async_iosb,
        .reset_event = reset_async_event,
        .signal_event = signal_async_event,
        .queue_user_apc = queue_async_user_apc,
        .wake_system_apc = wake_async_select
    };
    if (!supports_wire_async(frame, registration))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeContext *runtime = frame->connection->runtime;
    return async_queue_register(async_io_runtime_queue(runtime), wire_pid(frame), registration, &delivery, runtime, out);
}

struct WirePipeWait {
    RuntimeContext *runtime;
    ServerObject *object;
    atomic_bool completed;
    WineBridgeNtStatus status;
    uint32_t thread_id;
};

static bool pipe_wait_ready(void *context, const SynchronizationThread *thread)
{
    (void)thread;
    const WirePipeWait *wait = context;
    return atomic_load_explicit(&wait->completed, memory_order_acquire);
}

static bool consume_pipe_wait(void *context, SynchronizationThread *thread)
{
    (void)context;
    (void)thread;
    return false;
}

static void publish_pipe_result(void *context, void *argument)
{
    WirePipeWait *wait = context;
    const AsyncResult *result = argument;
    wait->status = result->status;
    atomic_store_explicit(&wait->completed, true, memory_order_release);
}

static void write_pipe_wait_iosb(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    WirePipeWait *wait = context;
    write_async_iosb(wait->runtime, operation, result);
}

static void reset_pipe_wait_event(void *context, const AsyncOperation *operation)
{
    WirePipeWait *wait = context;
    reset_async_event(wait->runtime, operation);
}

static void signal_pipe_wait_event(void *context, const AsyncOperation *operation)
{
    WirePipeWait *wait = context;
    signal_async_event(wait->runtime, operation);
}

static void queue_pipe_wait_apc(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    WirePipeWait *wait = context;
    queue_async_user_apc(wait->runtime, operation, result);
}

static void wake_pipe_wait_apc(void *context, const AsyncOperation *operation)
{
    WirePipeWait *wait = context;
    wake_async_select(wait->runtime, operation);
}

static void complete_pipe_wait(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    (void)operation;
    WirePipeWait *wait = context;
    AsyncResult delivered = *result;
    RuntimeStatus status = synchronization_wait_queue_update(synchronization_wait_queue(wait->object),
                                                              publish_pipe_result, &delivered);
    if (status != RUNTIME_STATUS_OK) {
        publish_pipe_result(wait, &delivered);
        (void)logging_write(wait->runtime, "wine_bridge: failed to signal synchronous pipe completion");
    }
    server_object_release(wait->object);
}

static RuntimeStatus create_pipe_wait(WireFrame *frame, WirePipeWait **out_wait, uint32_t *out_cookie)
{
    static const WaitableOps operations = {pipe_wait_ready, consume_pipe_wait, free};
    WirePipeWait *wait = calloc(1, sizeof(*wait));
    if (!wait)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeContext *runtime = frame->connection->runtime;
    wait->runtime = runtime;
    wait->thread_id = frame->connection->thread_id;
    atomic_init(&wait->completed, false);
    RuntimeStatus status = synchronization_waitable_create(synchronization_get_domain(runtime), &operations,
                                                            wait, &wait->object);
    if (status != RUNTIME_STATUS_OK) {
        free(wait);
        return status;
    }
    ServerHandle native;
    status = processes_handle_allocate(runtime, wire_pid(frame), wait->object, WIRE_SYNCHRONIZE, false, &native);
    if (status == RUNTIME_STATUS_OK) {
        WireHandle handle = {.native = native, .kind = WIRE_HANDLE_WAITABLE, .access = WIRE_SYNCHRONIZE,
                             .pipe_wait = wait};
        status = wire_publish(frame, handle, false, out_cookie);
        if (status != RUNTIME_STATUS_OK) {
            RuntimeStatus cleanup = processes_handle_close(runtime, wire_pid(frame), native);
            if (cleanup != RUNTIME_STATUS_OK)
                status = cleanup;
        }
    }
    if (status == RUNTIME_STATUS_OK)
        *out_wait = wait;
    else
        server_object_release(wait->object);
    return status;
}

static RuntimeStatus close_pipe_wait(WireFrame *frame, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus status = wire_remove(frame, cookie, WIRE_HANDLE_WAITABLE, &handle);
    return status == RUNTIME_STATUS_OK ?
        processes_handle_close(frame->connection->runtime, wire_pid(frame), handle.native) : status;
}

RuntimeStatus wire_submit_pipe_io(WireFrame *frame, const AsyncRegistration *registration, bool synchronous,
                                   uint32_t *out_cookie, AsyncSubmission *out)
{
    if (!synchronous)
        return wire_submit_async(frame, registration, out);
    if (!supports_wire_async(frame, registration))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_pipe_wait_iosb, .reset_event = reset_pipe_wait_event, .signal_event = signal_pipe_wait_event,
        .queue_user_apc = queue_pipe_wait_apc, .wake_system_apc = wake_pipe_wait_apc, .completed = complete_pipe_wait
    };
    WirePipeWait *wait;
    uint32_t cookie;
    RuntimeStatus status = create_pipe_wait(frame, &wait, &cookie);
    if (status != RUNTIME_STATUS_OK)
        return status;
    ServerObject *object = wait->object;
    status = server_object_retain(object);
    if (status == RUNTIME_STATUS_OK) {
        status = async_queue_register(async_io_runtime_queue(wait->runtime), wire_pid(frame), registration,
                                       &delivery, wait, out);
        if (status != RUNTIME_STATUS_OK && !atomic_load_explicit(&wait->completed, memory_order_acquire))
            server_object_release(object);
    }
    if (status == RUNTIME_STATUS_OK && out->result.status == WIRE_STATUS_PENDING) {
        *out_cookie = cookie;
    } else {
        RuntimeStatus cleanup = close_pipe_wait(frame, cookie);
        if (cleanup != RUNTIME_STATUS_OK)
            status = cleanup;
    }
    server_object_release(object);
    return status;
}

WineBridgeNtStatus wire_finish_pipe_wait(WireFrame *frame, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus found = wire_lookup(frame, cookie, WIRE_HANDLE_WAITABLE, &handle);
    if (found != RUNTIME_STATUS_OK || !handle.pipe_wait || handle.pipe_wait->thread_id != frame->connection->thread_id)
        return WINE_BRIDGE_STATUS_SUCCESS;
    if (!atomic_load_explicit(&handle.pipe_wait->completed, memory_order_acquire))
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    WineBridgeNtStatus result = handle.pipe_wait->status;
    RuntimeStatus status = close_pipe_wait(frame, cookie);
    return status == RUNTIME_STATUS_OK ? result : wire_status(status);
}
