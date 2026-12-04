#include "async_internal.h"
#include "synchronization.h"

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
