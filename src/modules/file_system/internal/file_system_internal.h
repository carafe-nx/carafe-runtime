#ifndef CARAFE_FILE_SYSTEM_INTERNAL_H
#define CARAFE_FILE_SYSTEM_INTERNAL_H

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>

#include "file_system.h"

#ifdef __SWITCH__
#include <switch.h>
#include "save_worker.h"
#include "horizon_entry.h"
#endif

#define FILE_SYSTEM_SWITCH_SD_DRIVE_C "sdmc:/switch/wine/drive_c"
#define FILE_SYSTEM_SWITCH_ROMFS_DRIVE_C "romfs:/switch/wine/drive_c"
#define FILE_SYSTEM_SWITCH_RESOURCE_ROOT "romfs:/switch/wine/share/wine"

enum {
    FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT = 2,
    FILE_SYSTEM_STAT_SLOTS = 2048,
    FILE_SYSTEM_READ_SLOTS = 32,
    FILE_SYSTEM_READ_BLOCK = 128 * 1024,
    FILE_SYSTEM_DIRECT_IO = 2 * FILE_SYSTEM_READ_BLOCK,
    FILE_SYSTEM_DIRECT_WRITE = 64 * 1024,
    FILE_SYSTEM_WRITE_CAPACITY = 1024 * 1024,
    FILE_SYSTEM_GAME_PAK_MISSED_CAPACITY = 32,
    FILE_SYSTEM_GAME_PAK_MAX_PROBE_DEPTH = 4
};

typedef struct FileSystemDeviceRoute {
    struct FileSystemDeviceRoute *next;
    char *prefix;
    size_t length;
    FileSystemDeviceOps operations;
    void *context;
} FileSystemDeviceRoute;

typedef struct FileSystemRangeLock {
    struct FileSystemRangeLock *next;
    uint64_t start;
    uint64_t end;
    uint32_t key;
    bool exclusive;
} FileSystemRangeLock;

typedef struct FileSystemOpenFile {
    struct FileSystemOpenFile *next;
    GuestProcess *process;
    ServerHandle handle;
    uint32_t access;
    uint32_t share;
    uint32_t options;
    int descriptor;
    int descriptor_mode;
    bool descriptor_suspended;
    off_t descriptor_offset;
    char *path;
    char *pending_delete;
    FileSystemIdentity identity;
    uint64_t position;
    DIR *directory;
    DIR *lower_directory;
    char *lower_directory_path;
    bool layered_directory;
    bool directory_exhausted;
    uint16_t *mask;
    size_t mask_length;
    unsigned directory_dots;
    bool enumeration_started;
    FileSystemRangeLock *locks;
    FileSystemDeviceRoute *route;
    void *device;
    struct GamePak *pak;
    uint32_t pak_entry_index;
    bool pak_is_dir;
    uint32_t pak_dir_cursor;
    uint32_t pak_current_child;
    bool pak_dir_exhausted;
} FileSystemOpenFile;

typedef struct FileSystemReadBlock {
    const FileSystemOpenFile *file;
    uint64_t offset;
    uint64_t generation;
    size_t size;
    unsigned char *data;
} FileSystemReadBlock;

typedef struct FileSystemStatEntry {
    char *path;
    struct stat value;
    FileSystemNativeEntryType type;
    bool has_stat;
    bool missing_casefolded;
    uint64_t generation;
    uint64_t stat_generation;
} FileSystemStatEntry;

typedef struct FileSystemSectionBacking FileSystemSectionBacking;

typedef struct FileSystemState {
    struct FileSystemState *next;
    RuntimeContext *runtime;
    char *drive_c;
    char *drive_z;
    const char *drive_c_read_layers[FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT];
    const char *resource_root;
    FileSystemOverlayProvider overlay;
    void *overlay_context;
    FileSystemDeviceRoute *routes;
    FileSystemOpenFile *files;
    ServerHandle next_handle;
    FileSystemStatEntry stats[FILE_SYSTEM_STAT_SLOTS];
    FileSystemReadBlock reads[FILE_SYSTEM_READ_SLOTS];
    size_t read_victim;
    const FileSystemOpenFile *write_file;
    uint64_t write_offset;
    size_t write_size;
    unsigned char *write_data;
    bool save_dirty;
    uint64_t save_dirty_since;
    uint64_t save_last_change;
    uint64_t save_dirty_bytes;
    uint64_t save_observed_generation;
    bool staging_title_save;
#ifdef __SWITCH__
    FileSystemSaveWorker save_worker;
#endif
    FileSystemSectionBacking *sections;
    size_t writable_section_count;
    struct GamePak *game_pak;
    bool game_pak_probed;
    const char *game_pak_layers[FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT];
    uint64_t game_pak_missed_hashes[FILE_SYSTEM_GAME_PAK_MISSED_CAPACITY];
    size_t game_pak_missed_cursor;
    size_t game_pak_missed_count;
} FileSystemState;

