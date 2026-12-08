#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "file_system_internal.h"
#include "sd_write_window.h"

void file_system_drop_window(SdWriteWindow *window)
{
    free(window->data);
    *window = (SdWriteWindow){0};
}

int file_system_send_window(SdWriteWindow *window, const devoptab_t *native, struct _reent *call, bool drop)
{
    if (!window->data)
        return 0;
    if (window->dirty_start < window->dirty_end) {
        off_t start = window->start + (off_t)window->dirty_start;
        if (native->seek_r(call, window->descriptor, start, SEEK_SET) < 0)
            return -1;
        while (window->dirty_start < window->dirty_end) {
            size_t remaining = window->dirty_end - window->dirty_start;
            ssize_t count = native->write_r(call, window->descriptor, window->data + window->dirty_start, remaining);
            if (count < 0 && call->_errno == EINTR)
                continue;
            if (count <= 0) {
                if (!count)
                    call->_errno = EIO;
                return -1;
            }
            window->dirty_start += (size_t)count;
        }
    }
    if (drop) {
        if (native->seek_r(call, window->descriptor, window->position, SEEK_SET) < 0)
            return -1;
        file_system_drop_window(window);
    }
    return 0;
}

bool file_system_seek_window(SdWriteWindow *window, off_t offset, int origin)
{
    if (origin == SEEK_CUR) {
        if (offset > INT64_MAX - window->position || offset < -window->position)
            return false;
        offset += window->position;
    } else if (origin != SEEK_SET) {
        return false;
    }
    if (offset < window->start || (uint64_t)(offset - window->start) > window->length)
        return false;
    window->position = offset;
    return true;
}

ssize_t file_system_write_window(SdWriteWindow *window, const devoptab_t *native, struct _reent *call,
                                 void *descriptor, const char *data, size_t length)
{
    if (!length)
        return 0;
    off_t position = window->data ? window->position : native->seek_r(call, descriptor, 0, SEEK_CUR);
    if (position < 0 || (uint64_t)position > INT64_MAX - length) {
        if (file_system_send_window(window, native, call, true))
            return -1;
        return native->write_r(call, descriptor, data, length);
    }
    if (window->data && (size_t)(position - window->start) + length > FILE_SYSTEM_WRITE_CAPACITY &&
        file_system_send_window(window, native, call, true))
        return -1;
    if (!window->data) {
        window->data = malloc(FILE_SYSTEM_WRITE_CAPACITY);
        if (!window->data)
            return native->write_r(call, descriptor, data, length);
        window->descriptor = descriptor;
        window->start = position;
    }
    size_t at = (size_t)(position - window->start);
    size_t end = at + length;
    memcpy(window->data + at, data, length);
    if (window->dirty_start == window->dirty_end) {
        window->dirty_start = at;
        window->dirty_end = end;
    } else {
        if (at < window->dirty_start)
            window->dirty_start = at;
        if (end > window->dirty_end)
            window->dirty_end = end;
    }
    if (window->length < end)
        window->length = end;
    window->position = position + (off_t)length;
    return (ssize_t)length;
}
