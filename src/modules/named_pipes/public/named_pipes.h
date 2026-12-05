#ifndef CARAFE_NAMED_PIPES_H
#define CARAFE_NAMED_PIPES_H

#include "async_io.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMED_PIPE_STATUS_INVALID_HANDLE UINT32_C(0xc0000008)
#define NAMED_PIPE_STATUS_INVALID_PARAMETER UINT32_C(0xc000000d)
#define NAMED_PIPE_STATUS_NO_MEMORY UINT32_C(0xc0000017)
#define NAMED_PIPE_STATUS_ACCESS_DENIED UINT32_C(0xc0000022)
#define NAMED_PIPE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define NAMED_PIPE_STATUS_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define NAMED_PIPE_STATUS_INSTANCE_NOT_AVAILABLE UINT32_C(0xc00000ab)
#define NAMED_PIPE_STATUS_PIPE_NOT_AVAILABLE UINT32_C(0xc00000ac)
#define NAMED_PIPE_STATUS_INVALID_PIPE_STATE UINT32_C(0xc00000ad)
#define NAMED_PIPE_STATUS_PIPE_DISCONNECTED UINT32_C(0xc00000b0)
#define NAMED_PIPE_STATUS_PIPE_CLOSING UINT32_C(0xc00000b1)
#define NAMED_PIPE_STATUS_PIPE_CONNECTED UINT32_C(0xc00000b2)
#define NAMED_PIPE_STATUS_PIPE_LISTENING UINT32_C(0xc00000b3)
#define NAMED_PIPE_STATUS_IO_TIMEOUT UINT32_C(0xc00000b5)
#define NAMED_PIPE_STATUS_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define NAMED_PIPE_STATUS_PIPE_BROKEN UINT32_C(0xc000014b)

enum {
    NAMED_PIPE_OPCODE_IOCTL = 138,
    NAMED_PIPE_OPCODE_CREATE = 140,
    NAMED_PIPE_OPCODE_SET_INFO = 141,
    NAMED_PIPE_FSCTL_DISCONNECT = 0x00110004,
    NAMED_PIPE_FSCTL_LISTEN = 0x00110008,
    NAMED_PIPE_FSCTL_PEEK = 0x0011400c,
    NAMED_PIPE_FSCTL_WAIT = 0x00110018,
    NAMED_PIPE_DEFAULT_CAPACITY = 64 * 1024,
    NAMED_PIPE_MAX_CAPACITY = 1024 * 1024,
    NAMED_PIPE_MAX_INSTANCES = 255,
    NAMED_PIPE_READ_ACCESS = 1u << 0,
    NAMED_PIPE_WRITE_ACCESS = 1u << 1
};

typedef enum NamedPipeState {
    NAMED_PIPE_DISCONNECTED = 1,
    NAMED_PIPE_LISTENING = 2,
    NAMED_PIPE_CONNECTED = 3,
    NAMED_PIPE_CLOSING = 4
} NamedPipeState;

typedef struct NamedPipeName {
    const uint16_t *characters;
    size_t length;
} NamedPipeName;

typedef struct NamedPipeCreateRequest {
    NamedPipeName name;
    uint32_t server_access;
    uint32_t maximum_instances;
    uint32_t inbound_capacity;
    uint32_t outbound_capacity;
    bool message_type;
    bool message_read;
    bool overlapped;
} NamedPipeCreateRequest;

typedef struct NamedPipeOpenRequest {
    NamedPipeName name;
    uint32_t access;
    bool overlapped;
} NamedPipeOpenRequest;

typedef struct NamedPipeSetInfoRequest {
    ServerHandle handle;
    bool message_read;
} NamedPipeSetInfoRequest;

typedef struct NamedPipeOpenReply {
    AsyncNtStatus status;
    ServerHandle handle;
} NamedPipeOpenReply;

typedef struct NamedPipePeek {
    NamedPipeState state;
    uint32_t bytes_available;
    uint32_t message_count;
    uint32_t message_length;
} NamedPipePeek;

typedef struct NamedPipeIoctlRequest {
    uint32_t code;
    AsyncRegistration registration;
    NamedPipeName name;
    uint64_t timeout_nanoseconds;
    void *buffer;
    size_t capacity;
} NamedPipeIoctlRequest;

typedef struct NamedPipeIoctlReply {
    AsyncSubmission submission;
    NamedPipePeek peek;
} NamedPipeIoctlReply;

extern const RuntimeModule named_pipes_module;

/* Calls require an initialized runtime and must quiesce before runtime shutdown.
 * Binds a live process to the same PID already registered with async_io.
 * The owner quiesces that process's I/O before notifying runtime exit. */
RuntimeStatus named_pipes_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id);

/* Names are counted UTF-16, with a NamedPipe NT or DOS prefix or a relative tail.
 * ASCII is matched case-insensitively. Create copies the name and uses default quotas for zero sizes.
 * On success the caller owns the returned PID-scoped endpoint handle. */
NamedPipeOpenReply named_pipes_create(RuntimeContext *context, GuestProcess *process,
                                      const NamedPipeCreateRequest *request);
NamedPipeOpenReply named_pipes_open(RuntimeContext *context, GuestProcess *process,
                                    const NamedPipeOpenRequest *request);

/* Releases the handle, aborts its pending I/O and wakes its peer. */
RuntimeStatus named_pipes_close(RuntimeContext *context, GuestProcess *process, ServerHandle handle);
/* Duplicate an endpoint into another process without disconnecting it on source close. */
RuntimeStatus named_pipes_inherit(RuntimeContext *context, GuestProcess *source, ServerHandle source_handle,
                                  GuestProcess *destination, ServerHandle *out_handle);
AsyncNtStatus named_pipes_set_info(RuntimeContext *context, GuestProcess *process,
                                  const NamedPipeSetInfoRequest *request);

/* Transfers through the PID-scoped pipe endpoint with no host descriptor to own.
 * Buffers are borrowed. Byte I/O can be partial. A message write is atomic within quota.
 * PENDING means would block and transfers no bytes. Register overlapped operations via async_io. */
AsyncResult named_pipes_read(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                              void *buffer, size_t size);
AsyncResult named_pipes_write(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                               const void *buffer, size_t size);

/* Retries a claimed pipe APC using the original translated buffer, then reports its result.
 * The caller supplies and retains the cumulative byte count, including any initial transfer.
 * Short byte writes rearm until the whole request transfers or fails. */
RuntimeStatus named_pipes_retry(RuntimeContext *context, GuestProcess *process, const AsyncOperation *operation,
                                void *buffer, size_t size, size_t *transferred, AsyncResult *out_result);

/* Pipe provider for the generic REQ_ioctl route. LISTEN uses the bound async delivery.
 * PEEK copies at most capacity bytes without consumption and reports copied bytes in information.
 * WAIT takes a name and a relative timeout, with UINT64_MAX meaning infinite. It reserves no instance. */
RuntimeStatus named_pipes_ioctl(RuntimeContext *context, GuestProcess *process,
                                const NamedPipeIoctlRequest *request, NamedPipeIoctlReply *out_reply);

#ifdef __cplusplus
}
#endif

#endif
