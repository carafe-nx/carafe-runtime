#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "file_system_internal.h"

#define SAVE_TIME_DIRECTORY "save:/carafe"
#define SAVE_TIME_INDEX SAVE_TIME_DIRECTORY "/file-times"

enum { TIME_BUCKETS = 4096, EARLIEST_FILE_TIME = 946684800, TIME_LINE_OVERHEAD = 32 };

typedef struct SaveTime {
    struct SaveTime *next;
    time_t modified;
    char key[];
} SaveTime;

static SaveTime *times[TIME_BUCKETS];
static pthread_mutex_t times_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint_fast64_t save_tree_generation;
static atomic_uint_fast64_t save_times_generation;
static atomic_uint_fast64_t committed;
static time_t wall_start;
static struct timespec monotonic_start;
static bool loaded;
static _Thread_local bool sidecar_io;

static void lock_times(void)
{
    if (pthread_mutex_lock(&times_mutex))
        abort();
}

static void unlock_times(void)
{
    if (pthread_mutex_unlock(&times_mutex))
        abort();
}

bool file_system_sidecar_io(void)
{
    return sidecar_io;
}

static time_t current_time(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return wall_start;
    return wall_start + (now.tv_sec - monotonic_start.tv_sec) - (now.tv_nsec < monotonic_start.tv_nsec);
}

static size_t time_bucket(const char *key)
{
    uint32_t hash = UINT32_C(2166136261);
    for (; *key; ++key)
        hash = (hash ^ (unsigned char)*key) * UINT32_C(16777619);
    return hash % TIME_BUCKETS;
}

static SaveTime **time_slot(const char *key)
{
    SaveTime **slot = &times[time_bucket(key)];
    while (*slot && strcmp((*slot)->key, key))
        slot = &(*slot)->next;
    return slot;
}

static SaveTime *new_time(const char *key, const char *suffix, time_t value)
{
    size_t length = strlen(key);
    size_t tail = strlen(suffix) + 1;
    SaveTime *entry = malloc(sizeof(*entry) + length + tail);
    if (entry) {
        memcpy(entry->key, key, length);
        memcpy(entry->key + length, suffix, tail);
        entry->modified = value;
        entry->next = NULL;
    }
    return entry;
}

static int set_time(const char *key, time_t value)
{
    SaveTime **slot = time_slot(key);
    if (!*slot)
        *slot = new_time(key, "", value);
    if (!*slot)
        return ENOMEM;
    (*slot)->modified = value;
    return 0;
}

static int set_parent(const char *key, time_t value)
{
    const char *leaf = strrchr(key, '/');
    if (!leaf || leaf == key)
        return 0;
    char parent[FILE_SYSTEM_PATH_CAPACITY];
    size_t length = (size_t)(leaf - key);
    if (length >= sizeof(parent))
        return ENAMETOOLONG;
    memcpy(parent, key, length);
    parent[length] = '\0';
    return set_time(parent, value);
}

int file_system_set_time(const char *key, const time_t *value, bool touch_parent)
{
    lock_times();
    time_t now = current_time();
    int error = set_time(key, value ? *value : now);
    if (!error && touch_parent)
        error = set_parent(key, now);
    atomic_fetch_add(&save_times_generation, 1);
    unlock_times();
    return error;
}

int file_system_remove_time(const char *key)
{
    lock_times();
    SaveTime **slot = time_slot(key);
    if (*slot) {
        SaveTime *removed = *slot;
        *slot = removed->next;
        free(removed);
    }
    int error = set_parent(key, current_time());
    atomic_fetch_add(&save_times_generation, 1);
    unlock_times();
    return error;
}

static bool under_path(const char *key, const char *prefix, size_t length)
{
    return !strncmp(key, prefix, length) && (!key[length] || key[length] == '/');
}

static void free_times(SaveTime *entry)
{
    while (entry) {
        SaveTime *next = entry->next;
        free(entry);
        entry = next;
    }
}

int file_system_move_times(const char *from, const char *to)
{
    size_t from_length = strlen(from);
    size_t to_length = strlen(to);
    SaveTime *moved = NULL;
    lock_times();
    for (size_t index = 0; index < TIME_BUCKETS; ++index) {
        for (SaveTime *entry = times[index]; entry; entry = entry->next) {
            if (!under_path(entry->key, from, from_length))
                continue;
            SaveTime *copy = new_time(to, entry->key + from_length, entry->modified);
            if (!copy) {
                free_times(moved);
                unlock_times();
                return ENOMEM;
            }
            copy->next = moved;
            moved = copy;
        }
    }
    for (size_t index = 0; index < TIME_BUCKETS; ++index) {
        for (SaveTime **slot = &times[index]; *slot;) {
            SaveTime *entry = *slot;
            if (under_path(entry->key, from, from_length) || under_path(entry->key, to, to_length)) {
                *slot = entry->next;
                free(entry);
            } else {
                slot = &entry->next;
            }
        }
    }
    while (moved) {
        SaveTime *entry = moved;
        moved = moved->next;
        SaveTime **bucket = &times[time_bucket(entry->key)];
        entry->next = *bucket;
        *bucket = entry;
    }
    time_t now = current_time();
    int error = set_parent(from, now);
    if (!error)
        error = set_parent(to, now);
    atomic_fetch_add(&save_times_generation, 1);
    unlock_times();
    return error;
}

