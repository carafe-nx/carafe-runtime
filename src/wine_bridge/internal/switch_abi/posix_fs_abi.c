#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <windef.h>
#include <winternl.h>

#include "logging.h"
#include "registry.h"
#include "../native_file_lookup.h"
#include "../protocol_internal.h"

#if CARAFE_ENABLE_OVERLAY
static atomic_uint_fast64_t loading_read_start;
static _Atomic(RuntimeContext *) loading_read_runtime;

void wine_bridge_loading_reads_begin(RuntimeContext *runtime)
{
    file_system_log_device_caches(runtime);
    atomic_store_explicit(&loading_read_start, file_system_device_bytes_read(), memory_order_relaxed);
    atomic_store_explicit(&loading_read_runtime, runtime, memory_order_release);
}

uint64_t wine_bridge_loading_bytes_read(RuntimeContext *runtime)
{
    if (atomic_load_explicit(&loading_read_runtime, memory_order_acquire) != runtime)
        return 0;
    uint64_t start = atomic_load_explicit(&loading_read_start, memory_order_relaxed);
    return file_system_device_bytes_read() - start;
}
#endif

enum { WINE_MODE_PERMISSION_BITS = 0777, WINE_DEFAULT_CREATION_MASK = 0022 };

typedef struct WineDirectoryDescriptor {
    char *path;
} WineDirectoryDescriptor;

static atomic_uint creation_mask = WINE_DEFAULT_CREATION_MASK;
static pthread_once_t directory_device_once = PTHREAD_ONCE_INIT;
static atomic_int directory_device = -1;
static int directory_device_error;
static pthread_mutex_t positioned_io_mutex = PTHREAD_MUTEX_INITIALIZER;

_Static_assert(sizeof(ssize_t) == sizeof(ptrdiff_t), "Switch ssize_t limit");

extern int horizon_pipe(int descriptors[2]);

void horizon_echo_std_write(HANDLE handle, const void *data, size_t size)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!handle || !size || !data || !connection)
        return;
    GuestProcessRecord record;
    RuntimeContext *runtime = connection->runtime;
    if (processes_guest_process_query(runtime, processes_guest_process_id(connection->process),
                                      GUEST_CURRENT_PROCESS_HANDLE, &record) != RUNTIME_STATUS_OK ||
        !record.environment.native_peb)
        return;
    const PEB *peb = (const PEB *)(uintptr_t)record.environment.native_peb;
    const RTL_USER_PROCESS_PARAMETERS *parameters = peb->ProcessParameters;
    if (!parameters)
        return;
    LoggingStream stream;
    if (handle == parameters->hStdError)
        stream = LOGGING_STANDARD_ERROR;
    else if (handle == parameters->hStdOutput)
        stream = LOGGING_STANDARD_OUTPUT;
    else
        return;
    RuntimeStatus status = logging_feed_stream(runtime, stream, data, size);
    if (status == RUNTIME_STATUS_IO_ERROR)
        (void)fputs("wine_bridge: failed to log a standard stream\n", stderr);
}

int horizon_stat_open_file(const char *path, struct stat *info)
{
    int saved_error = errno;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *process = wine_bridge_current_process();
    FileSystemStatus status = runtime && process ? file_system_stat_open_file(runtime, process, path, info) :
                                                  FILE_SYSTEM_NAME_NOT_FOUND;
    errno = saved_error;
    return status == FILE_SYSTEM_SUCCESS ? 0 : -1;
}

int horizon_statvfs(const char *path, struct statvfs *info)
{
    return statvfs(file_system_native_volume_path(path), info);
}

const char *horizon_drive_c_lookup_root(void)
{
    return FILE_SYSTEM_SWITCH_DRIVE_C;
}

int horizon_resolve_read_path(char **path, int from_read_layer)
{
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    if (wine_native_file_lookup(wine_bridge_active_runtime(), *path, from_read_layer, false, NULL, resolved))
        return -1;
    if (strcmp(*path, resolved)) {
        char *replacement = strdup(resolved);
        if (!replacement)
            return -1;
        free(*path);
        *path = replacement;
    }
    return 0;
}

