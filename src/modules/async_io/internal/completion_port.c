#define _POSIX_C_SOURCE 200809L

#include "async_internal.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

enum { NANOSECONDS_PER_SECOND = 1000000000 };

typedef struct IoCompletionEntry {
    struct IoCompletionEntry *next;
    IoCompletionPacket packet;
} IoCompletionEntry;

struct IoCompletionReservation {
    IoCompletionReservation *next;
    IoCompletionPort *port;
    ServerObject *waitable;
    RuntimeStatus (*notify_waitable)(ServerObject *);
    IoCompletionEntry *entry;
    atomic_bool ready;
    bool closed;
    bool taken;
};

struct IoCompletionPort {
    atomic_size_t references;
    pthread_mutex_t lock;
    pthread_cond_t available;
    IoCompletionEntry *head;
    IoCompletionEntry **tail;
    IoCompletionReservation *reservations;
    IoCompletionReservation **reservation_tail;
    size_t depth;
    ServerObject *waitable;
    RuntimeStatus (*set_ready)(ServerObject *, bool);
    bool closed;
};

RuntimeStatus async_port_waitable(IoCompletionPort *port, SynchronizationDomain *domain,
    RuntimeStatus (*create)(SynchronizationDomain *, bool, ServerObject **),
    RuntimeStatus (*update)(ServerObject *, bool), ServerObject **out_object)
{
    if (pthread_mutex_lock(&port->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!port->waitable) {
        status = create(domain, port->depth != 0, &port->waitable);
        port->set_ready = update;
    }
    if (status == RUNTIME_STATUS_OK)
        status = server_object_retain(port->waitable);
    if (status == RUNTIME_STATUS_OK)
        *out_object = port->waitable;
    pthread_mutex_unlock(&port->lock);
    return status;
}

static void publish_readiness(IoCompletionPort *port, bool ready)
{
    if (port->waitable && port->set_ready(port->waitable, ready) != RUNTIME_STATUS_OK)
        abort();
}

static int initialize_completion_condition(pthread_cond_t *condition)
{
    pthread_condattr_t attributes;
    int error = pthread_condattr_init(&attributes);
    if (error) {
        return error;
    }

    error = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (!error) {
        error = pthread_cond_init(condition, &attributes);
    }
    pthread_condattr_destroy(&attributes);
    return error;
}

RuntimeStatus io_completion_port_create(IoCompletionPort **out_port)
{
    if (!out_port) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    IoCompletionPort *port = calloc(1, sizeof(*port));
    if (!port) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (pthread_mutex_init(&port->lock, NULL)) {
        free(port);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (initialize_completion_condition(&port->available)) {
        pthread_mutex_destroy(&port->lock);
        free(port);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    atomic_init(&port->references, 1);
    port->tail = &port->head;
    port->reservation_tail = &port->reservations;
    *out_port = port;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus io_completion_port_retain(IoCompletionPort *port)
{
    if (!port) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    size_t references = atomic_load_explicit(&port->references, memory_order_relaxed);
    do {
        if (references == SIZE_MAX) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
    } while (!atomic_compare_exchange_weak_explicit(&port->references, &references, references + 1,
                                                     memory_order_relaxed, memory_order_relaxed));
    return RUNTIME_STATUS_OK;
}

RuntimeStatus io_completion_port_retain_open(IoCompletionPort *port)
{
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = port->closed ? RUNTIME_STATUS_NOT_FOUND : io_completion_port_retain(port);
    pthread_mutex_unlock(&port->lock);
    return status;
}

static void discard_packets(IoCompletionPort *port)
{
    while (port->head) {
        IoCompletionEntry *entry = port->head;
        port->head = entry->next;
        free(entry);
    }
    port->tail = &port->head;
    port->depth = 0;
}

void io_completion_port_release(IoCompletionPort *port)
{
    if (!port || atomic_fetch_sub_explicit(&port->references, 1, memory_order_acq_rel) != 1) {
        return;
    }
    discard_packets(port);
    server_object_release(port->waitable);
    pthread_cond_destroy(&port->available);
    pthread_mutex_destroy(&port->lock);
    free(port);
}

static IoCompletionReservation *remove_reservation(IoCompletionPort *port, IoCompletionReservation **link)
{
    IoCompletionReservation *reservation = *link;
    *link = reservation->next;
    if (!*link) {
        port->reservation_tail = link;
    }
    return reservation;
}

void async_publish_completion_reservation(IoCompletionReservation *reservation)
{
    atomic_store_explicit(&reservation->ready, true, memory_order_release);
}

static RuntimeStatus wake_reservation(IoCompletionReservation *reservation)
{
    RuntimeStatus status = reservation->notify_waitable(reservation->waitable);
    server_object_release(reservation->waitable);
    return status;
}

RuntimeStatus io_completion_port_close(IoCompletionPort *port)
{
    if (!port) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    port->closed = true;
    discard_packets(port);
    publish_readiness(port, false);
    IoCompletionReservation *closed = port->reservations;
    port->reservations = NULL;
    port->reservation_tail = &port->reservations;
    for (IoCompletionReservation *reservation = closed; reservation; reservation = reservation->next) {
        reservation->closed = true;
    }
    int error = pthread_cond_broadcast(&port->available);
    pthread_mutex_unlock(&port->lock);
    RuntimeStatus status = error ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OK;
    while (closed) {
        IoCompletionReservation *reservation = closed;
        closed = reservation->next;
        RuntimeStatus wake = wake_reservation(reservation);
        if (status == RUNTIME_STATUS_OK) {
            status = wake;
        }
    }
    return status;
}

static RuntimeStatus enqueue_packet(IoCompletionPort *port, IoCompletionEntry *entry, bool at_head,
                                    IoCompletionReservation **out_reservation)
{
    if (port->reservations) {
        IoCompletionReservation *reservation = remove_reservation(port, &port->reservations);
        reservation->entry = entry;
        *out_reservation = reservation;
        return RUNTIME_STATUS_OK;
    }

    if (at_head && port->head) {
        entry->next = port->head;
        port->head = entry;
    } else {
        entry->next = NULL;
        *port->tail = entry;
        port->tail = &entry->next;
    }
    ++port->depth;
    if (port->depth == 1)
        publish_readiness(port, true);
    return pthread_cond_signal(&port->available) ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OK;
}

static RuntimeStatus post_packet(IoCompletionPort *port, const IoCompletionPacket *packet,
                                 IoCompletionReservation **out_reservation)
{
    if (port->closed) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    IoCompletionEntry *entry = malloc(sizeof(*entry));
    if (!entry) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *entry = (IoCompletionEntry){.packet = *packet};
    return enqueue_packet(port, entry, false, out_reservation);
}

RuntimeStatus io_completion_port_post(IoCompletionPort *port, const IoCompletionPacket *packet)
{
    if (!port || !packet) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    IoCompletionReservation *reservation = NULL;
    RuntimeStatus status = post_packet(port, packet, &reservation);
    pthread_mutex_unlock(&port->lock);
    return reservation ? wake_reservation(reservation) : status;
}

static int completion_deadline(uint64_t timeout, struct timespec *deadline)
{
    if (clock_gettime(CLOCK_MONOTONIC, deadline)) {
        return errno;
    }

    uint64_t nanoseconds = (uint64_t)deadline->tv_nsec + timeout % NANOSECONDS_PER_SECOND;
    uint64_t seconds = (uint64_t)deadline->tv_sec + timeout / NANOSECONDS_PER_SECOND +
                       nanoseconds / NANOSECONDS_PER_SECOND;
    uint64_t maximum_seconds = sizeof(time_t) == sizeof(int64_t) ? INT64_MAX : INT32_MAX;
    if (seconds > maximum_seconds) {
        deadline->tv_sec = (time_t)maximum_seconds;
        deadline->tv_nsec = NANOSECONDS_PER_SECOND - 1;
    } else {
        deadline->tv_sec = (time_t)seconds;
        deadline->tv_nsec = (long)(nanoseconds % NANOSECONDS_PER_SECOND);
    }
    return 0;
}

static int wait_for_packet(IoCompletionPort *port, uint64_t timeout)
{
    if (!timeout || port->head || port->closed) {
        return 0;
    }

    struct timespec deadline;
    int error = timeout == ASYNC_TIMEOUT_INFINITE ? 0 : completion_deadline(timeout, &deadline);
    while (!error && !port->head && !port->closed) {
        error = timeout == ASYNC_TIMEOUT_INFINITE
                    ? pthread_cond_wait(&port->available, &port->lock)
                    : pthread_cond_timedwait(&port->available, &port->lock, &deadline);
    }
    return error == ETIMEDOUT ? 0 : error;
}

static IoCompletionEntry *pop_packet(IoCompletionPort *port)
{
    if (!port->head) {
        return NULL;
    }

    IoCompletionEntry *entry = port->head;
    port->head = entry->next;
    if (!port->head) {
        port->tail = &port->head;
    }
    --port->depth;
    if (!port->depth)
        publish_readiness(port, false);
    return entry;
}

static IoCompletionWait take_packet(IoCompletionPort *port, IoCompletionPacket *out_packet)
{
    if (port->closed) {
        return IO_COMPLETION_CLOSED;
    }
    IoCompletionEntry *entry = pop_packet(port);
    if (!entry) {
        return IO_COMPLETION_TIMED_OUT;
    }
    *out_packet = entry->packet;
    free(entry);
    return IO_COMPLETION_PACKET;
}

RuntimeStatus io_completion_port_dequeue(IoCompletionPort *port, uint64_t timeout_nanoseconds,
                                          IoCompletionPacket *out_packet, IoCompletionWait *out_wait)
{
    if (!port || !out_packet || !out_wait) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    int error = wait_for_packet(port, timeout_nanoseconds);
    if (!error) {
        *out_wait = take_packet(port, out_packet);
    }
    pthread_mutex_unlock(&port->lock);
    return error ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OK;
}

RuntimeStatus io_completion_port_depth(IoCompletionPort *port, size_t *out_depth)
{
    if (!port || !out_depth) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    *out_depth = port->depth;
    pthread_mutex_unlock(&port->lock);
    return RUNTIME_STATUS_OK;
}

bool async_completion_reservation_ready(const IoCompletionReservation *reservation)
{
    return atomic_load_explicit(&reservation->ready, memory_order_acquire);
}

void async_destroy_completion_reservation(IoCompletionReservation *reservation)
{
    io_completion_port_release(reservation->port);
    free(reservation);
}

static RuntimeStatus arm_reservation(IoCompletionReservation *reservation)
{
    IoCompletionPort *port = reservation->port;
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    reservation->closed = port->closed;
    reservation->entry = pop_packet(port);
    if (reservation->closed || reservation->entry) {
        async_publish_completion_reservation(reservation);
    } else if ((status = server_object_retain(reservation->waitable)) == RUNTIME_STATUS_OK) {
        *port->reservation_tail = reservation;
        port->reservation_tail = &reservation->next;
    }
    pthread_mutex_unlock(&port->lock);
    return status;
}

RuntimeStatus async_create_completion_reservation(IoCompletionPort *port, void *domain,
    RuntimeStatus (*create_waitable)(void *, IoCompletionReservation *, ServerObject **),
    RuntimeStatus (*notify_waitable)(ServerObject *), IoCompletionReservation **out_reservation)
{
    if (!port || !domain || !out_reservation) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    IoCompletionReservation *reservation = calloc(1, sizeof(*reservation));
    if (!reservation) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = io_completion_port_retain(port);
    if (status != RUNTIME_STATUS_OK) {
        free(reservation);
        return status;
    }
    reservation->port = port;
    reservation->notify_waitable = notify_waitable;
    atomic_init(&reservation->ready, false);
    status = create_waitable(domain, reservation, &reservation->waitable);
    if (status != RUNTIME_STATUS_OK) {
        async_destroy_completion_reservation(reservation);
        return status;
    }
    status = arm_reservation(reservation);
    if (status == RUNTIME_STATUS_OK) {
        *out_reservation = reservation;
    } else {
        server_object_release(reservation->waitable);
    }
    return status;
}

ServerObject *io_completion_reservation_waitable(IoCompletionReservation *reservation)
{
    return reservation ? reservation->waitable : NULL;
}

RuntimeStatus io_completion_reservation_take(IoCompletionReservation *reservation,
                                             IoCompletionPacket *out_packet, IoCompletionWait *out_wait)
{
    if (!reservation || !out_packet || !out_wait) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    IoCompletionPort *port = reservation->port;
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (reservation->taken) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (reservation->entry) {
        *out_packet = reservation->entry->packet;
        free(reservation->entry);
        reservation->entry = NULL;
        reservation->taken = true;
        *out_wait = IO_COMPLETION_PACKET;
    } else {
        *out_wait = reservation->closed ? IO_COMPLETION_CLOSED : IO_COMPLETION_TIMED_OUT;
    }
    pthread_mutex_unlock(&port->lock);
    return status;
}

void io_completion_reservation_release(IoCompletionReservation *reservation)
{
    if (!reservation) {
        return;
    }
    IoCompletionPort *port = reservation->port;
    if (pthread_mutex_lock(&port->lock)) {
        abort();
    }
    IoCompletionReservation **link = &port->reservations;
    while (*link && *link != reservation) {
        link = &(*link)->next;
    }
    bool linked = *link != NULL;
    if (linked) {
        remove_reservation(port, link);
    }
    IoCompletionReservation *next_reservation = NULL;
    if (reservation->entry) {
        if (port->closed) {
            free(reservation->entry);
        } else {
            enqueue_packet(port, reservation->entry, true, &next_reservation);
        }
        reservation->entry = NULL;
    }
    pthread_mutex_unlock(&port->lock);
    if (linked) {
        server_object_release(reservation->waitable);
    }
    if (next_reservation) {
        wake_reservation(next_reservation);
    }
    server_object_release(reservation->waitable);
}
