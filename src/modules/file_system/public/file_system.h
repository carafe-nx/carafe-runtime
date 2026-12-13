#ifndef CARAFE_FILE_SYSTEM_H
#define CARAFE_FILE_SYSTEM_H

#include <stdbool.h>
#include <sys/stat.h>

#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FILE_SYSTEM_SWITCH_DRIVE_C "save:/switch/wine/drive_c"

typedef enum FileSystemNativeEntryType {
    FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN,
    FILE_SYSTEM_NATIVE_ENTRY_MISSING,
    FILE_SYSTEM_NATIVE_ENTRY_FILE,
    FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY
} FileSystemNativeEntryType;

#ifdef __SWITCH__
/* Queries the exact entry type of an indexed RomFS or native SD or NAND path.
 * Returns UNKNOWN when the path or error requires a full filesystem lookup.
 */
FileSystemNativeEntryType file_system_native_entry_type(const char *path);
/* Queries a native path using the active runtime's entry cache when available. */
FileSystemNativeEntryType file_system_lookup_entry_type(RuntimeContext *runtime, const char *path);
/* Returns the total bytes delivered by successful sdmc: reads through the cache hook. */
uint64_t file_system_device_bytes_read(void);
/* Releases idle SD read buffers and returns the number of bytes freed immediately.
 * Active reads release their buffers on completion. Pool sizing resumes after five seconds. */
size_t file_system_reclaim_cache(void);
/* Publishes the installed file device cache configuration to the runtime log. */
void file_system_log_device_caches(RuntimeContext *runtime);

/* Builds the index for the mounted romfs:/ device. */
RuntimeStatus file_system_index_romfs(void);

/* Drops the index before the RomFS device is unmounted. */
void file_system_release_romfs_index(void);

/* Mounts the current title's NAND save device. An existing mount is borrowed. */
RuntimeStatus file_system_mount_title_save(bool create_if_missing);
/* Flushes NAND save data. Returns IO_ERROR if Horizon refuses the commit. */
RuntimeStatus file_system_commit_title_save(void);
/* Replaces a file at a canonical save:/ path and commits it. The data is borrowed for the call. */
RuntimeStatus file_system_replace_title_save(const char *path, const void *data, size_t size);
/* Replaces a file at a canonical save:/ path and queues a device commit. Data is borrowed for the call. */
RuntimeStatus file_system_stage_title_save(RuntimeContext *runtime, const char *path, const void *data, size_t size);
/* Unmounts the title save only if mounted by the filesystem module. */
RuntimeStatus file_system_unmount_title_save(void);
#endif

enum {
    FILE_SYSTEM_PATH_CAPACITY = 4096,
    FILE_SYSTEM_NAME_CAPACITY = 256,
    FILE_SYSTEM_SHORT_NAME_CAPACITY = 13
};

typedef uint32_t FileSystemStatus;

/* Resolves the spelling of an indexed path in place. On failure leaves path unchanged.
 * Returns NOT_SUPPORTED for paths outside the index or requiring native traversal.
 */
FileSystemStatus file_system_resolve_romfs_path(char *path, size_t capacity, FileSystemNativeEntryType *out_type);

/* Commit dirty NAND writes after draining and reopening the runtime's save writers. */
FileSystemStatus file_system_commit_save_quiesced(RuntimeContext *runtime);

/* Reports whether the applet lifecycle worker received an application exit request. */
bool file_system_exit_requested(RuntimeContext *runtime);

/* Changes the save worker's applet exit lock and optionally reports its prior state.
 * No-op on hosts. Returns IO_ERROR if Horizon rejects the lock change.
 */
RuntimeStatus file_system_set_exit_lock(RuntimeContext *runtime, bool locked, bool *previous);

