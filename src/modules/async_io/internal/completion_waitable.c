#include "async_internal.h"
#include "synchronization.h"

static RuntimeStatus create_readiness_event(SynchronizationDomain *domain, bool ready, ServerObject **out_event)
{
    const SynchronizationCreateRequest request = {.initial.event = {.manual_reset = true, .signaled = ready}};
    SynchronizationCreateReply reply;
    RuntimeStatus status = synchronization_create(domain, SYNCHRONIZATION_EVENT, &request, &reply);
    if (status == RUNTIME_STATUS_OK)
        *out_event = reply.object;
    return status;
}

static RuntimeStatus set_readiness_event(ServerObject *event, bool ready)
{
    const SynchronizationEventRequest request = {.object = event,
        .operation = ready ? SYNCHRONIZATION_SET_EVENT : SYNCHRONIZATION_RESET_EVENT};
    bool previous;
    return synchronization_operate_event(&request, &previous);
}

RuntimeStatus async_io_completion_waitable(RuntimeContext *runtime, GuestProcess *process, ServerHandle handle,
                                           ServerObject **out_object)
{
    if (!out_object)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    IoCompletionPort *port;
    RuntimeStatus status = async_lookup_completion_port(runtime, process, handle, &port);
    if (status == RUNTIME_STATUS_OK) {
        status = async_port_waitable(port, synchronization_get_domain(runtime), create_readiness_event,
                                     set_readiness_event, out_object);
        io_completion_port_release(port);
    }
    return status;
}

static bool reservation_ready(void *context, const SynchronizationThread *thread)
{
    (void)thread;
    return async_completion_reservation_ready(context);
}

static bool consume_reservation(void *context, SynchronizationThread *thread)
{
    (void)context;
    (void)thread;
    return false;
}

static void destroy_reservation(void *context)
{
    async_destroy_completion_reservation(context);
}

static void publish_reservation(void *context, void *argument)
{
    (void)argument;
    async_publish_completion_reservation(context);
}

static RuntimeStatus notify_waitable(ServerObject *object)
{
    return synchronization_wait_queue_update(synchronization_wait_queue(object), publish_reservation, NULL);
}

static RuntimeStatus create_waitable(void *domain, IoCompletionReservation *reservation, ServerObject **out_object)
{
    static const WaitableOps operations = {reservation_ready, consume_reservation, destroy_reservation};
    return synchronization_waitable_create(domain, &operations, reservation, out_object);
}

RuntimeStatus io_completion_port_reserve(IoCompletionPort *port, SynchronizationDomain *domain,
                                         IoCompletionReservation **out_reservation)
{
    return async_create_completion_reservation(port, domain, create_waitable, notify_waitable, out_reservation);
}

RuntimeStatus async_io_reserve_completion(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                                           IoCompletionReservation **out_reservation)
{
    IoCompletionPort *port;
    RuntimeStatus status = async_lookup_completion_port(context, process, handle, &port);
    if (status == RUNTIME_STATUS_OK) {
        status = io_completion_port_reserve(port, synchronization_get_domain(context), out_reservation);
        io_completion_port_release(port);
    }
    return status;
}
