#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "logging.h"

enum { WINE_TRACE_CAPACITY = 1023 };

extern RuntimeContext *wine_bridge_active_runtime(void);
int wine_nx_runtime_verbose;

void carafe_runtime_trace(const char *message)
{
    if (!message)
        return;
    int saved_error = errno;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = runtime ? logging_write(runtime, message) : RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_NOT_FOUND || status == RUNTIME_STATUS_IO_ERROR)
        (void)fprintf(stderr, "%s\n", message);
    errno = saved_error;
}

static void write_formatted_trace(const char *format, va_list arguments)
{
    char message[WINE_TRACE_CAPACITY];
    int saved_error = errno;
    if (vsnprintf(message, sizeof(message), format, arguments) >= 0)
        carafe_runtime_trace(message);
    errno = saved_error;
}

void carafe_runtime_tracef(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    write_formatted_trace(format, arguments);
    va_end(arguments);
}

static bool is_legacy_runtime_trace(const char *format)
{
    static const char *const runtime_tags[] = {
        "[BOOT]", "[CARAFE]", "[EXC]", "[FAIL]", "[EXIT]",
        "[THREAD]", "[CHILD]", "[IO]", "[AFFINITY]", "[LIFECYCLE]", "[WOW64]"
    };
    if (format[0] != '[')
        return false;
    for (size_t index = 0; index < sizeof(runtime_tags) / sizeof(*runtime_tags); ++index) {
        const char *tag = runtime_tags[index];
        if (!strncmp(format, tag, strlen(tag)))
            return true;
    }
    return false;
}

void horizon_trace(const char *format, ...)
{
    if (!format || (!wine_nx_runtime_verbose && !is_legacy_runtime_trace(format)))
        return;
    va_list arguments;
    va_start(arguments, format);
    write_formatted_trace(format, arguments);
    va_end(arguments);
}

#ifdef __SWITCH__
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/iosupport.h>
#include <time.h>
#include <unistd.h>

#define __WINESRC__
#include <windef.h>
#include <winbase.h>
#include <wingdi.h>
#include <winuser.h>
#include <winternl.h>
#include <wine/server.h>

#include "display_settings_abi.h"
#include "frontend_runtime_log.h"
#include "../display_recovery.h"
#include "named_pipes.h"
#include "thread_creation_abi.h"
#include "../protocol_internal.h"

enum { WINE_TRANSPORT_PIPE_CAPACITY = NAMED_PIPE_DEFAULT_CAPACITY };

enum { WINE_TICKS_PER_SECOND = 10000000, WINE_NANOSECONDS_PER_TICK = 100 };

static const int64_t wine_epoch_seconds = INT64_C(11644473600);

typedef struct WineTransportPipe {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    size_t read_position;
    size_t used;
    bool reader_open;
    bool writer_open;
    unsigned char data[WINE_TRANSPORT_PIPE_CAPACITY];
} WineTransportPipe;

typedef struct WineTransportEndpoint {
    WineTransportPipe *pipe;
    bool writer;
} WineTransportEndpoint;

typedef struct WineSyncLayout {
    size_t request_size;
    size_t reply_size;
} WineSyncLayout;

_Static_assert(WINE_BRIDGE_PROTOCOL_VERSION == SERVER_PROTOCOL_VERSION, "Wine server protocol version");
_Static_assert(sizeof(WineBridgeRequestHeader) == sizeof(struct request_header), "Wine request header");
_Static_assert(sizeof(WineBridgeReplyHeader) == sizeof(struct reply_header), "Wine reply header");
_Static_assert(sizeof(union generic_reply) == sizeof(struct request_max_size), "Wine fixed transport reply");
_Static_assert(__SERVER_MAX_DATA <= WINE_BRIDGE_MAX_REQUEST_SEGMENTS, "Wine request segment limit");
_Static_assert(sizeof(ssize_t) == sizeof(ptrdiff_t), "Switch ssize_t limit");