#define FILE_SYSTEM_SUCCESS UINT32_C(0)
#define FILE_SYSTEM_PENDING UINT32_C(0x00000103)
#define FILE_SYSTEM_NO_MORE_FILES UINT32_C(0x80000006)
#define FILE_SYSTEM_UNSUCCESSFUL UINT32_C(0xc0000001)
#define FILE_SYSTEM_INVALID_HANDLE UINT32_C(0xc0000008)
#define FILE_SYSTEM_INVALID_PARAMETER UINT32_C(0xc000000d)
#define FILE_SYSTEM_NO_SUCH_FILE UINT32_C(0xc000000f)
#define FILE_SYSTEM_INVALID_DEVICE_REQUEST UINT32_C(0xc0000010)
#define FILE_SYSTEM_END_OF_FILE UINT32_C(0xc0000011)
#define FILE_SYSTEM_NO_MEMORY UINT32_C(0xc0000017)
#define FILE_SYSTEM_ACCESS_DENIED UINT32_C(0xc0000022)
#define FILE_SYSTEM_BUFFER_TOO_SMALL UINT32_C(0xc0000023)
#define FILE_SYSTEM_NAME_INVALID UINT32_C(0xc0000033)
#define FILE_SYSTEM_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define FILE_SYSTEM_NAME_COLLISION UINT32_C(0xc0000035)
#define FILE_SYSTEM_PATH_NOT_FOUND UINT32_C(0xc000003a)
#define FILE_SYSTEM_SHARING_VIOLATION UINT32_C(0xc0000043)
#define FILE_SYSTEM_FILE_LOCK_CONFLICT UINT32_C(0xc0000054)
#define FILE_SYSTEM_LOCK_NOT_GRANTED UINT32_C(0xc0000055)
#define FILE_SYSTEM_DELETE_PENDING UINT32_C(0xc0000056)
#define FILE_SYSTEM_RANGE_NOT_LOCKED UINT32_C(0xc000007e)
#define FILE_SYSTEM_DISK_FULL UINT32_C(0xc000007f)
#define FILE_SYSTEM_FILE_TOO_LARGE UINT32_C(0xc0000904)
#define FILE_SYSTEM_FILE_IS_A_DIRECTORY UINT32_C(0xc00000ba)
#define FILE_SYSTEM_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define FILE_SYSTEM_NOT_SAME_DEVICE UINT32_C(0xc00000d4)
#define FILE_SYSTEM_DIRECTORY_NOT_EMPTY UINT32_C(0xc0000101)
#define FILE_SYSTEM_NOT_A_DIRECTORY UINT32_C(0xc0000103)
#define FILE_SYSTEM_NAME_TOO_LONG UINT32_C(0xc0000106)
#define FILE_SYSTEM_CANNOT_DELETE UINT32_C(0xc0000121)
#define FILE_SYSTEM_IO_DEVICE_ERROR UINT32_C(0xc0000185)
#define FILE_SYSTEM_USER_MAPPED_FILE UINT32_C(0xc0000243)

enum {
    FILE_SYSTEM_READ_DATA = 0x0001,
    FILE_SYSTEM_WRITE_DATA = 0x0002,
    FILE_SYSTEM_APPEND_DATA = 0x0004,
    FILE_SYSTEM_EXECUTE = 0x0020,
    FILE_SYSTEM_DELETE_ACCESS = 0x00010000,
    FILE_SYSTEM_SHARE_READ = 1u,
    FILE_SYSTEM_SHARE_WRITE = 2u,
    FILE_SYSTEM_SHARE_DELETE = 4u,
    FILE_SYSTEM_OPEN_DIRECTORY = 1u,
    FILE_SYSTEM_OPEN_WRITE_THROUGH = 2u,
    FILE_SYSTEM_OPEN_NON_DIRECTORY = 0x40u,
    FILE_SYSTEM_OPEN_DELETE_ON_CLOSE = 0x1000u
};

typedef enum FileSystemDisposition {
    FILE_SYSTEM_SUPERSEDE,
    FILE_SYSTEM_OPEN_EXISTING,
    FILE_SYSTEM_CREATE_NEW,
    FILE_SYSTEM_OPEN_OR_CREATE,
    FILE_SYSTEM_OVERWRITE_EXISTING,
    FILE_SYSTEM_OVERWRITE_OR_CREATE
} FileSystemDisposition;

typedef enum FileSystemOpenAction {
    FILE_SYSTEM_SUPERSEDED,
    FILE_SYSTEM_OPENED,
    FILE_SYSTEM_CREATED,
    FILE_SYSTEM_OVERWRITTEN
} FileSystemOpenAction;

typedef enum FileSystemSeekOrigin {
    FILE_SYSTEM_SEEK_START,
    FILE_SYSTEM_SEEK_CURRENT,
    FILE_SYSTEM_SEEK_END
} FileSystemSeekOrigin;

typedef struct FileSystemIdentity {
    uint64_t volume;
    uint64_t file;
    bool valid;
} FileSystemIdentity;

typedef struct FileSystemInfo {
    FileSystemIdentity identity;
    uint64_t size;
    int64_t modified_seconds;
    bool directory;
} FileSystemInfo;

struct stat;

/* Reads metadata from an existing regular-file descriptor owned by the guest.
 * The backing path is borrowed. Returns NAME_NOT_FOUND if no descriptor matches. */
FileSystemStatus file_system_stat_open_file(RuntimeContext *runtime, GuestProcess *process,
                                            const char *path, struct stat *out_info);

typedef struct FileSystemDirectoryEntry {
    FileSystemInfo info;
    uint16_t name_length;
    uint16_t short_name_length;
    uint16_t name[FILE_SYSTEM_NAME_CAPACITY];
    uint16_t short_name[FILE_SYSTEM_SHORT_NAME_CAPACITY];
} FileSystemDirectoryEntry;