void file_system_apply_time(const char *key, struct stat *info)
{
    if (info->st_mtime >= EARLIEST_FILE_TIME && info->st_ctime >= EARLIEST_FILE_TIME &&
        info->st_atime >= EARLIEST_FILE_TIME)
        return;
    lock_times();
    SaveTime *entry = key ? *time_slot(key) : NULL;
    time_t value = entry ? entry->modified : wall_start;
    if (info->st_mtime < EARLIEST_FILE_TIME)
        info->st_mtime = value;
    if (info->st_ctime < EARLIEST_FILE_TIME)
        info->st_ctime = value;
    if (info->st_atime < EARLIEST_FILE_TIME)
        info->st_atime = value;
    unlock_times();
}

static RuntimeStatus read_index(void)
{
    FILE *file = fopen(SAVE_TIME_INDEX, "r");
    if (!file)
        return errno == ENOENT ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
    char line[FILE_SYSTEM_PATH_CAPACITY + TIME_LINE_OVERHEAD];
    RuntimeStatus status = RUNTIME_STATUS_OK;
    while (fgets(line, sizeof(line), file)) {
        char *end;
        errno = 0;
        long long value = strtoll(line, &end, 10);
        if (errno || end == line || *end != '\t' || end[1] != '/' || value < EARLIEST_FILE_TIME ||
            (long long)(time_t)value != value)
            continue;
        char *key = end + 1;
        key[strcspn(key, "\r\n")] = '\0';
        if (set_time(key, (time_t)value)) {
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
            break;
        }
    }
    bool failed = ferror(file);
    if (fclose(file) || failed)
        status = RUNTIME_STATUS_IO_ERROR;
    return status;
}

static void clear_times(void)
{
    for (size_t index = 0; index < TIME_BUCKETS; ++index) {
        free_times(times[index]);
        times[index] = NULL;
    }
}

RuntimeStatus file_system_load_times(void)
{
    lock_times();
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!loaded) {
        time_t now = time(NULL);
        wall_start = now >= EARLIEST_FILE_TIME ? now : EARLIEST_FILE_TIME;
        if (clock_gettime(CLOCK_MONOTONIC, &monotonic_start))
            status = RUNTIME_STATUS_IO_ERROR;
        if (status == RUNTIME_STATUS_OK) {
            sidecar_io = true;
            status = read_index();
            sidecar_io = false;
        }
#ifdef __SWITCH__
        if (status == RUNTIME_STATUS_OK)
            status = file_system_install_time_device();
#endif
        loaded = status == RUNTIME_STATUS_OK;
        if (!loaded)
            clear_times();
    }
    unlock_times();
    return status;
}

void file_system_release_times(void)
{
#ifdef __SWITCH__
    file_system_restore_time_device();
#endif
    lock_times();
    clear_times();
    loaded = false;
    atomic_store(&committed, atomic_fetch_add(&save_times_generation, 1) + 1);
    unlock_times();
}

static RuntimeStatus write_index(void)
{
    if (mkdir(SAVE_TIME_DIRECTORY, 0777) && errno != EEXIST)
        return RUNTIME_STATUS_IO_ERROR;
    FILE *file = fopen(SAVE_TIME_INDEX, "w");
    if (!file)
        return RUNTIME_STATUS_IO_ERROR;
    bool written = true;
    for (size_t index = 0; written && index < TIME_BUCKETS; ++index) {
        for (SaveTime *entry = times[index]; entry; entry = entry->next) {
            if (fprintf(file, "%lld\t%s\n", (long long)entry->modified, entry->key) < 0) {
                written = false;
                break;
            }
        }
    }
    return fclose(file) || !written ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

uint64_t file_system_times_generation(void)
{
    return atomic_load(&save_times_generation);
}

void file_system_note_save_tree_change(void)
{
    atomic_fetch_add(&save_tree_generation, 1);
}

uint64_t file_system_tree_generation(const char *path)
{
    if (!strncmp(path, "save:/", sizeof("save:/") - 1))
        return atomic_load(&save_tree_generation);
#ifdef __SWITCH__
    if (!strncmp(path, "sdmc:/", sizeof("sdmc:/") - 1))
        return file_system_sd_tree_generation();
#endif
    return 0;
}

bool file_system_times_pending(void)
{
    return atomic_load(&committed) != file_system_times_generation();
}

RuntimeStatus file_system_commit_times(FileSystemSaveCommit commit, void *context)
{
    lock_times();
    uint64_t snapshot = file_system_times_generation();
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (snapshot != atomic_load(&committed)) {
        sidecar_io = true;
        status = write_index();
        sidecar_io = false;
    }
    unlock_times();
    if (status == RUNTIME_STATUS_OK && commit)
        status = commit(context);
    if (status == RUNTIME_STATUS_OK)
        atomic_store(&committed, snapshot);
    return status;
}