#define CHECK_USER_LAYOUT(operation, request_type, reply_type, opcode) \
    _Static_assert((unsigned)REQ_##operation == (unsigned)(opcode) && \
                   sizeof(struct operation##_request) == sizeof(request_type) && \
                   sizeof(struct operation##_reply) == sizeof(reply_type), #operation " protocol layout")

CHECK_USER_LAYOUT(create_class, WireCreateClassRequest, WireCreateClassReply, WIRE_CREATE_CLASS);
CHECK_USER_LAYOUT(destroy_class, WireDestroyClassRequest, WireDestroyClassReply, WIRE_DESTROY_CLASS);
CHECK_USER_LAYOUT(set_class_info, WireSetClassInfoRequest, WireSetClassInfoReply, WIRE_SET_CLASS_INFO);
CHECK_USER_LAYOUT(get_desktop_window, WireGetDesktopWindowRequest, WireGetDesktopWindowReply, WIRE_GET_DESKTOP_WINDOW);
CHECK_USER_LAYOUT(set_user_object_info, WireSetUserObjectInfoRequest, WireSetUserObjectInfoReply,
                  WIRE_SET_USER_OBJECT_INFO);
CHECK_USER_LAYOUT(get_thread_input, WireGetThreadInputRequest, WireGetThreadInputReply, WIRE_GET_THREAD_INPUT);
CHECK_USER_LAYOUT(get_key_state, WireGetKeyStateRequest, WireGetKeyStateReply, WIRE_GET_KEY_STATE);
CHECK_USER_LAYOUT(set_key_state, WireSetKeyStateRequest, WineBridgeReplyHeader, WIRE_SET_KEY_STATE);
CHECK_USER_LAYOUT(set_window_fnid, WireSetWindowFnidRequest, WineBridgeReplyHeader, WIRE_SET_WINDOW_FNID);
CHECK_USER_LAYOUT(register_hotkey, WireRegisterHotkeyRequest, WireRegisterHotkeyReply, WIRE_REGISTER_HOTKEY);
CHECK_USER_LAYOUT(unregister_hotkey, WireUnregisterHotkeyRequest, WireUnregisterHotkeyReply, WIRE_UNREGISTER_HOTKEY);
CHECK_USER_LAYOUT(get_msg_queue, WireGetMsgQueueRequest, WireGetMsgQueueReply, WIRE_GET_MSG_QUEUE);
CHECK_USER_LAYOUT(set_hook, WireSetHookRequest, WireSetHookReply, WIRE_SET_HOOK);
CHECK_USER_LAYOUT(remove_hook, WireRemoveHookRequest, WineBridgeReplyHeader, WIRE_REMOVE_HOOK);
CHECK_USER_LAYOUT(start_hook_chain, WireStartHookChainRequest, WireStartHookChainReply, WIRE_START_HOOK_CHAIN);
CHECK_USER_LAYOUT(finish_hook_chain, WireFinishHookChainRequest, WineBridgeReplyHeader, WIRE_FINISH_HOOK_CHAIN);
CHECK_USER_LAYOUT(get_hook_info, WireGetHookInfoRequest, WireGetHookInfoReply, WIRE_GET_HOOK_INFO);
CHECK_USER_LAYOUT(list_processes, WireListProcessesRequest, WireListProcessesReply, WIRE_LIST_PROCESSES);

_Static_assert(sizeof(struct process_info) == sizeof(WireProcessInfo) &&
               offsetof(struct process_info, unix_pid) == offsetof(WireProcessInfo, unix_pid), "process info layout");
_Static_assert(sizeof(struct thread_info) == sizeof(WireThreadInfo) &&
               offsetof(struct thread_info, entry_point) == offsetof(WireThreadInfo, entry_point), "thread info layout");

#undef CHECK_USER_LAYOUT

int horizon_fast_sync_enabled = 1;
const char wine_build[] = "wine-11.18-nx";

static pthread_once_t pipe_device_once = PTHREAD_ONCE_INIT;
static int pipe_device = -1;
static int pipe_device_error;

static void unlock_pipe(WineTransportPipe *pipe_state)
{
    if (pthread_mutex_unlock(&pipe_state->lock))
        abort();
}

static void signal_pipe(WineTransportPipe *pipe_state)
{
    if (pthread_cond_broadcast(&pipe_state->changed))
        abort();
}

static void destroy_pipe(WineTransportPipe *pipe_state)
{
    if (pthread_cond_destroy(&pipe_state->changed) || pthread_mutex_destroy(&pipe_state->lock))
        abort();
    free(pipe_state);
}

static int close_pipe_endpoint(struct _reent *reentrancy, void *data)
{
    WineTransportEndpoint *endpoint = data;
    WineTransportPipe *pipe_state = endpoint->pipe;
    int error = pthread_mutex_lock(&pipe_state->lock);
    if (error) {
        reentrancy->_errno = error;
        return -1;
    }
    if (endpoint->writer)
        pipe_state->writer_open = false;
    else
        pipe_state->reader_open = false;
    bool unused = !pipe_state->reader_open && !pipe_state->writer_open;
    signal_pipe(pipe_state);
    unlock_pipe(pipe_state);
    if (unused)
        destroy_pipe(pipe_state);
    return 0;
}

static ssize_t read_pipe_endpoint(struct _reent *reentrancy, void *data, char *buffer, size_t size)
{
    WineTransportEndpoint *endpoint = data;
    if (endpoint->writer) {
        reentrancy->_errno = EBADF;
        return -1;
    }
    if (!size)
        return 0;
    WineTransportPipe *pipe_state = endpoint->pipe;
    int error = pthread_mutex_lock(&pipe_state->lock);
    if (error) {
        reentrancy->_errno = error;
        return -1;
    }
    while (!pipe_state->used && pipe_state->writer_open && !error)
        error = pthread_cond_wait(&pipe_state->changed, &pipe_state->lock);
    if (error) {
        unlock_pipe(pipe_state);
        reentrancy->_errno = error;
        return -1;
    }
    size_t count = size < pipe_state->used ? size : pipe_state->used;
    size_t first = WINE_TRANSPORT_PIPE_CAPACITY - pipe_state->read_position;
    if (first > count)
        first = count;
    if (count) {
        memcpy(buffer, pipe_state->data + pipe_state->read_position, first);
        memcpy(buffer + first, pipe_state->data, count - first);
        pipe_state->read_position = (pipe_state->read_position + count) % WINE_TRANSPORT_PIPE_CAPACITY;
        pipe_state->used -= count;
        signal_pipe(pipe_state);
    }
    unlock_pipe(pipe_state);
    return (ssize_t)count;
}

static ssize_t write_pipe_endpoint(struct _reent *reentrancy, void *data, const char *buffer, size_t size)
{
    WineTransportEndpoint *endpoint = data;
    if (!endpoint->writer || size > (size_t)PTRDIFF_MAX) {
        reentrancy->_errno = endpoint->writer ? EINVAL : EBADF;
        return -1;
    }
    if (!size)
        return 0;
    WineTransportPipe *pipe_state = endpoint->pipe;
    int error = pthread_mutex_lock(&pipe_state->lock);
    if (error) {
        reentrancy->_errno = error;
        return -1;
    }
    size_t written = 0;
    while (written < size) {
        size_t remaining = size - written;
        size_t minimum_space = size <= PIPE_BUF ? remaining : 1;
        while (WINE_TRANSPORT_PIPE_CAPACITY - pipe_state->used < minimum_space &&
               pipe_state->reader_open && !error)
            error = pthread_cond_wait(&pipe_state->changed, &pipe_state->lock);
        if (error || !pipe_state->reader_open)
            break;
        size_t space = WINE_TRANSPORT_PIPE_CAPACITY - pipe_state->used;
        size_t count = remaining < space ? remaining : space;
        size_t position = (pipe_state->read_position + pipe_state->used) % WINE_TRANSPORT_PIPE_CAPACITY;
        size_t first = WINE_TRANSPORT_PIPE_CAPACITY - position;
        if (first > count)
            first = count;
        memcpy(pipe_state->data + position, buffer + written, first);
        memcpy(pipe_state->data, buffer + written + first, count - first);
        pipe_state->used += count;
        written += count;
        signal_pipe(pipe_state);
    }
    unlock_pipe(pipe_state);
    if (written)
        return (ssize_t)written;
    reentrancy->_errno = error ? error : EPIPE;
    return -1;
}

static int stat_pipe_endpoint(struct _reent *reentrancy, void *data, struct stat *info)
{
    (void)reentrancy;
    (void)data;
    *info = (struct stat){.st_mode = S_IFIFO | S_IRUSR | S_IWUSR, .st_nlink = 1};
    return 0;
}

static void install_pipe_device(void)
{
    static const devoptab_t operations = {
        .name = "carafe-wine-pipe", .structSize = sizeof(WineTransportEndpoint), .close_r = close_pipe_endpoint,
        .read_r = read_pipe_endpoint, .write_r = write_pipe_endpoint, .fstat_r = stat_pipe_endpoint
    };
    pipe_device = AddDevice(&operations);
    if (pipe_device < 0)
        pipe_device_error = errno ? errno : ENFILE;
}

static WineTransportPipe *create_pipe(void)
{
    WineTransportPipe *pipe_state = calloc(1, sizeof(*pipe_state));
    if (!pipe_state)
        return NULL;
    int error = pthread_mutex_init(&pipe_state->lock, NULL);
    if (!error) {
        error = pthread_cond_init(&pipe_state->changed, NULL);
        if (!error)
            return pipe_state;
        if (pthread_mutex_destroy(&pipe_state->lock))
            abort();
    }
    free(pipe_state);
    errno = error;
    return NULL;
}

int horizon_pipe(int descriptors[2])
{
    if (!descriptors) {
        errno = EFAULT;
        return -1;
    }
    descriptors[0] = descriptors[1] = -1;
    int error = pthread_once(&pipe_device_once, install_pipe_device);
    if (error || pipe_device < 0) {
        errno = error ? error : pipe_device_error;
        return -1;
    }
    WineTransportPipe *pipe_state = create_pipe();
    if (!pipe_state)
        return -1;
    int reader = __alloc_handle(pipe_device);
    int writer = reader >= 0 ? __alloc_handle(pipe_device) : -1;
    if (writer < 0) {
        if (reader >= 0)
            __release_handle(reader);
        destroy_pipe(pipe_state);
        errno = EMFILE;
        return -1;
    }
    pipe_state->reader_open = pipe_state->writer_open = true;
    *(WineTransportEndpoint *)__get_handle(reader)->fileStruct = (WineTransportEndpoint){pipe_state, false};
    *(WineTransportEndpoint *)__get_handle(writer)->fileStruct = (WineTransportEndpoint){pipe_state, true};
    descriptors[0] = reader;
    descriptors[1] = writer;
    return 0;
}

int horizon_server_connect(void)
{
    int descriptor = wine_bridge_take_bootstrap_descriptor(wine_bridge_current_connection());
    if (descriptor < 0)
        errno = ENOSYS;
    return descriptor;
}


BOOL carafe_wine_use_fd_cache(void)
{
    const WineBridgeConnection *connection = wine_bridge_current_connection();
    return connection && connection->root_guest;
}

static WineBridgeNtStatus initialize_first_thread(WineBridgeConnection *connection,
                                                  const struct __server_request_info *call,
                                                  union generic_reply *out)
{
    GuestProcessRecord process;
    uint32_t process_id = processes_guest_process_id(connection->process);
    RuntimeStatus status = processes_guest_process_query(connection->runtime, process_id,
                                                         GUEST_CURRENT_PROCESS_HANDLE, &process);
    if (status != RUNTIME_STATUS_OK)
        return wine_bridge_runtime_to_ntstatus(status);
    if (!connection->root_guest || !connection->thread_id || process.phase != GUEST_PROCESS_CREATED)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    static const uint16_t machines[] = {GUEST_MACHINE_ARM64, GUEST_MACHINE_X64, GUEST_MACHINE_X86};
    const size_t size = sizeof(machines);
    if (!call->reply_data || call->u.req.request_header.reply_size < size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
    memcpy(call->reply_data, machines, size);
    out->init_first_thread_reply = (struct init_first_thread_reply){
        .__header.reply_size = (data_size_t)size,
        .pid = process_id,
        .tid = connection->thread_id,
        .session_id = WIRE_ROOT_SESSION_ID,
        .server_start = (now.tv_sec + wine_epoch_seconds) * WINE_TICKS_PER_SECOND +
                        now.tv_nsec / WINE_NANOSECONDS_PER_TICK
    };
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus dispatch_server_call(WineBridgeConnection *connection, const struct __server_request_info *call,
                                              union generic_reply *out)
{
    WineBridgeRequestHeader header;
    memcpy(&header, &call->u.req, sizeof(header));
    if (header.opcode == REQ_init_first_thread)
        return initialize_first_thread(connection, call, out);
    if (header.opcode == REQ_init_process_done) {
        const struct init_process_done_request *startup = &call->u.req.init_process_done_request;
        if (!startup->teb || !startup->peb)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        return wine_bridge_runtime_to_ntstatus(processes_guest_process_arm(connection->runtime,
                                                        processes_guest_process_id(connection->process)));
    }
    size_t request_size = wine_bridge_protocol_request_size(header.opcode);
    if (!request_size)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (call->data_count > __SERVER_MAX_DATA)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WineBridgeBytes segments[__SERVER_MAX_DATA];
    for (unsigned int index = 0; index < call->data_count; ++index)
        segments[index] = (WineBridgeBytes){call->data[index].ptr, call->data[index].size};
    WineBridgeBytes fixed = {(const unsigned char *)&call->u.req + sizeof(header), request_size - sizeof(header)};
    WineBridgeReplyHeader result;
    WineBridgeProtocolReply reply = {
        .fixed = (unsigned char *)out + sizeof(result), .fixed_capacity = sizeof(*out) - sizeof(result),
        .data = call->reply_data, .capacity = header.reply_size
    };
    RuntimeStatus status = wine_bridge_protocol_call(connection, NULL, &header, fixed, segments,
                                                   call->data_count, &reply, &result);
    if (status != RUNTIME_STATUS_OK)
        return wine_bridge_runtime_to_ntstatus(status);
    out->reply_header.reply_size = result.reply_size;
    return result.status;
}

static void report_unsupported_request(unsigned int opcode)
{
    static atomic_uint occurrences[REQ_NB_REQUESTS];
    if (opcode >= REQ_NB_REQUESTS)
        return;
    unsigned int count = 1 + atomic_fetch_add_explicit(&occurrences[opcode], 1, memory_order_relaxed);
    if (count == 1)
        carafe_runtime_tracef("[WINE] wine_bridge: unsupported server request %u", opcode);
    else if (count && !(count & (count - 1)))
        horizon_trace("[WINE] wine_bridge: unsupported server request %u repeated %u times", opcode, count);
}

unsigned int carafe_wine_server_call(struct __server_request_info *call)
{
    union generic_reply reply = {0};
    WineBridgeConnection *connection = wine_bridge_current_connection();
    reply.reply_header.error = connection ? dispatch_server_call(connection, call, &reply) :
                                          WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (reply.reply_header.error == WINE_BRIDGE_STATUS_NOT_IMPLEMENTED)
        report_unsupported_request((unsigned int)call->u.req.request_header.req);
    call->u.reply = reply;
    return reply.reply_header.error;
}

#define WINE_SYNC_LAYOUT(name) \
    case REQ_##name: return (WineSyncLayout){sizeof(struct name##_request), sizeof(struct name##_reply)}

static WineSyncLayout sync_layout(unsigned int opcode)
{
    switch (opcode) {
    WINE_SYNC_LAYOUT(select);
    WINE_SYNC_LAYOUT(event_op);
    WINE_SYNC_LAYOUT(query_event);
    WINE_SYNC_LAYOUT(release_mutex);
    WINE_SYNC_LAYOUT(query_mutex);
    WINE_SYNC_LAYOUT(release_semaphore);
    WINE_SYNC_LAYOUT(query_semaphore);
    default: return (WineSyncLayout){0};
    }
}

int horizon_server_sync_call(unsigned int thread_id, const void *request, const void *data,
                             unsigned int data_size, void *reply, void *reply_data)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!horizon_fast_sync_enabled || !connection || !thread_id || thread_id != connection->thread_id ||
        !request || !reply)
        return 0;
    WineBridgeRequestHeader input;
    memcpy(&input, request, sizeof(input));
    WineSyncLayout layout = sync_layout(input.opcode);
    if (!layout.request_size || input.request_size != data_size || (data_size && !data) ||
        (input.reply_size && !reply_data))
        return 0;
    WineBridgeBytes request_data = {data, data_size};
    WineBridgeBytes fixed = {(const unsigned char *)request + sizeof(input), layout.request_size - sizeof(input)};
    union generic_reply message = {0};
    WineBridgeReplyHeader output;
    WineBridgeProtocolReply response = {
        .fixed = (unsigned char *)&message + sizeof(output), .fixed_capacity = layout.reply_size - sizeof(output),
        .data = reply_data, .capacity = input.reply_size
    };
    RuntimeStatus status = wine_bridge_protocol_call(connection, NULL, &input, fixed, &request_data,
                                                   data_size != 0, &response, &output);
    if (status != RUNTIME_STATUS_OK)
        return 0;
    memcpy(&message, &output, sizeof(output));
    memcpy(reply, &message, sizeof(message));
    return 1;
}

void carafe_runtime_publish_guest_exit(const char *message, uint32_t exit_code)
{
    wine_bridge_set_guest_thread_wait_active(false);
    int saved_error = errno;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = runtime ? logging_publish(runtime, message) : RUNTIME_STATUS_NOT_FOUND;
#if CARAFE_ENABLE_OVERLAY
    char path[FILE_SYSTEM_PATH_CAPACITY];
    RuntimeStatus located = wine_frontend_locate_recovery(path, sizeof(path));
    RuntimeStatus recorded = wine_display_record_guest_failure(located == RUNTIME_STATUS_OK ? path : NULL,
                                                               exit_code, wine_bridge_display_elapsed_seconds());
    if (recorded != RUNTIME_STATUS_OK && recorded != RUNTIME_STATUS_NOT_FOUND)
        (void)logging_write(runtime, "wine_bridge: could not record failed guest exit");
#else
    (void)exit_code;
#endif
    if (status != RUNTIME_STATUS_OK)
        (void)fprintf(stderr, "%s\n", message);
    errno = saved_error;
}

int horizon_async_any_ready(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    return runtime && async_io_any_ready(async_io_runtime_queue(runtime));
}

int horizon_server_receive_fd(unsigned int *handle)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!connection) {
        errno = ENOTCONN;
        return -1;
    }
    uint32_t cookie;
    int descriptor;
    RuntimeStatus status = wine_bridge_server_receive_fd(connection, &cookie, &descriptor);
    if (status != RUNTIME_STATUS_OK) {
        errno = status == RUNTIME_STATUS_NOT_FOUND ? EAGAIN : EIO;
        return -1;
    }
    if (handle)
        *handle = cookie;
    return descriptor;
}

void horizon_server_send_fd(int descriptor)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    RuntimeStatus status = connection ? wine_bridge_server_send_fd(connection, descriptor) : RUNTIME_STATUS_NOT_FOUND;
    if (status != RUNTIME_STATUS_OK)
        carafe_runtime_tracef("wine_bridge: send descriptor %d (%s)", descriptor, runtime_status_to_string(status));
}
#endif
