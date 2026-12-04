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

struct IoCompletionPort {
    atomic_size_t references;
    pthread_mutex_t lock;
    pthread_cond_t available;
    IoCompletionEntry *head;
    IoCompletionEntry **tail;
    size_t depth;
    bool closed;
};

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
    pthread_cond_destroy(&port->available);
    pthread_mutex_destroy(&port->lock);
    free(port);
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
    int error = pthread_cond_broadcast(&port->available);
    pthread_mutex_unlock(&port->lock);
    return error ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OK;
}

static RuntimeStatus post_packet(IoCompletionPort *port, const IoCompletionPacket *packet)
{
    if (port->closed) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    IoCompletionEntry *entry = malloc(sizeof(*entry));
    if (!entry) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    *entry = (IoCompletionEntry){.packet = *packet};
    *port->tail = entry;
    port->tail = &entry->next;
    ++port->depth;
    return pthread_cond_signal(&port->available) ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OK;
}

RuntimeStatus io_completion_port_post(IoCompletionPort *port, const IoCompletionPacket *packet)
{
    if (!port || !packet) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&port->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = post_packet(port, packet);
    pthread_mutex_unlock(&port->lock);
    return status;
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

static IoCompletionWait take_packet(IoCompletionPort *port, IoCompletionPacket *out_packet)
{
    if (port->closed) {
        return IO_COMPLETION_CLOSED;
    }
    if (!port->head) {
        return IO_COMPLETION_TIMED_OUT;
    }

    IoCompletionEntry *entry = port->head;
    port->head = entry->next;
    if (!port->head) {
        port->tail = &port->head;
    }
    --port->depth;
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
