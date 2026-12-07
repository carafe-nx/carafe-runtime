#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_recovery.h"
#include "file_system.h"

enum { GUEST_ABORT_EXIT_CODE = 3, CRASH_REPORT_GUEST = 0, CRASH_REPORT_NATIVE = 4 };

RuntimeStatus wine_display_record_guest_failure(const char *path, uint32_t code, uint32_t seconds)
{
    if (code != GUEST_ABORT_EXIT_CODE && (code < UINT32_C(0x80000000) || code == UINT32_MAX))
        return RUNTIME_STATUS_OK;
    if (!path)
        return RUNTIME_STATUS_NOT_FOUND;

    char candidate[FILE_SYSTEM_PATH_CAPACITY];
    int length = snprintf(candidate, sizeof(candidate), "%s.new", path);
    if (length < 0 || (size_t)length >= sizeof(candidate))
        return RUNTIME_STATUS_LIMIT_REACHED;
    FILE *file = fopen(candidate, "w");
    if (!file)
        return RUNTIME_STATUS_IO_ERROR;
    bool written = fprintf(file, "kind=%u\ncode=%08" PRIx32 "\nseconds=%" PRIu32 "\n",
                           CRASH_REPORT_GUEST, code, seconds) > 0;
    if (fclose(file) != 0 || !written)
        return RUNTIME_STATUS_IO_ERROR;
    return rename(candidate, path) == 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static bool read_value(FILE *file, const char *prefix, int base, uint32_t *value)
{
    char line[64];
    size_t length = strlen(prefix);
    if (!fgets(line, sizeof(line), file) || strncmp(line, prefix, length))
        return false;
    char *start = line + length;
    char *end;
    errno = 0;
    uintmax_t parsed = strtoumax(start, &end, base);
    if (errno || end == start || parsed > UINT32_MAX || end[strspn(end, "\r\n")])
        return false;
    *value = (uint32_t)parsed;
    return true;
}

RuntimeStatus wine_display_take_recovery(const char *path, WineDisplayRelaunch *relaunch)
{
    if (relaunch->magic == WINE_DISPLAY_RELAUNCH_MAGIC && relaunch->kind == WINE_DISPLAY_RELAUNCH_NATIVE_FAULT)
        return RUNTIME_STATUS_OK;
    if (!path)
        return RUNTIME_STATUS_NOT_FOUND;

    FILE *file = fopen(path, "r");
    if (!file)
        return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
    uint32_t kind, code, elapsed_seconds;
    bool valid = read_value(file, "kind=", 10, &kind) && kind <= CRASH_REPORT_NATIVE &&
                 read_value(file, "code=", 16, &code) && read_value(file, "seconds=", 10, &elapsed_seconds);
    bool failed = ferror(file);
    if (fclose(file) || failed)
        return RUNTIME_STATUS_IO_ERROR;
    if (!valid)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (remove(path))
        return RUNTIME_STATUS_IO_ERROR;

    *relaunch = (WineDisplayRelaunch){.magic = WINE_DISPLAY_RELAUNCH_MAGIC,
        .kind = kind == CRASH_REPORT_NATIVE ? WINE_DISPLAY_RELAUNCH_NATIVE_FAULT : WINE_DISPLAY_RELAUNCH_GUEST_FAILURE,
        .code = code, .elapsed_seconds = elapsed_seconds};
    return RUNTIME_STATUS_OK;
}