RuntimeStatus file_system_start(RuntimeContext *runtime);
void file_system_stop(RuntimeContext *runtime);
void file_system_process_exited(RuntimeContext *runtime, GuestProcess *process);
FileSystemState *file_system_lock_state(RuntimeContext *runtime);
void file_system_unlock_state(void);
RuntimeStatus file_system_register_handlers(ServerBus *bus);
RuntimeStatus file_system_register_backing(RuntimeContext *runtime);
FileSystemStatus file_system_reverse_path(FileSystemState *state, const char *path, char *output, size_t capacity);
bool file_system_has_section(const FileSystemState *state, const FileSystemOpenFile *file);
FileSystemStatus file_system_prepare_save_parent(FileSystemState *state, GuestProcess *process, const char *path);
void file_system_ensure_game_pak_locked(FileSystemState *state);
void file_system_release_game_pak_locked(FileSystemState *state);
bool file_system_drive_c_relative(const FileSystemState *state, const char *path, char *out_relative, size_t capacity);
bool file_system_is_whited_out(FileSystemState *state, const char *relative, bool *out_parent_opaque);
FileSystemStatus file_system_create_whiteout(FileSystemState *state, const char *relative);
void file_system_remove_whiteout(FileSystemState *state, const char *relative, bool is_directory);
bool file_system_pak_lookup_relative(FileSystemState *state, const char *relative, uint32_t *out_entry_index);
bool file_system_pak_is_opaque_dir(FileSystemState *state, const char *save_dir_path);
bool file_system_pak_entry_shadowed(FileSystemState *state, const char *save_dir_path, const char *name);
bool file_system_pak_entry_whited_out(FileSystemState *state, const char *save_dir_path, const char *name);

FileSystemStatus file_system_status_from_errno(int error);
static inline int file_system_directory_error(int error)
{
#ifdef __SWITCH__
    if (error == ENOENT)
        return 0;
#endif
    return error;
}
RuntimeStatus file_system_status_to_runtime(FileSystemStatus status);
FileSystemStatus file_system_resolve_path(FileSystemState *state, GuestProcess *process, const char *path,
                                          bool modifying, char *out_path, size_t capacity);
FileSystemStatus file_system_lower_directory(FileSystemState *state, const char *path, char *output, size_t capacity);
FileSystemStatus file_system_close_lower_directory(FileSystemOpenFile *file);
const char *file_system_nt_namespace(const char *path);
bool file_system_path_absolute(const char *path);
bool file_system_utf8_equal(const char *first, const char *second);
bool file_system_utf8_prefix(const char *path, const char *prefix, const char **out_suffix);
bool file_system_valid_utf8(const char *text);
bool file_system_utf8_to_lower(const char *text, char *out_text, size_t capacity, size_t *out_length);
bool file_system_utf8_to_utf16(const char *text, uint16_t *out_text, size_t capacity, size_t *out_length);
uint32_t file_system_uppercase(uint32_t character);
uint32_t file_system_lowercase(uint32_t character);
uint32_t file_system_utf8_case_hash(const char *text, uint32_t seed);
bool file_system_section_stat_is_live(const FileSystemState *state, const char *path, const struct stat *info);

FileSystemDeviceRoute *file_system_route(FileSystemState *state, const char *path, const char **out_suffix);
FileSystemStatus file_system_register_builtin_devices(RuntimeContext *runtime);
void file_system_destroy_routes(FileSystemState *state);

uint32_t file_system_map_access(uint32_t access);
FileSystemOpenFile *file_system_find_open(FileSystemState *state, GuestProcess *process, ServerHandle handle);
FileSystemIdentity file_system_identity(const struct stat *info);
void file_system_make_info(const struct stat *info, FileSystemInfo *out_info);
bool file_system_identity_equal(FileSystemIdentity first, FileSystemIdentity second);
bool file_system_same_file(const FileSystemOpenFile *first, const FileSystemOpenFile *second);
FileSystemStatus file_system_check_sharing(const FileSystemState *state, const FileSystemOpenFile *file);
bool file_system_range_conflict(const FileSystemState *state, const FileSystemOpenFile *file,
                                uint64_t offset, uint64_t size, uint32_t key, bool writing, bool locking);