typedef struct FileSystemIoResult {
    FileSystemStatus status;
    uint64_t information;
} FileSystemIoResult;

typedef enum FileSystemOperation {
    FILE_SYSTEM_OP_OPEN = 0xd80,
    FILE_SYSTEM_OP_CLOSE,
    FILE_SYSTEM_OP_READ,
    FILE_SYSTEM_OP_WRITE,
    FILE_SYSTEM_OP_SEEK,
    FILE_SYSTEM_OP_TRUNCATE,
    FILE_SYSTEM_OP_FLUSH,
    FILE_SYSTEM_OP_QUERY,
    FILE_SYSTEM_OP_QUERY_PATH,
    FILE_SYSTEM_OP_RENAME,
    FILE_SYSTEM_OP_SET_DELETE,
    FILE_SYSTEM_OP_ENUMERATE,
    FILE_SYSTEM_OP_LOCK,
    FILE_SYSTEM_OP_UNLOCK,
    FILE_SYSTEM_OP_COMPARE_IDENTITY,
    FILE_SYSTEM_OP_CONTROL
} FileSystemOperation;

#define FILE_SYSTEM_COMPARE_FILE_IDENTITY UINT32_C(0x00092004)
#define FILE_SYSTEM_USE_FILE_POSITION UINT64_MAX
#define FILE_SYSTEM_WRITE_TO_END (UINT64_MAX - UINT64_C(1))

typedef struct FileSystemOpenRequest {
    const char *path;
    uint32_t access;
    uint32_t share;
    uint32_t options;
    FileSystemDisposition disposition;
} FileSystemOpenRequest;

typedef struct FileSystemRequest {
    ServerHandle handle;
    union {
        FileSystemOpenRequest open;
        struct { void *buffer; size_t size; uint64_t offset; uint32_t key; } read;
        struct { const void *buffer; size_t size; uint64_t offset; uint32_t key; } write;
        struct { int64_t offset; FileSystemSeekOrigin origin; } seek;
        uint64_t truncate_size;
        const char *query_path;
        struct { const char *path; bool replace; } rename;
        bool delete_pending;
        struct {
            const uint16_t *mask;
            size_t mask_length;
            FileSystemDirectoryEntry *entries;
            size_t capacity;
            bool restart;
        } enumerate;
        struct { uint64_t offset; uint64_t length; uint32_t key; bool exclusive; } range;
        ServerHandle compare_handle;
        struct {
            uint32_t code;
            const void *input;
            size_t input_size;
            void *output;
            size_t output_size;
        } control;
    } arguments;
    FileSystemIoResult *immediate_result;
} FileSystemRequest;

typedef struct FileSystemReply {
    FileSystemIoResult io;
    union {
        ServerHandle handle;
        uint64_t position;
        FileSystemInfo info;
        bool same_file;
    } value;
} FileSystemReply;

/* Translates a canonical relative UTF-8 path on C or Z to an absolute backing path.
 * NOT_SUPPORTED uses the default root. Other errors stop lookup. The callback
 * runs under the file-system lock and must not call file_system or memory.
 * Paths are borrowed.
 */
typedef struct FileSystemOverlayProvider {
    FileSystemStatus (*resolve)(void *context, GuestProcess *process, char drive, const char *relative_path,
                                 bool modifying, char *out_path, size_t capacity);
} FileSystemOverlayProvider;

/* Uses the longest case-insensitive device prefix ending at a component boundary.
 * Open returns an owned provider object. Close releases it, including on process exit.
 * Callbacks are serialized and must not wait for I/O or call file_system or memory.
 * The runtime borrows context until unregistration or shutdown. For PENDING
 * the provider owns later completion and must copy any needed request data.
 */
typedef struct FileSystemDeviceOps {
    FileSystemStatus (*open)(void *context, GuestProcess *process, const char *suffix,
                              const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action);
    FileSystemStatus (*dispatch)(void *context, void *device, FileSystemOperation operation,
                                  const FileSystemRequest *request, FileSystemReply *reply);
    void (*close)(void *context, void *device);
} FileSystemDeviceOps;

/* Registers file-backed sections with memory. Horizon permits a single
 * read-only or executable view of a section snapshot. Linux supports shared views.
 */
extern const RuntimeModule carafe_module_file_system;

/* Configure before opening files. Both roots must be absolute, existing directories.
 * The module copies roots and callback tables. An overlay registration is optional and unique.
 */
FileSystemStatus file_system_set_roots(RuntimeContext *runtime, const char *drive_c, const char *drive_z);
FileSystemStatus file_system_register_overlay(RuntimeContext *runtime, const FileSystemOverlayProvider *provider,
                                              void *context);
FileSystemStatus file_system_register_device(RuntimeContext *runtime, const char *prefix,
                                             const FileSystemDeviceOps *operations, void *context);

