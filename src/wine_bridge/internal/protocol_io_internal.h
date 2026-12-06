#ifndef CARAFE_PROTOCOL_IO_INTERNAL_H
#define CARAFE_PROTOCOL_IO_INTERNAL_H

#include "protocol_internal.h"

enum {
    WIRE_ASYNC_READ = 1,
    WIRE_ASYNC_WRITE = 2,
    WIRE_ASYNC_WAIT = 3,
    WIRE_NSI_ENUMERATE = 0x00121000,
    WIRE_NSI_GET_ALL = 0x00121004,
    WIRE_NSI_GET_PARAMETER = 0x00121008,
};

__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_publish_io_handle(WireFrame *frame, WireHandle handle, uint32_t *out_handle);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_lookup_io_root(WireFrame *frame, uint32_t cookie, WireHandle *out_root);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_finish_io(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result);
__attribute__((visibility("hidden")))
uint32_t wire_io_file_access(uint32_t access);
__attribute__((visibility("hidden")))
bool wire_io_path_prefix(const char *path, const char *prefix);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_relative_disk_path(WireFrame *frame, const WireHandle *root, const char *name,
                                          char *out_path, size_t capacity);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_open_wire_path(WireFrame *frame, const char *path, uint32_t access, uint32_t sharing,
                                          uint32_t options, FileSystemDisposition disposition, uint32_t attributes,
                                          uint32_t *out_handle);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_create_file(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_get_handle_unix_name(WireFrame *frame);
__attribute__((visibility("hidden")))
AsyncResult wire_io_file_io(WireFrame *frame, const WireHandle *handle, uint64_t position, bool writing);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_compare_file_identity(WireFrame *frame, const WireHandle *file);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_set_file_disposition(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_directory_query(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_set_file_name(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_open_pipe_client(WireFrame *frame, WineBridgeBytes name, uint32_t access,
                                          uint32_t options, uint32_t attributes, uint32_t *out_handle);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_create_pipe(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_set_pipe_info(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_continue_pipe_write(WireFrame *frame, AsyncRegistration registration, size_t transferred,
                                          bool synchronous);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_pipe_ioctl(WireFrame *frame, uint32_t options);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_register_async(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_cancel_async(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_get_async_result(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_submit_hid_read(WireFrame *frame, const WireHandle *handle,
                                          AsyncRegistration registration, size_t capacity, uint32_t *wait);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_afd_events(WireFrame *frame, const WireHandle *handle, bool ioctl);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_afd_ioctl(WireFrame *frame, const WireHandle *handle);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_socket_io(WireFrame *frame, bool writing);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_nsi_enumerate(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_nsi_get_index(WireFrame *frame, bool parameter);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_create_completion(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_get_thread_completion(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_completion_packet(WireFrame *frame, uint32_t cookie);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_io_completion_endpoint(WireFrame *frame, uint32_t opcode, uint32_t cookie);

#endif
