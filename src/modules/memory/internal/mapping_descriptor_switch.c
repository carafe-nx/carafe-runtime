#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>

#include "memory_internal.h"

typedef struct MemorySwitchAnonymousFile {
    pthread_mutex_t lock;
    void *source;
    uint64_t anchor;
    size_t size;
    off_t position;
} MemorySwitchAnonymousFile;

static void lock_file(MemorySwitchAnonymousFile *file)
{
    if (pthread_mutex_lock(&file->lock))
        abort();
}

static void unlock_file(MemorySwitchAnonymousFile *file)
{
    if (pthread_mutex_unlock(&file->lock))
        abort();
}

static int close_section_file(struct _reent *reent, void *data)
{
    MemorySwitchAnonymousFile *file = *(MemorySwitchAnonymousFile **)data;
    if (pthread_mutex_destroy(&file->lock))
        abort();
    free(file->source);
    free(file);
    (void)reent;
    return 0;
}

static void *allocate_section_source(MemorySwitchAnonymousFile *file)
{
    if (!file->source) {
        file->source = memory_switch_allocate_backing(MEMORY_PAGE_SIZE, file->size);
        if (file->source)
            memset(file->source, 0, file->size);
    }
    return file->source;
}

static char *section_data(MemorySwitchAnonymousFile *file)
{
    return file->anchor ? (char *)(uintptr_t)file->anchor : file->source;
}

static size_t section_transfer_size(const MemorySwitchAnonymousFile *file, size_t size)
{
    size_t available = (uint64_t)file->position < file->size ? file->size - (size_t)file->position : 0;
    if (size > INTPTR_MAX)
        size = INTPTR_MAX;
    return size < available ? size : available;
}

static ssize_t read_section_file(struct _reent *reent, void *data, char *buffer, size_t size)
{
    (void)reent;
    MemorySwitchAnonymousFile *file = *(MemorySwitchAnonymousFile **)data;
    lock_file(file);
    size = section_transfer_size(file, size);
    const char *source = section_data(file);
    if (size && source)
        memcpy(buffer, source + file->position, size);
    else if (size)
        memset(buffer, 0, size);
    file->position += (off_t)size;
    unlock_file(file);
    return (ssize_t)size;
}

static ssize_t write_section_file(struct _reent *reent, void *data, const char *buffer, size_t size)
{
    MemorySwitchAnonymousFile *file = *(MemorySwitchAnonymousFile **)data;
    lock_file(file);
    size = section_transfer_size(file, size);
    if (size && !allocate_section_source(file)) {
        unlock_file(file);
        reent->_errno = ENOMEM;
        return -1;
    }
    if (size)
        memcpy(section_data(file) + file->position, buffer, size);
    file->position += (off_t)size;
    unlock_file(file);
    return (ssize_t)size;
}

static off_t seek_section_file(struct _reent *reent, void *data, off_t offset, int origin)
{
    MemorySwitchAnonymousFile *file = *(MemorySwitchAnonymousFile **)data;
    lock_file(file);
    off_t base = origin == SEEK_CUR ? file->position : origin == SEEK_END ? (off_t)file->size : 0;
    off_t position;
    if ((origin != SEEK_CUR && origin != SEEK_END && origin != SEEK_SET) ||
        __builtin_add_overflow(base, offset, &position) || position < 0) {
        unlock_file(file);
        reent->_errno = EINVAL;
        return -1;
    }
    file->position = position;
    unlock_file(file);
    return position;
}

static int stat_section_file(struct _reent *reent, void *data, struct stat *info)
{
    (void)reent;
    MemorySwitchAnonymousFile *file = *(MemorySwitchAnonymousFile **)data;
    *info = (struct stat){.st_mode = S_IFREG | S_IRUSR | S_IWUSR, .st_nlink = 1, .st_size = (off_t)file->size};
    return 0;
}

static const devoptab_t anonymous_section_device = {
    .name = "carafe-section",
    .structSize = sizeof(MemorySwitchAnonymousFile *),
    .close_r = close_section_file,
    .write_r = write_section_file,
    .read_r = read_section_file,
    .seek_r = seek_section_file,
    .fstat_r = stat_section_file
};

static int anonymous_section_device_index = -1;

static MemorySwitchAnonymousFile *anonymous_section_file(int descriptor)
{
    __handle *handle = descriptor >= 0 ? __get_handle(descriptor) : NULL;
    return handle && anonymous_section_device_index >= 0 &&
        handle->device == (unsigned int)anonymous_section_device_index && handle->fileStruct ?
        *(MemorySwitchAnonymousFile **)handle->fileStruct : NULL;
}

bool memory_switch_is_anonymous(int descriptor)
{
    return anonymous_section_file(descriptor) != NULL;
}

bool memory_switch_same_descriptor(int first, int second)
{
    if (first < 0 || second < 0)
        return false;
    __handle *left = __get_handle(first);
    __handle *right = __get_handle(second);
    return left && right && left->device == right->device && left->fileStruct == right->fileStruct;
}

void *memory_switch_anonymous_lock_source(int descriptor)
{
    MemorySwitchAnonymousFile *file = anonymous_section_file(descriptor);
    if (!file)
        return NULL;
    lock_file(file);
    return allocate_section_source(file);
}

void memory_switch_anonymous_unlock_source(int descriptor, uint64_t anchor)
{
    MemorySwitchAnonymousFile *file = anonymous_section_file(descriptor);
    if (file) {
        file->anchor = anchor;
        unlock_file(file);
    }
}

int memory_switch_mapping_descriptor(uint64_t size)
{
    if (size > SIZE_MAX || (uint64_t)(off_t)size != size || (off_t)size < 0) {
        errno = EINVAL;
        return -1;
    }
    if (anonymous_section_device_index < 0)
        anonymous_section_device_index = AddDevice(&anonymous_section_device);
    if (anonymous_section_device_index < 0) {
        errno = EMFILE;
        return -1;
    }
    MemorySwitchAnonymousFile *file = calloc(1, sizeof(*file));
    if (!file) {
        errno = ENOMEM;
        return -1;
    }
    int status = pthread_mutex_init(&file->lock, NULL);
    if (status) {
        free(file);
        errno = status;
        return -1;
    }
    file->size = (size_t)size;
    int descriptor = __alloc_handle(anonymous_section_device_index);
    if (descriptor < 0) {
        if (pthread_mutex_destroy(&file->lock))
            abort();
        free(file);
        errno = EMFILE;
        return -1;
    }
    *(MemorySwitchAnonymousFile **)__get_handle(descriptor)->fileStruct = file;
    return descriptor;
}
