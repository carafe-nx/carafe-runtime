#include <stdlib.h>
#include <string.h>

#include "protocol_codec_internal.h"

struct WireDirectoryEntry {
    FileSystemDirectoryEntry entry;
    size_t mask_length;
    uint16_t mask[];
};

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

WineBridgeNtStatus wire_load_directory_entry(WireFrame *frame, ServerHandle handle,
                                              WireDirectoryEntry **directory_entry,
                                              const uint16_t *mask, size_t length)
{
    bool restart = frame->input.query_directory_file.restart_scan != 0;
    WireDirectoryEntry *staged = *directory_entry;
    if (staged && (restart || (length && (length != staged->mask_length ||
        memcmp(staged->mask, mask, length * sizeof(*mask)))))) {
        free(*directory_entry);
        *directory_entry = NULL;
    }
    if (*directory_entry) {
        WineBridgeNtStatus status = encode_directory_entry(frame, &(*directory_entry)->entry);
        if (status == FILE_SYSTEM_SUCCESS) {
            free(*directory_entry);
            *directory_entry = NULL;
        }
        return status;
    }
    FileSystemDirectoryEntry local;
    bool may_stage = frame->reply->capacity < sizeof(uint32_t) + sizeof(local.name);
    staged = may_stage ? malloc(sizeof(*staged) + length * sizeof(*mask)) : NULL;
    if (may_stage && !staged)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    FileSystemDirectoryEntry *entry = staged ? &staged->entry : &local;
    FileSystemRequest request = {.handle = handle,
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
            *directory_entry = staged;
        } else {
            free(staged);
        }
    }
    return status;
}
