#ifndef CARAFE_WINE_PROTOCOL_INTERNAL_H
#define CARAFE_WINE_PROTOCOL_INTERNAL_H

#include "protocol_963_layout.h"
#include "wine_bridge_internal.h"

enum {
    WIRE_OBJ_INHERIT = 0x02,
    WIRE_OBJ_OPENIF = 0x80,
    WIRE_GENERIC_ALL = 0x10000000,
    WIRE_GENERIC_WRITE = 0x40000000,
    WIRE_SYNCHRONIZE = 0x00100000,
    WIRE_FILE_SYNCHRONOUS_IO = 0x30
};

#define WIRE_GENERIC_READ UINT32_C(0x80000000)
#define WIRE_CURRENT_PROCESS UINT32_MAX
#define WIRE_CURRENT_THREAD (UINT32_MAX - UINT32_C(1))
#define WIRE_INFINITE INT64_MAX
#define WIRE_STATUS_PENDING UINT32_C(0x00000103)
#define WIRE_STATUS_TIMEOUT UINT32_C(0x00000102)
#define WIRE_STATUS_OBJECT_NAME_EXISTS UINT32_C(0x40000000)
#define WIRE_STATUS_INVALID_DEVICE_REQUEST UINT32_C(0xc0000010)

typedef enum WireHandleKind {
    WIRE_HANDLE_NONE,
    WIRE_HANDLE_ANY,
    WIRE_HANDLE_PROCESS,
    WIRE_HANDLE_THREAD,
    WIRE_HANDLE_WAITABLE,
    WIRE_HANDLE_FILE,
    WIRE_HANDLE_AFD,
    WIRE_HANDLE_NSI,
    WIRE_HANDLE_PIPE,
    WIRE_HANDLE_PORT,
    WIRE_HANDLE_KEY,
    WIRE_HANDLE_STATION,
    WIRE_HANDLE_DESKTOP,
    WIRE_HANDLE_WINDOW
} WireHandleKind;

typedef struct WireHandle {
    ServerHandle native;
    WireHandleKind kind;
    uint32_t access;
    uint32_t options;
    uint32_t identity;
} WireHandle;

typedef struct WireFrame {
    WineBridgeConnection *connection;
    const WineBridgeRequestHeader *header;
    WireFixedRequest input;
    WireFixedReply output;
    WineBridgeBytes data;
    WineBridgeProtocolReply *reply;
} WireFrame;

typedef struct WireAttributes {
    WireObjectAttributes value;
    WineBridgeBytes name;
    WineBridgeBytes remaining;
} WireAttributes;

typedef struct WirePipeWrite {
    struct WirePipeWrite *next;
    AsyncOperationId id;
    size_t size;
    size_t transferred;
    unsigned char data[];
} WirePipeWrite;

WineBridgeNtStatus wine_wire_objects(WireFrame *frame);
WineBridgeNtStatus wine_wire_io(WireFrame *frame);
WineBridgeNtStatus wine_wire_user(WireFrame *frame);
WineBridgeNtStatus wire_status(RuntimeStatus status);
WineBridgeNtStatus wire_call(WireFrame *frame, bool direct, uint32_t opcode, const void *input, size_t input_size,
                             void *output, size_t output_capacity, size_t *out_size);
RuntimeStatus wire_publish(WireFrame *frame, WireHandle handle, bool canonical, uint32_t *out_handle);
RuntimeStatus wire_lookup(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle);
RuntimeStatus wire_remove(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle);
RuntimeStatus wire_export_existing(WireFrame *frame, WireHandleKind kind, ServerHandle native, uint32_t *out_handle);
RuntimeStatus wire_attributes(WineBridgeBytes data, WireAttributes *out_attributes);
RuntimeStatus wire_utf16(WineBridgeBytes input, uint16_t **out_name, size_t *out_units);
RuntimeStatus wire_utf8(WineBridgeBytes input, char **out_name);
RuntimeStatus wire_timeout(int64_t ticks, bool absolute, uint64_t *out_nanoseconds);
RuntimeStatus wire_registration(WireFrame *frame, WireAsyncData data, WireHandleKind kind, AsyncRegistration *out);
RuntimeStatus wire_submit_async(WireFrame *frame, const AsyncRegistration *registration, AsyncSubmission *out);
void wire_keep_pipe_write(WireFrame *frame, AsyncOperationId id, WirePipeWrite *write);
WirePipeWrite *wire_take_pipe_write(WireFrame *frame, AsyncOperationId id);
RuntimeStatus wire_deliver_iosb(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result);
WineBridgeNtStatus wire_directory_entry(WireFrame *frame, uint32_t cookie, const uint16_t *mask, size_t length);

static inline uint32_t wire_pid(const WireFrame *frame)
{
    return processes_guest_process_id(frame->connection->process);
}

#endif