unsigned int horizon_server_sock_family(unsigned int handle)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!connection)
        return NETWORK_FAMILY_IPV4;
    WireFrame frame = {.connection = connection};
    WireHandle socket;
    if (wire_lookup(&frame, handle, WIRE_HANDLE_AFD, &socket) != RUNTIME_STATUS_OK)
        return NETWORK_FAMILY_IPV4;
    Networking *networking = networking_runtime(connection->runtime);
    NetworkSocketKey key;
    NetworkAddress address;
    if (network_socket_lookup(networking, wire_pid(&frame), socket.native, &key) != RUNTIME_STATUS_OK ||
        network_socket_command(networking, key, NETWORK_SOCKET_LOCAL_ADDRESS, &address, 0, NULL) != RUNTIME_STATUS_OK)
        return NETWORK_FAMILY_IPV4;
    return address.family ? address.family : NETWORK_FAMILY_IPV4;
}

int horizon_registry_flush(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *process = wine_bridge_current_process();
    return runtime && process && registry_flush_all(runtime, process) == RUNTIME_STATUS_OK;
}

unsigned int horizon_registry_flush_key(unsigned int handle)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!connection)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    WireFrame frame = {.connection = connection};
    WireHandle key;
    RuntimeStatus status = wire_lookup(&frame, handle, WIRE_HANDLE_KEY, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    RegistryServerRequest input = {.key = key.native};
    ServerRequest request = {.opcode = REGISTRY_OPCODE_FLUSH_KEY, .data = &input, .size = sizeof(input)};
    ServerReply reply = {0};
    return wine_bridge_server_call(connection, &request, &reply);
}

static int stat_resolved_path(const char *path, struct stat *info, bool no_follow)
{
    FileSystemNativeEntryType entry = file_system_lookup_entry_type(wine_bridge_active_runtime(), path);
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY) {
        *info = (struct stat){.st_mode = S_IFDIR | S_IRWXU | S_IRWXG | S_IRWXO, .st_nlink = 1};
        return 0;
    }
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_MISSING) {
        errno = ENOENT;
        return -1;
    }
    return no_follow ? lstat(path, info) : stat(path, info);
}

static int close_directory_descriptor(struct _reent *reentrancy, void *data)
{
    (void)reentrancy;
    WineDirectoryDescriptor *directory = data;
    free(directory->path);
    return 0;
}

static int stat_directory_descriptor(struct _reent *reentrancy, void *data, struct stat *info)
{
    const WineDirectoryDescriptor *directory = data;
    int result = stat_resolved_path(directory->path, info, false);
    if (result < 0)
        reentrancy->_errno = errno;
    return result;
}

static void install_directory_device(void)
{
    static const devoptab_t operations = {
        .name = "carafe-wine-directory", .structSize = sizeof(WineDirectoryDescriptor),
        .close_r = close_directory_descriptor, .fstat_r = stat_directory_descriptor
    };
    int device = AddDevice(&operations);
    if (device < 0)
        directory_device_error = errno ? errno : ENFILE;
    atomic_store_explicit(&directory_device, device, memory_order_release);
}

static const char *directory_path(int descriptor)
{
    __handle *handle = __get_handle(descriptor);
    if (!handle) {
        errno = EBADF;
        return NULL;
    }
    int device = atomic_load_explicit(&directory_device, memory_order_acquire);
    if (device >= 0 && handle->device == (unsigned int)device)
        return ((const WineDirectoryDescriptor *)handle->fileStruct)->path;
    struct stat info;
    if (fstat(descriptor, &info) == 0)
        errno = S_ISDIR(info.st_mode) ? ENOTSUP : ENOTDIR;
    return NULL;
}

static bool absolute_path(const char *path)
{
    const char *separator = strchr(path, '/');
    const char *device = strchr(path, ':');
    return path[0] == '/' || (device && (!separator || device < separator));
}

