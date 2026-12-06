#include <stdlib.h>
#include "../protocol_internal.h"

#include "frontend_abi_internal.h"

extern RuntimeStatus wine_bridge_protocol_inherit_handles(GuestProcess *parent, GuestProcess *child,
                                                         const uint32_t *cookies, size_t count)
    __attribute__((weak));
extern void horizon_trace(const char *format, ...);

static RuntimeStatus bind_child_process(WineBridgeConnection *parent, uint32_t child_id, GuestProcess *child)
{
    RuntimeStatus status = wine_frontend_bind_child_registry(parent->runtime, child);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return processes_guest_process_id(child) == child_id ?
        wine_frontend_bind_guest_io(parent->runtime, child) : RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus inherit_child_handles(WineBridgeConnection *parent, GuestProcess *child,
                                           const uint32_t *cookies, size_t count)
{
    if (!wine_bridge_protocol_inherit_handles)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return wine_bridge_protocol_inherit_handles(parent->process, child, cookies, count);
}

static RuntimeStatus connect_child(WineBridgeConnection *parent, WineChildLaunch *child,
                                   ULONG process_flags, const obj_handle_t *cookies, size_t count,
                                   ACCESS_MASK thread_access, GuestObjectHandle *thread)
{
    GuestProcess *process;
    ServerObject *reference;
    const uint32_t child_id = child->client.process_id;
    RuntimeStatus status = processes_guest_process_reference(parent->runtime, child_id, GUEST_CURRENT_PROCESS_HANDLE,
                                                              &process, &reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = bind_child_process(parent, child_id, process);
    if (status == RUNTIME_STATUS_OK && (process_flags & GUEST_PROCESS_INHERIT_HANDLES))
        status = inherit_child_handles(parent, process, cookies, count);
    server_object_release(reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const GuestThreadCreateInfo creation = {.access = thread_access, .suspended = true};
    status = processes_guest_thread_create(parent->runtime, processes_guest_process_id(parent->process), child_id,
                                           &creation, thread);
    child->client.thread_id = thread->id;
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_connect(parent->runtime, child_id, GUEST_CURRENT_PROCESS_HANDLE, thread->id,
                                     &child->connection);
    return status;
}

NTSTATUS wine_nx_runtime_spawn_guest_child(const char *unix_path, const UNICODE_STRING *name, USHORT machine,
                                          RTL_USER_PROCESS_PARAMETERS *parameters, ACCESS_MASK process_access,
                                          ACCESS_MASK thread_access, ULONG process_flags, ULONG thread_flags,
                                          const obj_handle_t *cookies, size_t count, HANDLE *process_out,
                                          HANDLE *thread_out, ULONG *pid_out, ULONG *tid_out)
{
    WineBridgeConnection *parent = wine_bridge_current_connection();
    if (!parent || !unix_path || !name || !parameters || !process_out || !thread_out || !pid_out || !tid_out ||
        (count && !cookies))
        return STATUS_INVALID_PARAMETER;
    if ((machine != GUEST_MACHINE_X86 && machine != GUEST_MACHINE_X64 && machine != GUEST_MACHINE_ARM64EC) ||
        (thread_flags & ~THREAD_CREATE_FLAGS_CREATE_SUSPENDED) || !wine_nx_fex_active)
        return STATUS_NOT_SUPPORTED;
    GuestMachine actual_machine;
    GuestExecutionMode mode;
    NTSTATUS status = wine_frontend_read_guest_machine(unix_path, &actual_machine, &mode);
    if (status)
        return status;
    if (mode == GUEST_EXECUTION_NATIVE_ARM64)
        return STATUS_NOT_SUPPORTED;
    if ((machine == GUEST_MACHINE_X86) != (mode == GUEST_EXECUTION_WOW64_X86))
        return STATUS_IMAGE_MACHINE_TYPE_MISMATCH;
    if (mode == GUEST_EXECUTION_WOW64_X86) {
        status = wine_frontend_ensure_child_wow64(parent);
        if (status)
            return status;
    }
    WineChildLaunch *child = calloc(1, sizeof(*child));
    if (!child)
        return STATUS_NO_MEMORY;
    RuntimeContext *runtime = parent->runtime;
    WireFrame frame = {.connection = parent};
    const uint32_t parent_id = wire_pid(&frame);
    const ULONG_PTR wow_limit = mode == GUEST_EXECUTION_WOW64_X86 ? WOW64_USER_ADDRESS_END : 0;
    const GuestProcessCreateInfo creation = {.image_machine = actual_machine, .access = process_access,
                                             .image_name = name->Buffer, .image_name_bytes = name->Length,
                                             .wow64_address_limit = wow_limit ? wow_limit + 1 : 0};
    GuestObjectHandle process, thread = {0};
    RuntimeStatus result = processes_guest_process_create(runtime, parent_id, &creation, &process);
    if (result != RUNTIME_STATUS_OK) {
        free(child);
        return (NTSTATUS)wine_bridge_runtime_to_ntstatus(result);
    }
    *child = (WineChildLaunch){.runtime = runtime, .client.process_id = process.id, .mode = mode,
        .machine = mode == GUEST_EXECUTION_ARM64EC_X64 ? GUEST_MACHINE_X64 : actual_machine, .wow_limit = wow_limit};
    result = connect_child(parent, child, process_flags, cookies, count, thread_access, &thread);
    status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(result);
    if (!status)
        status = wine_frontend_prepare_child_bootstrap(child, unix_path, name, parameters,
                                         (process_flags & GUEST_PROCESS_INHERIT_HANDLES) != 0);
    uint32_t process_cookie = 0, thread_cookie = 0;
    if (!status)
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(wire_publish(&frame, (WireHandle){
            .kind = WIRE_HANDLE_PROCESS, .native = process.handle, .identity = process.id}, false, &process_cookie));
    if (!status)
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(wire_publish(&frame, (WireHandle){
            .kind = WIRE_HANDLE_THREAD, .native = thread.handle, .identity = thread.id}, false, &thread_cookie));
    bool armed = false;
    if (!status) {
        result = processes_guest_process_arm(runtime, process.id);
        armed = result == RUNTIME_STATUS_OK;
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(result);
    }
    if (!status) {
        status = wine_frontend_start_child_thread(child);
        if (!status)
            child = NULL;
    }
    if (!status && !(thread_flags & THREAD_CREATE_FLAGS_CREATE_SUSPENDED)) {
        uint32_t previous;
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(processes_guest_thread_resume(runtime, thread.id, &previous));
    }
    if (status) {
        horizon_trace("[CHILD] prepare startup: %08x", (unsigned int)status);
        if (child)
            wine_frontend_release_child_thread(child, (ULONG)status, armed);
        else
            wine_frontend_check_child_cleanup(processes_guest_thread_terminate(runtime, thread.id, (ULONG)status));
        WireHandle removed;
        if (thread_cookie)
            wine_frontend_check_child_cleanup(wire_remove(&frame, thread_cookie, WIRE_HANDLE_THREAD, &removed));
        if (process_cookie)
            wine_frontend_check_child_cleanup(wire_remove(&frame, process_cookie, WIRE_HANDLE_PROCESS, &removed));
        if (thread.handle)
            wine_frontend_check_child_cleanup(processes_handle_close(runtime, parent_id, thread.handle));
        wine_frontend_check_child_cleanup(processes_handle_close(runtime, parent_id, process.handle));
        return status;
    }
    *process_out = wine_server_ptr_handle(process_cookie);
    *thread_out = wine_server_ptr_handle(thread_cookie);
    *pid_out = process.id;
    *tid_out = thread.id;
    return STATUS_SUCCESS;
}
