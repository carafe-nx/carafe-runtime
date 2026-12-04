#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "logging.h"
#include "protocol_internal.h"

enum {
    WIRE_INLINE_DATA_SIZE = 512,
    WIRE_FIRST_HANDLE = 0x20,
    WIRE_HANDLE_STEP = 4,
    WIRE_INDEX_MASK = 0xffff,
    WIRE_GENERATION_SHIFT = 16,
    WIRE_GENERATION_MAXIMUM = 0x7fff,
    WIRE_INITIAL_HANDLE_CAPACITY = 16,
    WIRE_MAXIMUM_HANDLES = (0xffef - WIRE_FIRST_HANDLE) / WIRE_HANDLE_STEP + 1,
    WIRE_OBJECT_NAME_LIMIT = 65534,
    WIRE_TICKS_PER_SECOND = 10000000,
    WIRE_NANOSECONDS_PER_TICK = 100
};

#define WIRE_UNIX_EPOCH_OFFSET_SECONDS UINT64_C(11644473600)
#define WIRE_STATUS_INFO_LENGTH_MISMATCH UINT32_C(0xc0000004)

typedef struct WireDirectoryEntry {
    FileSystemDirectoryEntry entry;
    size_t mask_length;
    uint16_t mask[];
} WireDirectoryEntry;

typedef struct WireSlot {
    WireHandle handle;
    WireDirectoryEntry *directory_entry;
    uint16_t generation;
    uint16_t next_free;
} WireSlot;

typedef struct WireStagedMappingFd {
    struct WireStagedMappingFd *next;
    WineBridgeConnection *connection;
    uint32_t handle;
} WireStagedMappingFd;

typedef struct WireProcess {
    struct WireProcess *next;
    RuntimeContext *runtime;
    GuestProcess *process;
    uint32_t process_id;
    WireSlot *slots;
    size_t count;
    size_t capacity;
    uint16_t free_slot;
    AsyncDeliveryOps delivery;
    void *delivery_context;
    WirePipeWrite *pipe_writes;
    WireStagedMappingFd *mapping_descriptors;
} WireProcess;

typedef struct WireLayout {
    size_t request_size;
    size_t reply_size;
    WineBridgeNtStatus (*dispatch)(WireFrame *frame);
} WireLayout;

