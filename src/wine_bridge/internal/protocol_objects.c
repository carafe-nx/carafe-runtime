#include "protocol_objects_internal.h"

enum {
    WIRE_MODIFY_STATE = 2,
    WIRE_QUERY_STATE = 1,
};

WineBridgeNtStatus wine_wire_objects(WireFrame *frame)
{
    if (frame->header->opcode == WIRE_CREATE_DIRECTORY || frame->header->opcode == WIRE_OPEN_DIRECTORY)
        return wire_object_object_directory(frame);
    if (frame->header->opcode == WIRE_GET_DIRECTORY_ENTRIES)
        return wire_list_object_directory(frame);
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_ALLOCATE_LOCALLY_UNIQUE_ID:
        return wire_object_allocate_locally_unique_id(frame);
    case WIRE_OPEN_TOKEN:
        return wire_object_open_token(frame);
    case WIRE_GET_TOKEN_SID:
        return wire_object_local_user_token_sid(frame);
    case WIRE_GET_OBJECT_INFO:
        return wire_object_thread_handle_info(frame);
    case WIRE_DUPLICATE_HANDLE:
        return wire_object_duplicate_wire_handle(frame);
    case WIRE_COMPARE_OBJECTS:
        return wire_object_compare_wire_objects(frame);
    case WIRE_NEW_THREAD:
        return wire_object_new_thread(frame);
    case WIRE_INIT_THREAD:
        return wire_object_init_thread(frame);
    case WIRE_SET_THREAD_INFO:
        return wire_object_set_thread_info(frame);
    case WIRE_SELECT:
        return wire_object_select_wait(frame);
    case WIRE_CREATE_EVENT: {
        const WireCreateEventRequest *input = &frame->input.create_event;
        SynchronizationCreateRequest request = {.initial.event = {input->manual_reset != 0, input->initial_state != 0}};
        return wire_object_create_waitable(frame, opcode, input->access, request, &frame->output.create_event.handle);
    }
    case WIRE_CREATE_KEYED_EVENT:
        return wire_object_create_waitable(frame, opcode, frame->input.create_keyed_event.access, (SynchronizationCreateRequest){0},
                               &frame->output.create_keyed_event.handle);
    case WIRE_CREATE_MUTEX: {
        SynchronizationCreateRequest request = {0};
        if (frame->input.create_mutex.owned) {
            RuntimeStatus status = wire_object_current_sync_thread(frame, &request.initial.mutex.initial_owner);
            if (status != RUNTIME_STATUS_OK)
                return wire_status(status);
        }
        return wire_object_create_waitable(frame, opcode, frame->input.create_mutex.access, request, &frame->output.create_mutex.handle);
    }
    case WIRE_CREATE_SEMAPHORE: {
        const WireCreateSemaphoreRequest *input = &frame->input.create_semaphore;
        SynchronizationCreateRequest request = {.initial.semaphore = {input->initial, input->max}};
        return wire_object_create_waitable(frame, opcode, input->access, request, &frame->output.create_semaphore.handle);
    }
    case WIRE_CREATE_TIMER: {
        const WireCreateTimerRequest *input = &frame->input.create_timer;
        SynchronizationCreateRequest request = {.initial.timer = {input->manual != 0}};
        return wire_object_create_waitable(frame, opcode, input->access, request, &frame->output.create_timer.handle);
    }
    case WIRE_OPEN_EVENT:
        return wire_object_open_waitable(frame, opcode, frame->input.open_event.access, frame->input.open_event.attributes,
                             frame->input.open_event.rootdir, &frame->output.open_event.handle);
    case WIRE_OPEN_KEYED_EVENT:
        return wire_object_open_waitable(frame, opcode, frame->input.open_keyed_event.access, frame->input.open_keyed_event.attributes,
                             frame->input.open_keyed_event.rootdir, &frame->output.open_keyed_event.handle);
    case WIRE_OPEN_MUTEX:
        return wire_object_open_waitable(frame, opcode, frame->input.open_mutex.access, frame->input.open_mutex.attributes,
                             frame->input.open_mutex.rootdir, &frame->output.open_mutex.handle);
    case WIRE_OPEN_SEMAPHORE:
        return wire_object_open_waitable(frame, opcode, frame->input.open_semaphore.access, frame->input.open_semaphore.attributes,
                             frame->input.open_semaphore.rootdir, &frame->output.open_semaphore.handle);
    case WIRE_OPEN_TIMER:
        return wire_object_open_waitable(frame, opcode, frame->input.open_timer.access, frame->input.open_timer.attributes,
                             frame->input.open_timer.rootdir, &frame->output.open_timer.handle);
    case WIRE_CREATE_KEY:
    case WIRE_OPEN_KEY:
    case WIRE_DELETE_KEY:
    case WIRE_SET_KEY_VALUE:
    case WIRE_GET_KEY_VALUE:
    case WIRE_ENUM_KEY:
    case WIRE_ENUM_KEY_VALUE:
    case WIRE_DELETE_KEY_VALUE:
        return wire_object_registry_request(frame);
    default:
        break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_CLOSE_HANDLE:
        return wire_object_close_wire_handle(frame, frame->input.close_handle.handle);
    case WIRE_GET_NEXT_THREAD:
        return wire_object_get_next_thread(frame);
    case WIRE_LIST_PROCESSES:
        return wire_object_list_processes(frame);
    case WIRE_SET_HANDLE_INFO: {
        const WireSetHandleInfoRequest *request = &frame->set_handle_info;
        return wire_status(wire_handle_flags(frame, request->handle, request->flags, request->mask,
                                             &frame->handle_info_output.old_flags));
    }
    case WIRE_OPEN_PROCESS:
    case WIRE_OPEN_THREAD:
        return wire_object_open_process_object(frame, opcode == WIRE_OPEN_THREAD);
    case WIRE_GET_PROCESS_INFO:
    case WIRE_GET_PROCESS_DEBUG_INFO:
    case WIRE_TERMINATE_PROCESS:
        return wire_object_process_operation(frame, opcode);
    case WIRE_GET_THREAD_INFO:
        return wire_object_thread_operation(frame, opcode, frame->input.get_thread_info.handle);
    case WIRE_TERMINATE_THREAD:
        return wire_object_thread_operation(frame, opcode, frame->input.terminate_thread.handle);
    case WIRE_SUSPEND_THREAD:
        return wire_object_thread_operation(frame, opcode, frame->input.suspend_thread.handle);
    case WIRE_RESUME_THREAD:
        return wire_object_thread_operation(frame, opcode, frame->input.resume_thread.handle);
    case WIRE_EVENT_OP:
        return wire_object_operate_waitable(frame, frame->input.event_op.handle, WIRE_MODIFY_STATE, wire_object_run_event);
    case WIRE_QUERY_EVENT:
        return wire_object_operate_waitable(frame, frame->input.query_event.handle, WIRE_QUERY_STATE, wire_object_run_event);
    case WIRE_RELEASE_MUTEX:
        return wire_object_operate_waitable(frame, frame->input.release_mutex.handle, 0, wire_object_run_mutex);
    case WIRE_QUERY_MUTEX:
        return wire_object_operate_waitable(frame, frame->input.query_mutex.handle, WIRE_QUERY_STATE, wire_object_run_mutex);
    case WIRE_RELEASE_SEMAPHORE:
        return wire_object_operate_waitable(frame, frame->input.release_semaphore.handle, WIRE_MODIFY_STATE, wire_object_run_semaphore);
    case WIRE_QUERY_SEMAPHORE:
        return wire_object_operate_waitable(frame, frame->input.query_semaphore.handle, WIRE_QUERY_STATE, wire_object_run_semaphore);
    case WIRE_SET_TIMER:
        return wire_object_operate_waitable(frame, frame->input.set_timer.handle, WIRE_MODIFY_STATE, wire_object_run_timer);
    case WIRE_CANCEL_TIMER:
        return wire_object_operate_waitable(frame, frame->input.cancel_timer.handle, WIRE_MODIFY_STATE, wire_object_run_timer);
    case WIRE_GET_TIMER_INFO:
        return wire_object_operate_waitable(frame, frame->input.get_timer_info.handle, WIRE_QUERY_STATE, wire_object_run_timer);
    default:
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