/* Detaches the matching provider before its context is destroyed. Detaching a
 * device closes that prefix's open objects before return. Existing disk handles
 * keep their resolved backing paths when the overlay is detached.
 */
FileSystemStatus file_system_unregister_overlay(RuntimeContext *runtime, void *context);
FileSystemStatus file_system_unregister_device(RuntimeContext *runtime, const char *prefix);

/* Translate NUL-terminated UTF-8 NT/DOS or host paths into a separate output buffer.
 * NT lookup uses on-disk spelling when fallback case lookup is needed. Reverse translation
 * selects the most specific configured root and emits a \??\ drive path.
 */
FileSystemStatus file_system_nt_to_host(RuntimeContext *runtime, GuestProcess *process, const char *path,
                                        bool modifying, char *out_path, size_t capacity);

/* Maps a native C: path to the exact spelling at a read layer (0 is writable).
 * Unrelated paths have only layer 0. from_read_layer also recognizes physical SD/RomFS paths.
 * Returns an errno value, with ENOENT indicating that the layer does not exist. */
int file_system_native_layer_path(RuntimeContext *runtime, const char *path, bool from_read_layer,
                                  unsigned layer, char *out_path, size_t capacity);

typedef enum FileSystemNativeLookupScope {
    FILE_SYSTEM_NATIVE_SCOPE_WRITABLE_FIRST = 0,
    FILE_SYSTEM_NATIVE_SCOPE_READ_LAYER = 1
} FileSystemNativeLookupScope;

typedef enum FileSystemNativeSymlinkMode {
    FILE_SYSTEM_NATIVE_FOLLOW_SYMLINKS = 0,
    FILE_SYSTEM_NATIVE_NO_FOLLOW = 1
} FileSystemNativeSymlinkMode;

typedef struct FileSystemNativeStatOptions {
    FileSystemNativeLookupScope scope;
    FileSystemNativeSymlinkMode symlink_mode;
    struct stat *out_info;
    char *out_resolved;
    size_t capacity;
} FileSystemNativeStatOptions;

/* Resolves a native path across writable and read layers, filling optional stat info
 * and resolved backing path. Returns 0 on success or -1 with errno set. */
int file_system_native_stat(RuntimeContext *runtime, const char *path,
                            const FileSystemNativeStatOptions *options);

/* Opens a native path for read-only access across writable and read layers.
 * Returns an owned POSIX file descriptor, or -1 with errno set (EISDIR for directories). */
int file_system_open_native_read(RuntimeContext *runtime, const char *path);

/* Resolves a romfs:/ path into out_type and maps the status to 0 or a POSIX errno value. */
int file_system_romfs_lookup_errno(char *path, size_t capacity, FileSystemNativeEntryType *out_type);
/* Returns the device root for a native C: layer, or the borrowed path for other volumes. */
const char *file_system_native_volume_path(const char *path);
FileSystemStatus file_system_host_to_nt(RuntimeContext *runtime, const char *path, char *out_path, size_t capacity);

typedef struct FileSystemDescriptor {
    int descriptor;
    uint32_t access;
    uint32_t options;
    uint16_t *name;
    size_t name_length;
} FileSystemDescriptor;

/* Duplicates an open disk descriptor after checking access and draining writes.
 * The caller owns the descriptor and optional UTF-16 NT name. */
FileSystemStatus file_system_export_descriptor(RuntimeContext *runtime, GuestProcess *process, ServerHandle handle,
                                               uint32_t required_access, bool include_name,
                                               FileSystemDescriptor *out_descriptor);

/* Copies an open disk object's host path without a terminator. Reports the required byte length
 * on success and FILE_SYSTEM_BUFFER_TOO_SMALL. Routed devices do not expose a path. */
FileSystemStatus file_system_copy_host_path(RuntimeContext *runtime, GuestProcess *process, ServerHandle handle,
                                            void *out_path, size_t capacity, size_t *out_length);

/* Both the direct API and the matching ServerBus opcode borrow native buffers for this call.
 * NULL process selects the runtime namespace. Handles are scoped to their opening process.
 * Offset sentinels select the handle cursor or EOF. Explicit offsets leave the cursor unchanged.
 * Enumeration resumes at the next match. A supplied UTF-16 mask replaces the saved mask.
 * Restart rewinds and retains the saved mask if no replacement mask is supplied.
 * Information reports transferred bytes, enumeration entry count, or open disposition.
 * The identity control takes a native ServerHandle and returns a uint32_t boolean.
 * Terminal results are written to immediate_result before return. The bridge
 * translates the result to the guest IOSB layout before any guest notifications.
 */
FileSystemStatus file_system_execute(RuntimeContext *runtime, GuestProcess *process, FileSystemOperation operation,
                                     const FileSystemRequest *request, FileSystemReply *reply);

#ifdef __cplusplus
}
#endif

#endif
