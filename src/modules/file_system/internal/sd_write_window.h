#ifndef CARAFE_SD_WRITE_WINDOW_H
#define CARAFE_SD_WRITE_WINDOW_H

#include <stdbool.h>
#include <sys/iosupport.h>

typedef struct SdWriteWindow {
    char *data;
    void *descriptor;
    off_t start;
    off_t position;
    size_t length;
    size_t dirty_start;
    size_t dirty_end;
} SdWriteWindow;

int file_system_send_window(SdWriteWindow *window, const devoptab_t *native, struct _reent *call, bool drop);
void file_system_drop_window(SdWriteWindow *window);
bool file_system_seek_window(SdWriteWindow *window, off_t offset, int origin);
ssize_t file_system_write_window(SdWriteWindow *window, const devoptab_t *native, struct _reent *call,
                                 void *descriptor, const char *data, size_t length);

#endif