FileSystemStatus file_system_lock_range(FileSystemState *state, FileSystemOpenFile *file,
                                        const FileSystemRequest *request);
FileSystemStatus file_system_unlock_range(FileSystemOpenFile *file, const FileSystemRequest *request);
void file_system_release_locks(FileSystemOpenFile *file);
FileSystemStatus file_system_enumerate(FileSystemState *state, FileSystemOpenFile *file,
                                       const FileSystemRequest *request, uint64_t *out_count);
FileSystemStatus file_system_close_file(FileSystemState *state, FileSystemOpenFile **slot, bool force);
FileSystemStatus file_system_dispatch(FileSystemState *state, GuestProcess *process, FileSystemOperation operation,
                                      const FileSystemRequest *request, FileSystemReply *reply);

int file_system_cached_stat(FileSystemState *state, const char *path, struct stat *out_info);
FileSystemNativeEntryType file_system_cached_type(FileSystemState *state, const char *path, bool *missing_casefolded);
void file_system_cache_type(FileSystemState *state, const char *path, FileSystemNativeEntryType type,
                            bool missing_casefolded, uint64_t generation);
void file_system_invalidate_stats(FileSystemState *state);
void file_system_invalidate_path_stats(FileSystemState *state, const char *path);
void file_system_invalidate_file_stats(FileSystemState *state, const char *path, FileSystemIdentity identity);
void file_system_invalidate_reads(FileSystemState *state, const FileSystemOpenFile *file);
void file_system_note_mutation(FileSystemState *state, const char *path);
void file_system_note_save_write(FileSystemState *state, const char *path, uint64_t bytes);
typedef RuntimeStatus (*FileSystemSaveCommit)(void *context);
RuntimeStatus file_system_load_times(void);
void file_system_release_times(void);
RuntimeStatus file_system_commit_times(FileSystemSaveCommit commit, void *context);
bool file_system_times_pending(void);
uint64_t file_system_times_generation(void);
uint64_t file_system_tree_generation(const char *path);
void file_system_note_save_tree_change(void);
bool file_system_sidecar_io(void);
int file_system_set_time(const char *key, const time_t *value, bool touch_parent);
int file_system_remove_time(const char *key);
int file_system_move_times(const char *from, const char *to);
void file_system_apply_time(const char *key, struct stat *info);
#ifdef __SWITCH__
RuntimeStatus file_system_install_time_device(void);
void file_system_install_device_caches(void);
void file_system_restore_device_caches(void);
uint64_t file_system_sd_tree_generation(void);
uint64_t file_system_sd_data_generation(void);
void file_system_restore_time_device(void);
#endif
FileSystemStatus file_system_commit_save_locked(FileSystemState *state, FileSystemSaveCommit commit, void *context);
FileSystemStatus file_system_commit_mutations(FileSystemState *state);
#ifdef __SWITCH__
RuntimeStatus file_system_commit_save_device(void *context);
RuntimeStatus file_system_run_title_save_action(FileSystemSaveCommit action, void *context);
RuntimeStatus file_system_run_title_save_action_locked(FileSystemState *first, FileSystemSaveCommit action,
                                                      void *context, bool force);
FileSystemState *file_system_title_states_locked(void);
#endif
FileSystemStatus file_system_suspend_descriptor(FileSystemOpenFile *file);
FileSystemStatus file_system_resume_descriptor(FileSystemOpenFile *file);
void file_system_destroy_cache(FileSystemState *state);
FileSystemStatus file_system_native_read(int descriptor, uint64_t offset, void *buffer, size_t size,
                                          size_t *out_count);
FileSystemStatus file_system_cache_read(FileSystemState *state, const FileSystemOpenFile *file,
                                         uint64_t offset, void *buffer, size_t size, size_t *out_count);
FileSystemStatus file_system_cache_write(FileSystemState *state, const FileSystemOpenFile *file,
                                          uint64_t offset, const void *buffer, size_t size, size_t *out_count);
FileSystemStatus file_system_drain_writes(FileSystemState *state);
bool file_system_native_pak_lookup_locked(FileSystemState *state, const char *path, uint32_t *out_entry_index);
typedef FileSystemNativeEntryType (*FileSystemEntryTypeLookup)(RuntimeContext *runtime, const char *path);
void file_system_set_entry_type_lookup(FileSystemEntryTypeLookup lookup);

#endif