static int join_path(char *destination, size_t capacity, const char *base, const char *path)
{
    const char *separator = base[strlen(base) - 1] == '/' ? "" : "/";
    int length = snprintf(destination, capacity, "%s%s%s", base, separator, path);
    if (length < 0 || (size_t)length >= capacity) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static const char *resolve_at(int descriptor, const char *path, char *output, size_t capacity)
{
    if (!path) {
        errno = EFAULT;
        return NULL;
    }
    if (!*path) {
        errno = ENOENT;
        return NULL;
    }
    if (descriptor == AT_FDCWD || absolute_path(path))
        return path;
    const char *directory = directory_path(descriptor);
    return directory && join_path(output, capacity, directory, path) == 0 ? output : NULL;
}

int horizon_path_exists_at(int descriptor, const char *path)
{
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char *target = resolve_at(descriptor, path, resolved, sizeof(resolved));
    if (!target)
        return -1;

    char visible[FILE_SYSTEM_PATH_CAPACITY];
    int result = wine_native_file_lookup(wine_bridge_active_runtime(), target, false, false, NULL, visible);
    struct stat info;
    return result < 0 && errno == EIO ? horizon_stat_open_file(visible, &info) : result;
}

DIR *horizon_open_directory_at(int descriptor, const char *path, unsigned *next_layer)
{
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char *target = resolve_at(descriptor, path, resolved, sizeof(resolved));
    return target ? wine_native_open_directory(wine_bridge_active_runtime(), target, next_layer) : NULL;
}

static int create_directory_descriptor(const char *path)
{
    char absolute[FILE_SYSTEM_PATH_CAPACITY];
    if (!absolute_path(path)) {
        char working_directory[FILE_SYSTEM_PATH_CAPACITY];
        if (!getcwd(working_directory, sizeof(working_directory)) ||
            join_path(absolute, sizeof(absolute), working_directory, path))
            return -1;
        path = absolute;
    }
    int error = pthread_once(&directory_device_once, install_directory_device);
    int device = atomic_load_explicit(&directory_device, memory_order_acquire);
    if (error || device < 0) {
        errno = error ? error : directory_device_error;
        return -1;
    }
    char *copy = strdup(path);
    if (!copy)
        return -1;
    int descriptor = __alloc_handle(device);
    if (descriptor < 0) {
        free(copy);
        errno = EMFILE;
        return -1;
    }
    ((WineDirectoryDescriptor *)__get_handle(descriptor)->fileStruct)->path = copy;
    return descriptor;
}

int fchdir(int descriptor)
{
    const char *path = directory_path(descriptor);
    return path ? chdir(path) : -1;
}

DIR *fdopendir(int descriptor)
{
    const char *path = directory_path(descriptor);
    if (!path)
        return NULL;
    unsigned layer = 0;
    DIR *directory = wine_native_open_directory(wine_bridge_active_runtime(), path, &layer);
    if (!directory || close(descriptor) == 0)
        return directory;
    int error = errno;
    (void)closedir(directory);
    errno = error;
    return NULL;
}

int fstatat(int descriptor, const char *path, struct stat *info, int flags)
{
    if (flags & ~AT_SYMLINK_NOFOLLOW) {
        errno = EINVAL;
        return -1;
    }
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char *target = resolve_at(descriptor, path, resolved, sizeof(resolved));
    if (!target)
        return -1;
    char visible[FILE_SYSTEM_PATH_CAPACITY];
    int result = wine_native_file_lookup(wine_bridge_active_runtime(), target, false,
                                        (flags & AT_SYMLINK_NOFOLLOW) != 0, info, visible);
    if (result < 0 && errno == ENOSYS && (flags & AT_SYMLINK_NOFOLLOW)) {
        const devoptab_t *device = GetDeviceOpTab(visible);
        if (device && !device->symlink_r && !device->readlink_r)
            result = wine_native_file_lookup(wine_bridge_active_runtime(), target, false, false, info, visible);
    }
    if (result < 0 && errno == EIO)
        result = horizon_stat_open_file(visible, info);
    return result;
}

static int open_pak_fallback(RuntimeContext *runtime, const char *path, int flags, bool *handled)
{
    *handled = false;
    struct stat pak_info;
    if (!file_system_native_pak_stat(runtime, path, &pak_info))
        return -1;
    *handled = true;
    if (S_ISDIR(pak_info.st_mode))
        return create_directory_descriptor(path);
    if (flags & O_DIRECTORY) {
        errno = ENOTDIR;
        return -1;
    }
    return file_system_native_pak_open(runtime, path);
}

static int open_resolved(const char *path, int flags, mode_t mode)
{
    int descriptor = -1;
    if (flags & O_DIRECTORY) {
        if ((flags & (O_ACCMODE | O_CREAT | O_TRUNC)) != O_RDONLY) {
            errno = EINVAL;
            return -1;
        }
    } else {
        descriptor = flags & O_CREAT ? open(path, flags, mode) : open(path, flags);
        if (descriptor >= 0 || (flags & (O_ACCMODE | O_CREAT | O_TRUNC)) != O_RDONLY)
            return descriptor;
    }
    int open_error = errno;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    FileSystemNativeEntryType entry = file_system_lookup_entry_type(runtime, path);
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY)
        return create_directory_descriptor(path);
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_MISSING || entry == FILE_SYSTEM_NATIVE_ENTRY_FILE) {
        bool handled = false;
        descriptor = open_pak_fallback(runtime, path, flags, &handled);
        if (handled)
            return descriptor;
        errno = flags & O_DIRECTORY ? (entry == FILE_SYSTEM_NATIVE_ENTRY_MISSING ? ENOENT : ENOTDIR) : open_error;
        return -1;
    }
    struct stat info;
    if (stat(path, &info) != 0) {
        if (errno == ENOENT) {
            bool handled = false;
            descriptor = open_pak_fallback(runtime, path, flags, &handled);
            if (handled)
                return descriptor;
        }
        if (!(flags & O_DIRECTORY))
            errno = open_error;
        return -1;
    }
    if (!S_ISDIR(info.st_mode)) {
        errno = flags & O_DIRECTORY ? ENOTDIR : open_error;
        return -1;
    }
    return create_directory_descriptor(path);
}

