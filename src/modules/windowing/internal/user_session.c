#include "user_session_internal.h"

enum {
    SESSION_CAPACITY = 0x200000,
    USER_ALIGNMENT = 8
};

typedef struct SessionBlock {
    uint64_t size;
} SessionBlock;

_Static_assert(sizeof(UserEntry) == 32 && offsetof(UserEntry, identity) == 24, "USER entry");
_Static_assert(offsetof(SharedObject, data) == 16, "shared object header");

_Static_assert(offsetof(SharedClass, extra) == 576 && offsetof(SharedWindow, extra) == 80 &&
               offsetof(SharedWindow, procedure) == 72, "shared class and window");

static const uint16_t session_name[] = u"\\KernelObjects\\__wine_session";
static const size_t session_name_units = sizeof(session_name) / sizeof(*session_name) - 1;

bool windowing_is_session_name(const uint16_t *name, size_t units, bool case_insensitive)
{
    return units == session_name_units &&
        (case_insensitive ? windowing_user_names_equal(name, session_name, units) :
                            !memcmp(name, session_name, units * sizeof(*name)));
}

RuntimeStatus windowing_user_ensure_session_locked(WindowingState *state)
{
    if (state->session)
        return RUNTIME_STATUS_OK;
    WindowingSession *session = calloc(1, sizeof(*session));
    if (!session)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    MemoryMappingCreate create = {
        .size = SESSION_CAPACITY, .descriptor = -1, .flags = MEMORY_SEC_COMMIT,
        .descriptor_access = MEMORY_MAPPING_READ_DATA | MEMORY_MAPPING_WRITE_DATA,
        .name = {session_name, session_name_units}
    };
    RuntimeStatus status = memory_mapping_create(state->context, &create, &session->mapping);
    if (status == RUNTIME_STATUS_OK) {
        void *data;
        status = memory_mapping_server_view(session->mapping, &data);
        if (status == RUNTIME_STATUS_OK) {
            session->data = data;
            session->used = USER_HANDLE_COUNT * sizeof(UserEntry);
            state->session = session;
            return RUNTIME_STATUS_OK;
        }
    }
    memory_mapping_release(session->mapping);
    free(session);
    return status;
}

RuntimeStatus windowing_ensure_session(RuntimeContext *context)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        status = windowing_user_ensure_session_locked(state);
        windowing_unlock_state(state);
    }
    return status;
}

void windowing_destroy_session(WindowingState *state)
{
    windowing_user_destroy_atoms_locked(state);
    if (!state->session)
        return;
    memory_mapping_release(state->session->mapping);
    free(state->session);
}

SharedObject *windowing_user_session_object_locked(WindowingSession *session, WindowingDesktopLocator locator)
{
    return (SharedObject *)(session->data + locator.offset);
}

void windowing_user_begin_update_locked(SharedObject *object)
{
    atomic_fetch_add_explicit(&object->sequence, 1, memory_order_acq_rel);
}

void windowing_user_end_update_locked(SharedObject *object)
{
    atomic_fetch_add_explicit(&object->sequence, 1, memory_order_release);
}

static uint64_t *block_next(WindowingSession *session, uint64_t offset)
{
    return (uint64_t *)(session->data + offset + sizeof(SessionBlock) + sizeof(SharedObject));
}

RuntimeStatus windowing_user_allocate_object_locked(WindowingState *state, size_t payload,
                                                   WindowingDesktopLocator *locator, SharedObject **out_object)
{
    RuntimeStatus status = windowing_user_ensure_session_locked(state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingSession *session = state->session;
    size_t minimum = offsetof(SharedClass, extra);
    if (payload < minimum)
        payload = minimum;
    uint64_t size = (sizeof(SessionBlock) + sizeof(SharedObject) + payload + USER_ALIGNMENT - 1) &
                    ~(uint64_t)(USER_ALIGNMENT - 1);
    uint64_t *link = &session->free_block;
    SessionBlock *block = NULL;
    while (*link) {
        block = (SessionBlock *)(session->data + *link);
        if (block->size >= size)
            break;
        link = block_next(session, *link);
    }
    uint64_t offset = *link;
    if (offset) {
        *link = *block_next(session, offset);
    } else {
        if (size > SESSION_CAPACITY - session->used)
            return RUNTIME_STATUS_LIMIT_REACHED;
        offset = session->used;
        session->used += size;
        block = (SessionBlock *)(session->data + offset);
        block->size = size;
    }
    *locator = (WindowingDesktopLocator){++session->next_id, offset + sizeof(SessionBlock)};
    SharedObject *object = windowing_user_session_object_locked(session, *locator);
    windowing_user_begin_update_locked(object);
    object->id = locator->id;
    memset(object->data, 0, (size_t)block->size - sizeof(SessionBlock) - sizeof(SharedObject));
    *out_object = object;
    return RUNTIME_STATUS_OK;
}

void windowing_release_session_object(WindowingState *state, WindowingDesktopLocator *locator)
{
    if (!locator->offset)
        return;
    WindowingSession *session = state->session;
    SharedObject *object = windowing_user_session_object_locked(session, *locator);
    windowing_user_begin_update_locked(object);
    object->id = 0;
    uint64_t offset = locator->offset - sizeof(SessionBlock);
    *block_next(session, offset) = session->free_block;
    session->free_block = offset;
    windowing_user_end_update_locked(object);
    *locator = (WindowingDesktopLocator){0};
}
