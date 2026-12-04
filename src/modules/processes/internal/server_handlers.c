#include "processes_internal.h"

#include <limits.h>
#include <string.h>

typedef union ProcessServerInput {
    GuestProcessCreateInfo process_create;
    GuestThreadCreateRequest thread_create;
    GuestOpenRequest open;
    GuestThreadHandleRequest thread;
    GuestTerminateRequest terminate;
    GuestHandleDuplicate duplicate;
    ServerHandle handle;
} ProcessServerInput;

typedef union ProcessServerOutput {
    GuestObjectHandle created;
    GuestProcessRecord process;
    GuestThreadRecord thread;
    GuestProcessEnvironment environment;
    GuestSystemInfo system;
    ServerHandle handle;
    uint32_t previous;
} ProcessServerOutput;

typedef struct ProcessServerOperation {
    uint32_t opcode;
    size_t input_size;
    size_t output_size;
} ProcessServerOperation;

static const ProcessServerOperation operations[] = {
    {PROCESSES_CREATE_THREAD, sizeof(GuestThreadCreateRequest), sizeof(GuestObjectHandle)},
    {PROCESSES_TERMINATE_THREAD, sizeof(GuestTerminateRequest), 0},
    {PROCESSES_QUERY_THREAD, sizeof(GuestThreadHandleRequest), sizeof(GuestThreadRecord)},
    {PROCESSES_SUSPEND_THREAD, sizeof(GuestThreadHandleRequest), sizeof(uint32_t)},
    {PROCESSES_RESUME_THREAD, sizeof(GuestThreadHandleRequest), sizeof(uint32_t)},
    {PROCESSES_DUPLICATE_HANDLE, sizeof(GuestHandleDuplicate), sizeof(ServerHandle)},
    {PROCESSES_OPEN_PROCESS, sizeof(GuestOpenRequest), sizeof(ServerHandle)},
    {PROCESSES_OPEN_THREAD, sizeof(GuestOpenRequest), sizeof(ServerHandle)},
    {PROCESSES_CREATE_PROCESS, sizeof(GuestProcessCreateInfo), sizeof(GuestObjectHandle)},
    {PROCESSES_QUERY_PROCESS, sizeof(ServerHandle), sizeof(GuestProcessRecord)},
    {PROCESSES_TERMINATE_PROCESS, sizeof(GuestTerminateRequest), 0},
    {PROCESSES_QUERY_ENVIRONMENT, sizeof(ServerHandle), sizeof(GuestProcessEnvironment)},
    {PROCESSES_QUERY_SYSTEM, sizeof(ServerHandle), sizeof(GuestSystemInfo)}
};

static const ProcessServerOperation *find_operation(uint32_t opcode)
{
    for (size_t index = 0; index < sizeof(operations) / sizeof(operations[0]); ++index) {
        if (operations[index].opcode == opcode) {
            return &operations[index];
        }
    }
    return NULL;
}

static RuntimeStatus query_process_information(RuntimeContext *runtime, uint32_t caller_id, uint32_t opcode,
                                               ServerHandle handle, ProcessServerOutput *out)
{
    GuestProcessRecord process;
    RuntimeStatus status = processes_guest_process_query(runtime, caller_id, handle, &process);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (opcode == PROCESSES_QUERY_PROCESS) {
        out->process = process;
    } else if (opcode == PROCESSES_QUERY_ENVIRONMENT) {
        out->environment = process.environment;
    } else {
        out->system = (GuestSystemInfo){
            .image_machine = process.image_machine,
            .native_machine = GUEST_MACHINE_ARM64,
            .execution_mode = process.execution_mode,
            .guest_pointer_bits = CHAR_BIT * (process.execution_mode == GUEST_EXECUTION_WOW64_X86 ?
                                            sizeof(uint32_t) : sizeof(uint64_t)),
            .wow64_address_limit = process.wow64_address_limit
        };
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus invoke(RuntimeContext *runtime, uint32_t caller_id, uint32_t opcode,
                            const ProcessServerInput *in, ProcessServerOutput *out)
{
    switch (opcode) {
    case PROCESSES_CREATE_THREAD:
        return processes_thread_create_for_handle(runtime, caller_id, &in->thread_create, &out->created);
    case PROCESSES_TERMINATE_THREAD: {
        GuestThreadHandleRequest thread = {
            .handle = in->terminate.handle,
            .calling_thread_id = in->terminate.calling_thread_id
        };
        return processes_thread_operation_for_handle(runtime, caller_id, opcode, &thread,
                                                     in->terminate.exit_code, NULL);
    }
    case PROCESSES_QUERY_THREAD:
        return processes_thread_query_for_handle(runtime, caller_id, &in->thread, &out->thread);
    case PROCESSES_SUSPEND_THREAD:
    case PROCESSES_RESUME_THREAD:
        return processes_thread_operation_for_handle(runtime, caller_id, opcode, &in->thread, 0, &out->previous);
    case PROCESSES_DUPLICATE_HANDLE:
        return processes_handle_duplicate(runtime, caller_id, &in->duplicate, &out->handle);
    case PROCESSES_OPEN_PROCESS:
        return processes_guest_process_open(runtime, caller_id, in->open.id, in->open.access, &out->handle);
    case PROCESSES_OPEN_THREAD:
        return processes_guest_thread_open(runtime, caller_id, in->open.id, in->open.access, &out->handle);
    case PROCESSES_CREATE_PROCESS:
        return processes_guest_process_create(runtime, caller_id, &in->process_create, &out->created);
    case PROCESSES_QUERY_PROCESS:
    case PROCESSES_QUERY_ENVIRONMENT:
    case PROCESSES_QUERY_SYSTEM:
        return query_process_information(runtime, caller_id, opcode, in->handle, out);
    case PROCESSES_TERMINATE_PROCESS:
        return processes_guest_process_terminate_handle(runtime, caller_id, in->terminate.handle, in->terminate.exit_code);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus handle_request(RuntimeContext *runtime, GuestProcess *process,
                                    const ServerRequest *request, ServerReply *reply)
{
    reply->size = 0;
    const ProcessServerOperation *operation = find_operation(request->opcode);
    if (!operation || operation->input_size != request->size || !request->data) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if ((!process && request->opcode != PROCESSES_CREATE_PROCESS) || (process && process->runtime != runtime)) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    if (operation->output_size && (!reply->data || reply->capacity < operation->output_size)) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    ProcessServerInput input = {0};
    ProcessServerOutput output = {0};
    memcpy(&input, request->data, request->size);
    RuntimeStatus status = invoke(runtime, processes_guest_process_id(process), request->opcode, &input, &output);
    if (status == RUNTIME_STATUS_OK && operation->output_size) {
        memcpy(reply->data, &output, operation->output_size);
        reply->size = operation->output_size;
    }
    return status;
}

RuntimeStatus processes_register_server(ServerBus *bus)
{
    for (size_t index = 0; index < sizeof(operations) / sizeof(operations[0]); ++index) {
        RuntimeStatus status = server_bus_register_handler(bus, operations[index].opcode, handle_request);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}