int openat(int descriptor, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
        mode &= ~(mode_t)atomic_load_explicit(&creation_mask, memory_order_relaxed);
    }
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char *target = resolve_at(descriptor, path, resolved, sizeof(resolved));
    if (!target)
        return -1;
    char visible[FILE_SYSTEM_PATH_CAPACITY];
    if ((flags & (O_ACCMODE | O_CREAT | O_TRUNC)) == O_RDONLY) {
        if (wine_native_file_lookup(wine_bridge_active_runtime(), target, false, false, NULL, visible))
            return -1;
        target = visible;
    }
    return open_resolved(target, flags, mode);
}

int pipe(int descriptors[2])
{
    return horizon_pipe(descriptors);
}

static ssize_t transfer_positioned(int descriptor, void *read_buffer, const void *write_buffer,
                                    size_t size, off_t offset, bool writing)
{
    if (offset < 0 || size > (size_t)PTRDIFF_MAX) {
        errno = EINVAL;
        return -1;
    }
    int error = pthread_mutex_lock(&positioned_io_mutex);
    if (error) {
        errno = error;
        return -1;
    }
    off_t original = lseek(descriptor, 0, SEEK_CUR);
    ssize_t transferred = -1;
    if (original != (off_t)-1 && lseek(descriptor, offset, SEEK_SET) != (off_t)-1) {
        do {
            transferred = writing ? write(descriptor, write_buffer, size) : read(descriptor, read_buffer, size);
        } while (transferred < 0 && errno == EINTR);
        error = errno;
        if (lseek(descriptor, original, SEEK_SET) == (off_t)-1)
            transferred = -1;
        else
            errno = error;
    }
    error = errno;
    if (pthread_mutex_unlock(&positioned_io_mutex))
        abort();
    errno = error;
    return transferred;
}

ssize_t pread(int descriptor, void *buffer, size_t size, off_t offset)
{
    return transfer_positioned(descriptor, buffer, NULL, size, offset, false);
}

ssize_t pwrite(int descriptor, const void *buffer, size_t size, off_t offset)
{
    return transfer_positioned(descriptor, NULL, buffer, size, offset, true);
}

mode_t umask(mode_t mask)
{
    return (mode_t)atomic_exchange_explicit(&creation_mask, mask & WINE_MODE_PERMISSION_BITS, memory_order_relaxed);
}