static const WireLayout wire_layouts[] = {
    [WIRE_NEW_THREAD] = {sizeof(WireNewThreadRequest), sizeof(WireNewThreadReply), wine_wire_objects},
    [WIRE_TERMINATE_PROCESS] = {sizeof(WireTerminateProcessRequest), sizeof(WireTerminateProcessReply), wine_wire_objects},
    [WIRE_TERMINATE_THREAD] = {sizeof(WireTerminateThreadRequest), sizeof(WireTerminateThreadReply), wine_wire_objects},
    [WIRE_GET_PROCESS_INFO] = {sizeof(WireGetProcessInfoRequest), sizeof(WireGetProcessInfoReply), wine_wire_objects},
    [WIRE_GET_THREAD_INFO] = {sizeof(WireGetThreadInfoRequest), sizeof(WireGetThreadInfoReply), wine_wire_objects},
    [WIRE_SUSPEND_THREAD] = {sizeof(WireSuspendThreadRequest), sizeof(WireSuspendThreadReply), wine_wire_objects},
    [WIRE_RESUME_THREAD] = {sizeof(WireResumeThreadRequest), sizeof(WireResumeThreadReply), wine_wire_objects},
    [WIRE_CLOSE_HANDLE] = {sizeof(WireCloseHandleRequest), sizeof(WireCloseHandleReply), wine_wire_objects},
    [WIRE_OPEN_PROCESS] = {sizeof(WireOpenProcessRequest), sizeof(WireOpenProcessReply), wine_wire_objects},
    [WIRE_OPEN_THREAD] = {sizeof(WireOpenThreadRequest), sizeof(WireOpenThreadReply), wine_wire_objects},
    [WIRE_SELECT] = {sizeof(WireSelectRequest), sizeof(WireSelectReply), wine_wire_objects},
    [WIRE_CREATE_EVENT] = {sizeof(WireCreateEventRequest), sizeof(WireCreateEventReply), wine_wire_objects},
    [WIRE_EVENT_OP] = {sizeof(WireEventOpRequest), sizeof(WireEventOpReply), wine_wire_objects},
    [WIRE_QUERY_EVENT] = {sizeof(WireQueryEventRequest), sizeof(WireQueryEventReply), wine_wire_objects},
    [WIRE_OPEN_EVENT] = {sizeof(WireOpenEventRequest), sizeof(WireOpenEventReply), wine_wire_objects},
    [WIRE_CREATE_KEYED_EVENT] = {sizeof(WireCreateKeyedEventRequest), sizeof(WireCreateKeyedEventReply), wine_wire_objects},
    [WIRE_OPEN_KEYED_EVENT] = {sizeof(WireOpenKeyedEventRequest), sizeof(WireOpenKeyedEventReply), wine_wire_objects},
    [WIRE_CREATE_MUTEX] = {sizeof(WireCreateMutexRequest), sizeof(WireCreateMutexReply), wine_wire_objects},
    [WIRE_RELEASE_MUTEX] = {sizeof(WireReleaseMutexRequest), sizeof(WireReleaseMutexReply), wine_wire_objects},
    [WIRE_OPEN_MUTEX] = {sizeof(WireOpenMutexRequest), sizeof(WireOpenMutexReply), wine_wire_objects},
    [WIRE_QUERY_MUTEX] = {sizeof(WireQueryMutexRequest), sizeof(WireQueryMutexReply), wine_wire_objects},
    [WIRE_CREATE_SEMAPHORE] = {sizeof(WireCreateSemaphoreRequest), sizeof(WireCreateSemaphoreReply), wine_wire_objects},
    [WIRE_RELEASE_SEMAPHORE] = {sizeof(WireReleaseSemaphoreRequest), sizeof(WireReleaseSemaphoreReply), wine_wire_objects},
    [WIRE_QUERY_SEMAPHORE] = {sizeof(WireQuerySemaphoreRequest), sizeof(WireQuerySemaphoreReply), wine_wire_objects},
    [WIRE_OPEN_SEMAPHORE] = {sizeof(WireOpenSemaphoreRequest), sizeof(WireOpenSemaphoreReply), wine_wire_objects},
    [WIRE_CREATE_KEY] = {sizeof(WireCreateKeyRequest), sizeof(WireCreateKeyReply), wine_wire_objects},
    [WIRE_OPEN_KEY] = {sizeof(WireOpenKeyRequest), sizeof(WireOpenKeyReply), wine_wire_objects},
    [WIRE_DELETE_KEY] = {sizeof(WireDeleteKeyRequest), sizeof(WireDeleteKeyReply), wine_wire_objects},
    [WIRE_SET_KEY_VALUE] = {sizeof(WireSetKeyValueRequest), sizeof(WireSetKeyValueReply), wine_wire_objects},
    [WIRE_GET_KEY_VALUE] = {sizeof(WireGetKeyValueRequest), sizeof(WireGetKeyValueReply), wine_wire_objects},
    [WIRE_DELETE_KEY_VALUE] = {sizeof(WireDeleteKeyValueRequest), sizeof(WireDeleteKeyValueReply), wine_wire_objects},
    [WIRE_GET_TOKEN_SID] = {sizeof(WireGetTokenSidRequest), sizeof(WireGetTokenSidReply), wine_wire_objects},
    [WIRE_CREATE_TIMER] = {sizeof(WireCreateTimerRequest), sizeof(WireCreateTimerReply), wine_wire_objects},
    [WIRE_OPEN_TIMER] = {sizeof(WireOpenTimerRequest), sizeof(WireOpenTimerReply), wine_wire_objects},
    [WIRE_SET_TIMER] = {sizeof(WireSetTimerRequest), sizeof(WireSetTimerReply), wine_wire_objects},
    [WIRE_CANCEL_TIMER] = {sizeof(WireCancelTimerRequest), sizeof(WireCancelTimerReply), wine_wire_objects},
    [WIRE_GET_TIMER_INFO] = {sizeof(WireGetTimerInfoRequest), sizeof(WireGetTimerInfoReply), wine_wire_objects},
    [WIRE_CREATE_FILE] = {sizeof(WireCreateFileRequest), sizeof(WireCreateFileReply), wine_wire_io},
    [WIRE_OPEN_FILE_OBJECT] = {sizeof(WireOpenFileObjectRequest), sizeof(WireOpenFileObjectReply), wine_wire_io},
    [WIRE_GET_HANDLE_FD] = {sizeof(WireGetHandleFdRequest), sizeof(WireGetHandleFdReply), wine_wire_descriptor},
    [WIRE_CREATE_MAPPING] = {sizeof(WireCreateMappingRequest), sizeof(WireMappingHandleReply), wine_wire_mapping},
    [WIRE_OPEN_MAPPING] = {sizeof(WireOpenMappingRequest), sizeof(WireMappingHandleReply), wine_wire_mapping},
    [WIRE_GET_MAPPING_INFO] = {sizeof(WireGetMappingInfoRequest), sizeof(WireGetMappingInfoReply), wine_wire_mapping},
    [WIRE_GET_IMAGE_MAP_ADDRESS] = {sizeof(WireGetImageMapAddressRequest), sizeof(WireGetImageMapAddressReply),
                                    wine_wire_mapping},
    [WIRE_MAP_VIEW] = {sizeof(WireMapViewRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_MAP_IMAGE_VIEW] = {sizeof(WireMapImageViewRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_MAP_BUILTIN_VIEW] = {sizeof(WireGetImageMapAddressRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_GET_IMAGE_VIEW_INFO] = {sizeof(WireMappingAddressRequest), sizeof(WireGetImageViewInfoReply),
                                 wine_wire_mapping},
    [WIRE_UNMAP_VIEW] = {sizeof(WireMappingAddressRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_GET_MAPPING_COMMITTED_RANGE] = {offsetof(WireMappingRangeRequest, size),
                                          sizeof(WireGetMappingCommittedRangeReply), wine_wire_mapping},
    [WIRE_ADD_MAPPING_COMMITTED_RANGE] = {sizeof(WireMappingRangeRequest), sizeof(WineBridgeReplyHeader),
                                          wine_wire_mapping},
    [WIRE_IS_SAME_MAPPING] = {offsetof(WireMappingRangeRequest, size), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_GET_MAPPING_FILENAME] = {sizeof(WireMappingAddressRequest), sizeof(WireGetMappingFilenameReply),
                                    wine_wire_mapping},
    [WIRE_RECV_SOCKET] = {sizeof(WireRecvSocketRequest), sizeof(WireRecvSocketReply), wine_wire_io},
    [WIRE_SEND_SOCKET] = {sizeof(WireSendSocketRequest), sizeof(WireSendSocketReply), wine_wire_io},
    [WIRE_SOCKET_GET_EVENTS] = {sizeof(WireSocketGetEventsRequest), sizeof(WireSocketGetEventsReply), wine_wire_io},
    [WIRE_REGISTER_ASYNC] = {sizeof(WireRegisterAsyncRequest), sizeof(WireRegisterAsyncReply), wine_wire_io},
    [WIRE_CANCEL_ASYNC] = {sizeof(WireCancelAsyncRequest), sizeof(WireCancelAsyncReply), wine_wire_io},
    [WIRE_READ] = {sizeof(WireReadRequest), sizeof(WireReadReply), wine_wire_io},
    [WIRE_WRITE] = {sizeof(WireWriteRequest), sizeof(WireWriteReply), wine_wire_io},
    [WIRE_IOCTL] = {sizeof(WireIoctlRequest), sizeof(WireIoctlReply), wine_wire_io},
    [WIRE_CREATE_NAMED_PIPE] = {sizeof(WireCreateNamedPipeRequest), sizeof(WireCreateNamedPipeReply), wine_wire_io},
    [WIRE_SET_NAMED_PIPE_INFO] = {sizeof(WireSetNamedPipeInfoRequest), sizeof(WireSetNamedPipeInfoReply), wine_wire_io},
    [WIRE_CREATE_COMPLETION] = {sizeof(WireCreateCompletionRequest), sizeof(WireCreateCompletionReply), wine_wire_io},
    [WIRE_ADD_COMPLETION] = {sizeof(WireAddCompletionRequest), sizeof(WireAddCompletionReply), wine_wire_io},
    [WIRE_REMOVE_COMPLETION] = {sizeof(WireRemoveCompletionRequest), sizeof(WireRemoveCompletionReply), wine_wire_io},
    [WIRE_GET_THREAD_COMPLETION] = {sizeof(WireGetThreadCompletionRequest), sizeof(WireGetThreadCompletionReply),
                                    wine_wire_io},
    [WIRE_QUERY_COMPLETION] = {sizeof(WireQueryCompletionRequest), sizeof(WireQueryCompletionReply), wine_wire_io},
    [WIRE_SET_COMPLETION_INFO] = {sizeof(WireSetCompletionInfoRequest), sizeof(WireSetCompletionInfoReply), wine_wire_io},
    [WIRE_ADD_FD_COMPLETION] = {sizeof(WireAddFdCompletionRequest), sizeof(WireAddFdCompletionReply), wine_wire_io},
    [WIRE_SET_FD_COMPLETION_MODE] = {sizeof(WireSetFdCompletionModeRequest), sizeof(WireSetFdCompletionModeReply), wine_wire_io},
    [WIRE_QUERY_DIRECTORY_FILE] = {sizeof(WireQueryDirectoryFileRequest), sizeof(WireQueryDirectoryFileReply), wine_wire_io},
    [WIRE_GET_MSG_QUEUE_HANDLE] = {sizeof(WireGetMsgQueueHandleRequest), sizeof(WireGetMsgQueueHandleReply), wine_wire_user},
    [WIRE_SET_QUEUE_MASK] = {sizeof(WireSetQueueMaskRequest), sizeof(WireSetQueueMaskReply), wine_wire_user},
    [WIRE_GET_QUEUE_STATUS] = {sizeof(WireGetQueueStatusRequest), sizeof(WireGetQueueStatusReply), wine_wire_user},
    [WIRE_SEND_MESSAGE] = {sizeof(WireSendMessageRequest), sizeof(WireSendMessageReply), wine_wire_user},
    [WIRE_GET_MESSAGE] = {sizeof(WireGetMessageRequest), sizeof(WireGetMessageReply), wine_wire_user},
    [WIRE_POST_QUIT_MESSAGE] = {sizeof(WirePostQuitMessageRequest), sizeof(WirePostQuitMessageReply), wine_wire_user},
    [WIRE_CREATE_WINDOW] = {sizeof(WireCreateWindowRequest), sizeof(WireCreateWindowReply), wine_wire_user},
    [WIRE_DESTROY_WINDOW] = {sizeof(WireDestroyWindowRequest), sizeof(WireDestroyWindowReply), wine_wire_user},
    [WIRE_GET_WINDOW_TREE] = {sizeof(WireGetWindowTreeRequest), sizeof(WireGetWindowTreeReply), wine_wire_user},
    [WIRE_SET_WINDOW_POS] = {sizeof(WireSetWindowPosRequest), sizeof(WireSetWindowPosReply), wine_wire_user},
    [WIRE_CREATE_WINSTATION] = {sizeof(WireCreateWinstationRequest), sizeof(WireCreateWinstationReply), wine_wire_user},
    [WIRE_OPEN_WINSTATION] = {sizeof(WireOpenWinstationRequest), sizeof(WireOpenWinstationReply), wine_wire_user},
    [WIRE_CLOSE_WINSTATION] = {sizeof(WireCloseWinstationRequest), sizeof(WireCloseWinstationReply), wine_wire_user},
    [WIRE_GET_PROCESS_WINSTATION] = {sizeof(WireGetProcessWinstationRequest), sizeof(WireGetProcessWinstationReply), wine_wire_user},
    [WIRE_SET_PROCESS_WINSTATION] = {sizeof(WireSetProcessWinstationRequest), sizeof(WireSetProcessWinstationReply), wine_wire_user},
    [WIRE_CREATE_DESKTOP] = {sizeof(WireCreateDesktopRequest), sizeof(WireCreateDesktopReply), wine_wire_user},
    [WIRE_OPEN_DESKTOP] = {sizeof(WireOpenDesktopRequest), sizeof(WireOpenDesktopReply), wine_wire_user},
    [WIRE_CLOSE_DESKTOP] = {sizeof(WireCloseDesktopRequest), sizeof(WireCloseDesktopReply), wine_wire_user},
    [WIRE_GET_THREAD_DESKTOP] = {sizeof(WireGetThreadDesktopRequest), sizeof(WireGetThreadDesktopReply), wine_wire_user},
    [WIRE_SET_THREAD_DESKTOP] = {sizeof(WireSetThreadDesktopRequest), sizeof(WireSetThreadDesktopReply), wine_wire_user},
    [WIRE_OPEN_CLIPBOARD] = {sizeof(WireOpenClipboardRequest), sizeof(WireOpenClipboardReply), wine_wire_user},
    [WIRE_CLOSE_CLIPBOARD] = {sizeof(WireCloseClipboardRequest), sizeof(WireCloseClipboardReply), wine_wire_user},
    [WIRE_EMPTY_CLIPBOARD] = {sizeof(WireEmptyClipboardRequest), sizeof(WireEmptyClipboardReply), wine_wire_user},
    [WIRE_SET_CLIPBOARD_DATA] = {sizeof(WireSetClipboardDataRequest), sizeof(WireSetClipboardDataReply), wine_wire_user},
    [WIRE_GET_CLIPBOARD_DATA] = {sizeof(WireGetClipboardDataRequest), sizeof(WireGetClipboardDataReply), wine_wire_user},
};

static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static WireProcess *wire_processes;
static atomic_size_t staged_mapping_fds;

size_t wine_bridge_protocol_request_size(uint32_t opcode)
{
    return opcode < sizeof(wire_layouts) / sizeof(*wire_layouts) ? wire_layouts[opcode].request_size : 0;
}

static void lock_handles(void)
{
    if (pthread_mutex_lock(&handle_lock) != 0)
        abort();
}

static void unlock_handles(void)
{
    if (pthread_mutex_unlock(&handle_lock) != 0)
        abort();
}

static WireProcess **process_slot(GuestProcess *process)
{
    WireProcess **slot = &wire_processes;
    while (*slot && (*slot)->process != process)
        slot = &(*slot)->next;
    return slot;
}

static void release_wire_process(WireProcess *state)
{
    while (state->pipe_writes) {
        WirePipeWrite *write = state->pipe_writes;
        state->pipe_writes = write->next;
        free(write);
    }
    while (state->mapping_descriptors) {
        WireStagedMappingFd *staged = state->mapping_descriptors;
        state->mapping_descriptors = staged->next;
        atomic_fetch_sub_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
        free(staged);
    }
    for (size_t index = 0; index < state->count; ++index) {
        free(state->slots[index].directory_entry);
        memory_mapping_release(state->slots[index].handle.mapping);
    }
    free(state->slots);
    free(state);
}

void wine_bridge_protocol_process_exit(GuestProcess *process)
{
    lock_handles();
    WireProcess **slot = process_slot(process);
    WireProcess *state = *slot;
    if (state)
        *slot = state->next;
    unlock_handles();
    if (state)
        release_wire_process(state);
}

void wine_bridge_protocol_shutdown(RuntimeContext *runtime)
{
    lock_handles();
    WireProcess **slot = &wire_processes;
    while (*slot) {
        WireProcess *state = *slot;
        if (state->runtime == runtime) {
            *slot = state->next;
            release_wire_process(state);
        } else {
            slot = &state->next;
        }
    }
    unlock_handles();
}

static WireProcess *ensure_wire_process(RuntimeContext *runtime, GuestProcess *process)
{
    WireProcess **slot = process_slot(process);
    if (!*slot) {
        *slot = calloc(1, sizeof(**slot));
        if (*slot) {
            (*slot)->runtime = runtime;
            (*slot)->process = process;
            (*slot)->process_id = processes_guest_process_id(process);
        }
    }
    return *slot;
}

RuntimeStatus wine_bridge_protocol_bind_delivery(RuntimeContext *runtime, GuestProcess *process,
                                                 const AsyncDeliveryOps *delivery,
                                                 void *context)
{
    if (!delivery)
        return RUNTIME_STATUS_OK;
    lock_handles();
    WireProcess *state = ensure_wire_process(runtime, process);
    if (state) {
        state->delivery = *delivery;
        state->delivery_context = context;
    }
    unlock_handles();
    return state ? RUNTIME_STATUS_OK : RUNTIME_STATUS_OUT_OF_MEMORY;
}

static uint32_t wire_handle_value(size_t index, const WireSlot *slot)
{
    return ((uint32_t)slot->generation << WIRE_GENERATION_SHIFT) |
           (WIRE_FIRST_HANDLE + (uint32_t)index * WIRE_HANDLE_STEP);
}

static uint32_t find_handle(const WireProcess *state, WireHandleKind kind, ServerHandle native)
{
    for (size_t index = 0; index < state->count; ++index)
        if (state->slots[index].handle.kind == kind && state->slots[index].handle.native == native)
            return wire_handle_value(index, &state->slots[index]);
    return 0;
}

static RuntimeStatus allocate_wire_slot(WireProcess *state, WireHandle handle, uint32_t *out_handle)
{
    size_t index;
    if (state->free_slot) {
        index = state->free_slot - 1;
        state->free_slot = state->slots[index].next_free;
    } else {
        if (state->count == WIRE_MAXIMUM_HANDLES)
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (state->count == state->capacity) {
            size_t capacity = state->capacity ? state->capacity * 2 : WIRE_INITIAL_HANDLE_CAPACITY;
            if (capacity > WIRE_MAXIMUM_HANDLES)
                capacity = WIRE_MAXIMUM_HANDLES;
            WireSlot *slots = realloc(state->slots, capacity * sizeof(*slots));
            if (!slots)
                return RUNTIME_STATUS_OUT_OF_MEMORY;
            state->capacity = capacity;
            state->slots = slots;
        }
        index = state->count++;
        state->slots[index] = (WireSlot){.generation = 1};
    }
    state->slots[index].handle = handle;
    *out_handle = wire_handle_value(index, &state->slots[index]);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_publish(WireFrame *frame, WireHandle handle, bool canonical, uint32_t *out_handle)
{
    lock_handles();
    WireProcess *state = ensure_wire_process(frame->connection->runtime, frame->connection->process);
    if (!state) {
        unlock_handles();
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *out_handle = canonical ? find_handle(state, handle.kind, handle.native) : 0;
    RuntimeStatus status = *out_handle ? RUNTIME_STATUS_OK : allocate_wire_slot(state, handle, out_handle);
    unlock_handles();
    return status;
}

RuntimeStatus wire_export_existing(WireFrame *frame, WireHandleKind kind, ServerHandle native, uint32_t *out_handle)
{
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    *out_handle = state && native ? find_handle(state, kind, native) : 0;
    unlock_handles();
    return !native || *out_handle ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

static WireSlot *lookup_wire_slot(WireFrame *frame, uint32_t handle, WireHandleKind kind)
{
    uint32_t low = handle & WIRE_INDEX_MASK;
    if (low < WIRE_FIRST_HANDLE || low % WIRE_HANDLE_STEP)
        return NULL;
    size_t index = (low - WIRE_FIRST_HANDLE) / WIRE_HANDLE_STEP;
    WireProcess *state = *process_slot(frame->connection->process);
    WireSlot *slot = state && index < state->count ? &state->slots[index] : NULL;
    if (!slot || slot->generation != handle >> WIRE_GENERATION_SHIFT || slot->handle.kind == WIRE_HANDLE_NONE ||
        (kind != WIRE_HANDLE_ANY && slot->handle.kind != kind))
        return NULL;
    return slot;
}

static RuntimeStatus resolve_wire_slot(WireFrame *frame, uint32_t handle, WireHandleKind kind,
                                       WireHandle *out_handle, bool remove)
{
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, handle, kind);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (slot) {
        *out_handle = slot->handle;
        status = RUNTIME_STATUS_OK;
        if (remove) {
            WireProcess *state = *process_slot(frame->connection->process);
            free(slot->directory_entry);
            slot->directory_entry = NULL;
            memory_mapping_release(slot->handle.mapping);
            out_handle->mapping = NULL;
            slot->handle = (WireHandle){0};
            if (slot->generation < WIRE_GENERATION_MAXIMUM) {
                ++slot->generation;
                slot->next_free = state->free_slot;
                state->free_slot = (uint16_t)(slot - state->slots + 1);
            }
        }
    }
    unlock_handles();
    return status;
}

RuntimeStatus wire_reference_mapping(WireFrame *frame, uint32_t handle, WireHandle *out_handle)
{
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, handle, WIRE_HANDLE_MAPPING);
    RuntimeStatus status = slot ? memory_mapping_retain(slot->handle.mapping) : RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK)
        *out_handle = slot->handle;
    unlock_handles();
    return status;
}

RuntimeStatus wire_stage_mapping_fd(WireFrame *frame, uint32_t handle, int descriptor)
{
    WireStagedMappingFd *staged = malloc(sizeof(*staged));
    if (!staged)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    RuntimeStatus status = !state ? RUNTIME_STATUS_NOT_FOUND :
        wine_bridge_server_queue_fd(frame->connection, descriptor, handle);
    if (status == RUNTIME_STATUS_OK) {
        *staged = (WireStagedMappingFd){state->mapping_descriptors, frame->connection, handle};
        state->mapping_descriptors = staged;
        atomic_fetch_add_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
    } else {
        free(staged);
    }
    unlock_handles();
    return status;
}

static void expire_mapping_fd(WireFrame *frame)
{
    if (!atomic_load_explicit(&staged_mapping_fds, memory_order_relaxed))
        return;
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    if (state) {
        WireStagedMappingFd **slot = &state->mapping_descriptors;
        while (*slot && (*slot)->connection != frame->connection)
            slot = &(*slot)->next;
        if (*slot) {
            WireStagedMappingFd *staged = *slot;
            *slot = staged->next;
            atomic_fetch_sub_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
            frame->mapping_fd_staged = frame->header->opcode == WIRE_GET_HANDLE_FD &&
                frame->input.get_handle_fd.handle == staged->handle;
            if (!frame->mapping_fd_staged) {
                int descriptor;
                RuntimeStatus status = wine_bridge_take_fd(frame->connection, staged->handle, &descriptor);
                if (status == RUNTIME_STATUS_OK && close(descriptor))
                    (void)logging_write(state->runtime, "wine_bridge: failed to close staged mapping descriptor");
            }
            free(staged);
        }
    }
    unlock_handles();
}

static WineBridgeNtStatus encode_directory_entry(WireFrame *frame, const FileSystemDirectoryEntry *entry)
{
    uint32_t name_size = entry->name_length * sizeof(*entry->name);
    size_t size = (sizeof(name_size) + name_size + 3u) & ~(size_t)3u;
    frame->output.query_directory_file.total_len = name_size;
    if (size > frame->reply->capacity)
        return WIRE_STATUS_INFO_LENGTH_MISMATCH;
    memset(frame->reply->data, 0, size);
    memcpy(frame->reply->data, &name_size, sizeof(name_size));
    memcpy((uint8_t *)frame->reply->data + sizeof(name_size), entry->name, name_size);
    frame->reply->size = size;
    return FILE_SYSTEM_SUCCESS;
}

static WineBridgeNtStatus load_directory_entry(WireFrame *frame, WireSlot *slot,
                                                const uint16_t *mask, size_t length)
{
    bool restart = frame->input.query_directory_file.restart_scan != 0;
    WireDirectoryEntry *staged = slot->directory_entry;
    if (staged && (restart || (length && (length != staged->mask_length ||
        memcmp(staged->mask, mask, length * sizeof(*mask)))))) {
        free(slot->directory_entry);
        slot->directory_entry = NULL;
    }
    if (slot->directory_entry) {
        WineBridgeNtStatus status = encode_directory_entry(frame, &slot->directory_entry->entry);
        if (status == FILE_SYSTEM_SUCCESS) {
            free(slot->directory_entry);
            slot->directory_entry = NULL;
        }
        return status;
    }
    FileSystemDirectoryEntry local;
    bool may_stage = frame->reply->capacity < sizeof(uint32_t) + sizeof(local.name);
    staged = may_stage ? malloc(sizeof(*staged) + length * sizeof(*mask)) : NULL;
    if (may_stage && !staged)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    FileSystemDirectoryEntry *entry = staged ? &staged->entry : &local;
    FileSystemRequest request = {.handle = slot->handle.native,
        .arguments.enumerate = {.mask = mask, .mask_length = length, .entries = entry, .capacity = 1, .restart = restart}
    };
    FileSystemReply reply;
    WineBridgeNtStatus status = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                     FILE_SYSTEM_OP_ENUMERATE, &request, &reply);
    if (status == FILE_SYSTEM_SUCCESS) {
        if (reply.io.information != 1 || entry->name_length > FILE_SYSTEM_NAME_CAPACITY)
            status = WINE_BRIDGE_STATUS_UNSUCCESSFUL;
        else
            status = encode_directory_entry(frame, entry);
    }
    if (may_stage) {
        if (status == WIRE_STATUS_INFO_LENGTH_MISMATCH) {
            staged->mask_length = length;
            if (length)
                memcpy(staged->mask, mask, length * sizeof(*mask));
            slot->directory_entry = staged;
        } else {
            free(staged);
        }
    }
    return status;
}

WineBridgeNtStatus wire_directory_entry(WireFrame *frame, uint32_t cookie, const uint16_t *mask, size_t length)
{
    if (length >= FILE_SYSTEM_NAME_CAPACITY)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_FILE);
    WineBridgeNtStatus status = slot ? load_directory_entry(frame, slot, mask, length) :
                                       WINE_BRIDGE_STATUS_INVALID_HANDLE;
    unlock_handles();
    return status;
}

RuntimeStatus wire_lookup(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle)
{
    if (handle == WIRE_CURRENT_PROCESS && kind == WIRE_HANDLE_PROCESS) {
        *out_handle = (WireHandle){.native = GUEST_CURRENT_PROCESS_HANDLE, .kind = kind};
        return RUNTIME_STATUS_OK;
    }
    if (handle == WIRE_CURRENT_THREAD && kind == WIRE_HANDLE_THREAD) {
        *out_handle = (WireHandle){.native = GUEST_CURRENT_THREAD_HANDLE, .kind = kind};
        return RUNTIME_STATUS_OK;
    }
    return resolve_wire_slot(frame, handle, kind, out_handle, false);
}

RuntimeStatus wire_remove(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle)
{
    return resolve_wire_slot(frame, handle, kind, out_handle, true);
}

RuntimeStatus wire_attributes(WineBridgeBytes data, WireAttributes *out_attributes)
{
    *out_attributes = (WireAttributes){0};
    if (!data.size)
        return RUNTIME_STATUS_OK;
    if (data.size < sizeof(WireObjectAttributes))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WireObjectAttributes *attributes = &out_attributes->value;
    memcpy(attributes, data.data, sizeof(*attributes));
    size_t remaining = data.size - sizeof(*attributes);
    if (attributes->name_len >= WIRE_OBJECT_NAME_LIMIT || (attributes->name_len & 1u) || (attributes->sd_len & 3u) ||
        attributes->sd_len > remaining || attributes->name_len > remaining - attributes->sd_len)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const unsigned char *name = (const unsigned char *)data.data + sizeof(*attributes) + attributes->sd_len;
    out_attributes->name = (WineBridgeBytes){name, attributes->name_len};
    size_t trailing = remaining - attributes->sd_len - attributes->name_len;
    size_t padding = (4u - (attributes->name_len & 3u)) & 3u;
    if (trailing > padding)
        out_attributes->remaining = (WineBridgeBytes){name + attributes->name_len + padding, trailing - padding};
    else if (trailing && trailing != padding)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return attributes->sd_len ? RUNTIME_STATUS_NOT_SUPPORTED : RUNTIME_STATUS_OK;
}

RuntimeStatus wire_utf16(WineBridgeBytes input, uint16_t **out_name, size_t *out_units)
{
    *out_name = NULL;
    *out_units = 0;
    if (input.size % sizeof(uint16_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!input.size)
        return RUNTIME_STATUS_OK;
    uint16_t *name = malloc(input.size);
    if (!name)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(name, input.data, input.size);
    *out_name = name;
    *out_units = input.size / sizeof(uint16_t);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus next_codepoint(const uint8_t **cursor, size_t *remaining, uint32_t *codepoint)
{
    enum {
        HIGH_SURROGATE = 0xd800,
        LOW_SURROGATE = 0xdc00,
        SURROGATE_END = 0xe000,
        SUPPLEMENTARY_START = 0x10000,
        SURROGATE_SHIFT = 10
    };
    uint16_t character;
    memcpy(&character, *cursor, sizeof(character));
    *cursor += sizeof(character);
    *remaining -= sizeof(character);
    *codepoint = character;
    if (character >= HIGH_SURROGATE && character < LOW_SURROGATE && *remaining) {
        uint16_t trail;
        memcpy(&trail, *cursor, sizeof(trail));
        if (trail >= LOW_SURROGATE && trail < SURROGATE_END) {
            *cursor += sizeof(trail);
            *remaining -= sizeof(trail);
            *codepoint = SUPPLEMENTARY_START + ((character - HIGH_SURROGATE) << SURROGATE_SHIFT) +
                         (trail - LOW_SURROGATE);
            return RUNTIME_STATUS_OK;
        }
    }
    return !character || (character >= HIGH_SURROGATE && character < SURROGATE_END) ?
           RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OK;
}

static size_t encode_utf8(char *output, uint32_t codepoint)
{
    enum { UTF8_PAYLOAD_MASK = 0x3f, UTF8_CONTINUATION = 0x80, UTF8_PAYLOAD_BITS = 6 };
    size_t length = codepoint < 0x80 ? 1 : codepoint < 0x800 ? 2 : codepoint < 0x10000 ? 3 : 4;
    for (size_t index = length; index > 1; --index) {
        output[index - 1] = (char)(UTF8_CONTINUATION | (codepoint & UTF8_PAYLOAD_MASK));
        codepoint >>= UTF8_PAYLOAD_BITS;
    }
    static const uint8_t prefixes[] = {0, 0, 0xc0, 0xe0, 0xf0};
    output[0] = (char)(prefixes[length] | codepoint);
    return length;
}

RuntimeStatus wire_utf8(WineBridgeBytes input, char **out_name)
{
    *out_name = NULL;
    if (input.size % sizeof(uint16_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!input.size)
        return RUNTIME_STATUS_OK;
    size_t units = input.size / sizeof(uint16_t);
    if (units > (SIZE_MAX - 1) / 3)
        return RUNTIME_STATUS_LIMIT_REACHED;
    char *name = malloc(units * 3 + 1);
    if (!name)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    const uint8_t *cursor = input.data;
    size_t remaining = input.size;
    size_t written = 0;
    while (remaining) {
        uint32_t codepoint;
        RuntimeStatus status = next_codepoint(&cursor, &remaining, &codepoint);
        if (status != RUNTIME_STATUS_OK) {
            free(name);
            return status;
        }
        written += encode_utf8(name + written, codepoint);
    }
    name[written] = 0;
    *out_name = name;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_timeout(int64_t ticks, bool absolute, uint64_t *out_nanoseconds)
{
    if (ticks == WIRE_INFINITE) {
        *out_nanoseconds = UINT64_MAX;
        return RUNTIME_STATUS_OK;
    }
    uint64_t remaining = 0;
    if (!absolute && ticks <= 0) {
        remaining = UINT64_C(0) - (uint64_t)ticks;
    } else if (ticks < 0) {
        struct timespec monotonic;
        if (clock_gettime(CLOCK_MONOTONIC, &monotonic))
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t now = (uint64_t)monotonic.tv_sec * WIRE_TICKS_PER_SECOND +
                       (uint64_t)monotonic.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
        uint64_t deadline = UINT64_C(0) - (uint64_t)ticks;
        remaining = deadline > now ? deadline - now : 0;
    } else if (ticks > 0) {
        struct timespec realtime;
        if (clock_gettime(CLOCK_REALTIME, &realtime))
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t now = ((uint64_t)realtime.tv_sec + WIRE_UNIX_EPOCH_OFFSET_SECONDS) * WIRE_TICKS_PER_SECOND +
                       (uint64_t)realtime.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
        remaining = (uint64_t)ticks > now ? (uint64_t)ticks - now : 0;
    }
    *out_nanoseconds = remaining > (UINT64_MAX - 1) / WIRE_NANOSECONDS_PER_TICK ? UINT64_MAX - 1 :
                       remaining * WIRE_NANOSECONDS_PER_TICK;
    return RUNTIME_STATUS_OK;
}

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

RuntimeStatus wire_deliver_iosb(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result)
{
    if (!registration->iosb)
        return RUNTIME_STATUS_OK;
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    void (*write_iosb)(void *, const AsyncOperation *, const AsyncResult *) = state ? state->delivery.write_iosb : NULL;
    void *context = state ? state->delivery_context : NULL;
    unlock_handles();
    if (!write_iosb)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    AsyncOperation operation = {.process_id = wire_pid(frame), .registration = *registration};
    write_iosb(context, &operation, &result);
    return RUNTIME_STATUS_OK;
}

static AsyncDeliveryOps wire_async_callbacks(RuntimeContext *runtime, uint32_t process_id, void **out_context)
{
    lock_handles();
    const WireProcess *state = wire_processes;
    while (state && (state->runtime != runtime || state->process_id != process_id))
        state = state->next;
    AsyncDeliveryOps callbacks = state ? state->delivery : (AsyncDeliveryOps){0};
    *out_context = state ? state->delivery_context : NULL;
    unlock_handles();
    return callbacks;
}

static WirePipeWrite *take_pipe_write(RuntimeContext *runtime, uint32_t process_id, AsyncOperationId id)
{
    WirePipeWrite *write = NULL;
    lock_handles();
    WireProcess *state = wire_processes;
    while (state && (state->runtime != runtime || state->process_id != process_id))
        state = state->next;
    if (state) {
        WirePipeWrite **slot = &state->pipe_writes;
        while (*slot && (*slot)->id != id)
            slot = &(*slot)->next;
        if (*slot) {
            write = *slot;
            *slot = write->next;
        }
    }
    unlock_handles();
    return write;
}

WirePipeWrite *wire_take_pipe_write(WireFrame *frame, AsyncOperationId id)
{
    return take_pipe_write(frame->connection->runtime, wire_pid(frame), id);
}

void wire_keep_pipe_write(WireFrame *frame, AsyncOperationId id, WirePipeWrite *write)
{
    RuntimeContext *runtime = frame->connection->runtime;
    uint32_t process_id = wire_pid(frame);
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    if (state) {
        write->id = id;
        write->next = state->pipe_writes;
        state->pipe_writes = write;
    }
    unlock_handles();
    if (!state) {
        free(write);
        return;
    }
    AsyncResult result;
    if (async_queue_get_result(async_io_runtime_queue(runtime), process_id, id, &result) == RUNTIME_STATUS_NOT_FOUND)
        free(take_pipe_write(runtime, process_id, id));
}

static void write_async_iosb(void *runtime, const AsyncOperation *operation, const AsyncResult *result)
{
    free(take_pipe_write(runtime, operation->process_id, operation->id));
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

RuntimeStatus wire_submit_async(WireFrame *frame, const AsyncRegistration *registration, AsyncSubmission *out)
{
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_async_iosb,
        .reset_event = reset_async_event,
        .signal_event = signal_async_event,
        .queue_user_apc = queue_async_user_apc,
        .wake_system_apc = wake_async_select
    };
    RuntimeContext *runtime = frame->connection->runtime;
    uint32_t process_id = wire_pid(frame);
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, process_id, &context);
    if ((registration->iosb && !callbacks.write_iosb) ||
        (registration->event && (!callbacks.reset_event || !callbacks.signal_event)) ||
        (registration->apc && !callbacks.queue_user_apc) ||
        !registration->thread_id || !registration->user)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return async_queue_register(async_io_runtime_queue(runtime), process_id, registration, &delivery, runtime, out);
}

WineBridgeNtStatus wire_status(RuntimeStatus status)
{
    return status == RUNTIME_STATUS_NOT_SUPPORTED ? WINE_BRIDGE_STATUS_NOT_IMPLEMENTED :
                                                   wine_bridge_runtime_to_ntstatus(status);
}

WineBridgeNtStatus wire_call(WireFrame *frame, bool direct, uint32_t opcode, const void *input, size_t input_size,
                             void *output, size_t output_capacity, size_t *out_size)
{
    ServerRequest request = {.opcode = opcode, .data = input, .size = input_size};
    ServerReply reply = {.data = output, .capacity = output_capacity};
    WineBridgeNtStatus status = direct ? wine_bridge_sync_call(frame->connection, &request, &reply) :
                                        wine_bridge_server_call(frame->connection, &request, &reply);
    if (out_size)
        *out_size = reply.size;
    else if (status == WINE_BRIDGE_STATUS_SUCCESS && reply.size != output_capacity)
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    return status == WINE_BRIDGE_STATUS_NOT_SUPPORTED || status == WINE_BRIDGE_STATUS_INVALID_SYSTEM_SERVICE ?
           WINE_BRIDGE_STATUS_NOT_IMPLEMENTED : status;
}

static const void *collect_segments(const WineBridgeBytes *segments, size_t count, size_t total, void *local,
                                    void **allocation)
{
    if (!total)
        return NULL;
    for (size_t index = 0; index < count; ++index)
        if (segments[index].size == total)
            return segments[index].data;
    uint8_t *joined = total <= WIRE_INLINE_DATA_SIZE ? local : (*allocation = malloc(total));
    if (!joined)
        return NULL;
    size_t offset = 0;
    for (size_t index = 0; index < count; ++index) {
        if (segments[index].size)
            memcpy(joined + offset, segments[index].data, segments[index].size);
        offset += segments[index].size;
    }
    return joined;
}

static WineBridgeNtStatus dispatch_wire(WineBridgeConnection *connection, const WineBridgeRequestHeader *header,
                                        WineBridgeBytes fixed, const WineBridgeBytes *segments, size_t segment_count,
                                        WineBridgeProtocolReply *reply, void *context)
{
    (void)context;
    if (header->opcode >= sizeof(wire_layouts) / sizeof(*wire_layouts) || !wire_layouts[header->opcode].dispatch)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    const WireLayout *layout = &wire_layouts[header->opcode];
    size_t fixed_reply_size = layout->reply_size - sizeof(WineBridgeReplyHeader);
    if (fixed.size != layout->request_size - sizeof(WineBridgeRequestHeader))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (reply->fixed_capacity < fixed_reply_size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;

    unsigned char local[WIRE_INLINE_DATA_SIZE];
    void *allocation = NULL;
    const void *data = collect_segments(segments, segment_count, header->request_size, local, &allocation);
    if (header->request_size && !data)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    WireFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.connection = connection;
    frame.header = header;
    frame.data = (WineBridgeBytes){data, header->request_size};
    frame.reply = reply;
    if (fixed.size)
        memcpy((unsigned char *)&frame.input + sizeof(*header), fixed.data, fixed.size);
    expire_mapping_fd(&frame);
    WineBridgeNtStatus status = layout->dispatch(&frame);
    if (fixed_reply_size)
        memcpy(reply->fixed, (const unsigned char *)&frame.output + sizeof(WineBridgeReplyHeader), fixed_reply_size);
    free(allocation);
    return status;
}

const WineBridgeProtocolCodec wine_bridge_protocol_963 = {.dispatch = dispatch_wire};
