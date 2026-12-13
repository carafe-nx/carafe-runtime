#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <sys/iosupport.h>
#endif

#include "file_system_internal.h"
#include "game_pak.h"

enum {
    GAME_PAK_MAX_INDEX_BYTES = 256u * 1024u * 1024u,
    GAME_PAK_EXPORT_BUFFER_SIZE = 32u * 1024u
};

static const char GAME_PAK_MAGIC[8] = {'C', 'R', 'F', 'P', 'K', '0', '0', '1'};

struct GamePak {
    atomic_uint refcount;
    uint64_t pak_id;
    int descriptor;
    uint64_t file_size;
    char *mount_prefix;
    size_t mount_prefix_length;
    uint32_t entry_count;
    uint32_t string_table_size;
    uint32_t hash_bucket_count;
    GamePakEntry *entries;
    uint32_t *buckets;
    char *strings;
#ifdef __SWITCH__
    pthread_mutex_t read_mutex;
    struct GamePak *reg_next;
#endif
};

static atomic_uint_fast64_t next_pak_id = 1;

#ifdef __SWITCH__
typedef struct PakDeviceHandle {
    GamePak *pak;
    uint32_t entry_index;
    uint64_t position;
    uint64_t size;
} PakDeviceHandle;

static pthread_mutex_t pak_registry_mutex = PTHREAD_MUTEX_INITIALIZER;
static GamePak *pak_registry;
static pthread_once_t pak_device_once = PTHREAD_ONCE_INIT;
static int pak_device_error;

static void register_pak(GamePak *pak)
{
    if (pthread_mutex_lock(&pak_registry_mutex))
        abort();
    pak->reg_next = pak_registry;
    pak_registry = pak;
    if (pthread_mutex_unlock(&pak_registry_mutex))
        abort();
}

static void unregister_pak(GamePak *pak)
{
    if (pthread_mutex_lock(&pak_registry_mutex))
        abort();
    GamePak **slot = &pak_registry;
    while (*slot && *slot != pak)
        slot = &(*slot)->reg_next;
    if (*slot)
        *slot = pak->reg_next;
    if (pthread_mutex_unlock(&pak_registry_mutex))
        abort();
}

static GamePak *retain_pak_by_id(uint64_t id)
{
    if (pthread_mutex_lock(&pak_registry_mutex))
        abort();
    GamePak *found = NULL;
    for (GamePak *cur = pak_registry; cur; cur = cur->reg_next) {
        if (cur->pak_id == id) {
            found = game_pak_retain(cur);
            break;
        }
    }
    if (pthread_mutex_unlock(&pak_registry_mutex))
        abort();
    return found;
}

static int pak_dev_open(struct _reent *r, void *file_struct, const char *path, int flags, int mode)
{
    (void)mode;
    if ((flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0) {
        r->_errno = EROFS;
        return -1;
    }
    const char *cursor = strchr(path, ':');
    cursor = cursor ? cursor + 1 : path;
    while (*cursor == '/')
        ++cursor;
    char *slash = NULL;
    unsigned long long id = strtoull(cursor, &slash, 10);
    if (!slash || *slash != '/' || id == 0) {
        r->_errno = ENOENT;
        return -1;
    }
    char *end = NULL;
    unsigned long entry_index = strtoul(slash + 1, &end, 10);
    if (!end || *end != '\0' || end == slash + 1 || entry_index > UINT32_MAX) {
        r->_errno = ENOENT;
        return -1;
    }
    GamePak *pak = retain_pak_by_id((uint64_t)id);
    if (!pak) {
        r->_errno = ENOENT;
        return -1;
    }
    const GamePakEntry *entry = game_pak_entry(pak, (uint32_t)entry_index);
    if (!entry || entry->kind != GAME_PAK_ENTRY_FILE) {
        game_pak_release(pak);
        r->_errno = entry ? EISDIR : ENOENT;
        return -1;
    }
    PakDeviceHandle *handle = file_struct;
    handle->pak = pak;
    handle->entry_index = (uint32_t)entry_index;
    handle->position = 0;
    handle->size = entry->logical_size;
    return 0;
}

static int pak_dev_close(struct _reent *r, void *fd)
{
    (void)r;
    PakDeviceHandle *handle = fd;
    game_pak_release(handle->pak);
    handle->pak = NULL;
    return 0;
}

static ssize_t pak_dev_read(struct _reent *r, void *fd, char *ptr, size_t len)
{
    PakDeviceHandle *handle = fd;
    size_t count = 0;
    FileSystemStatus status = game_pak_read(handle->pak, handle->entry_index, handle->position, ptr, len, &count);
    if (status != FILE_SYSTEM_SUCCESS) {
        r->_errno = EIO;
        return -1;
    }
    handle->position += count;
    return (ssize_t)count;
}

static off_t pak_dev_seek(struct _reent *r, void *fd, off_t pos, int dir)
{
    PakDeviceHandle *handle = fd;
    int64_t base = 0;
    switch (dir) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = (int64_t)handle->position;
        break;
    case SEEK_END:
        base = (int64_t)handle->size;
        break;
    default:
        r->_errno = EINVAL;
        return -1;
    }
    int64_t delta = (int64_t)pos;
    if ((delta < 0 && -delta > base) || (delta > 0 && delta > INT64_MAX - base)) {
        r->_errno = EINVAL;
        return -1;
    }
    handle->position = (uint64_t)(base + delta);
    return (off_t)handle->position;
}

static int pak_dev_fstat(struct _reent *r, void *fd, struct stat *st)
{
    (void)r;
    PakDeviceHandle *handle = fd;
    game_pak_stat_entry(handle->pak, handle->entry_index, st);
    return 0;
}

static void install_pak_device(void)
{
    static const devoptab_t ops = {
        .name = "pak",
        .structSize = sizeof(PakDeviceHandle),
        .open_r = pak_dev_open,
        .close_r = pak_dev_close,
        .read_r = pak_dev_read,
        .seek_r = pak_dev_seek,
        .fstat_r = pak_dev_fstat
    };
    if (AddDevice(&ops) < 0)
        pak_device_error = errno ? errno : ENFILE;
}
#endif

static uint32_t read_u32_le(const unsigned char *bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static uint64_t read_u64_le(const unsigned char *bytes)
{
    return (uint64_t)read_u32_le(bytes) |
           ((uint64_t)read_u32_le(bytes + 4) << 32);
}

static void decode_header(const unsigned char *bytes, GamePakHeader *header)
{
    memcpy(header->magic, bytes, 8);
    header->version = read_u32_le(bytes + 8);
    header->flags = read_u32_le(bytes + 12);
    header->block_size = read_u32_le(bytes + 16);
    header->entry_count = read_u32_le(bytes + 20);
    header->string_table_size = read_u32_le(bytes + 24);
    header->hash_bucket_count = read_u32_le(bytes + 28);
    header->index_offset = read_u64_le(bytes + 32);
    header->index_size = read_u64_le(bytes + 40);
    header->data_offset = read_u64_le(bytes + 48);
    header->index_crc32 = read_u32_le(bytes + 56);
    header->reserved = read_u32_le(bytes + 60);
}

static void decode_entry(const unsigned char *bytes, GamePakEntry *entry)
{
    entry->parent_index = read_u32_le(bytes + 0);
    entry->first_child = read_u32_le(bytes + 4);
    entry->child_count = read_u32_le(bytes + 8);
    entry->name_offset = read_u32_le(bytes + 12);
    entry->name_length = read_u32_le(bytes + 16);
    entry->key_offset = read_u32_le(bytes + 20);
    entry->key_length = read_u32_le(bytes + 24);
    entry->kind = read_u32_le(bytes + 28);
    entry->compression = read_u32_le(bytes + 32);
    entry->reserved = read_u32_le(bytes + 36);
    entry->data_offset = read_u64_le(bytes + 40);
    entry->logical_size = read_u64_le(bytes + 48);
    entry->hash = read_u64_le(bytes + 56);
}

uint32_t game_pak_crc32(const void *data, size_t size)
{
    static const uint32_t polynomial = UINT32_C(0xedb88320);
    const unsigned char *bytes = data;
    uint32_t crc = UINT32_C(0xffffffff);
    for (size_t index = 0; index < size; ++index) {
        crc ^= bytes[index];
        for (unsigned bit = 0; bit < 8; ++bit) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (polynomial & mask);
        }
    }
    return ~crc;
}

uint64_t game_pak_fnv1a64(const void *data, size_t size)
{
    static const uint64_t offset_basis = UINT64_C(14695981039346656037);
    static const uint64_t prime = UINT64_C(1099511628211);
    const unsigned char *bytes = data;
    uint64_t hash = offset_basis;
    for (size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= prime;
    }
    return hash;
}

static FileSystemStatus read_descriptor_at(int descriptor, uint64_t offset, void *buffer, size_t size,
                                           size_t *out_done)
{
    *out_done = 0;
#ifdef __SWITCH__
    FileSystemStatus status = file_system_native_read(descriptor, offset, buffer, size, out_done);
    if (status == FILE_SYSTEM_SUCCESS && *out_done < size)
        return FILE_SYSTEM_IO_DEVICE_ERROR;
    return status;
#else
    size_t done = 0;
    while (done < size) {
        ssize_t count = pread(descriptor, (unsigned char *)buffer + done, size - done, (off_t)(offset + done));
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return file_system_status_from_errno(errno);
        }
        if (count == 0)
            return FILE_SYSTEM_IO_DEVICE_ERROR;
        done += (size_t)count;
    }
    *out_done = done;
    return FILE_SYSTEM_SUCCESS;
#endif
}

static bool pread_exact(int descriptor, void *buffer, size_t size, uint64_t offset)
{
    if (offset > (uint64_t)INT64_MAX || size > (size_t)INT64_MAX - offset)
        return false;
    size_t done = 0;
    return read_descriptor_at(descriptor, offset, buffer, size, &done) == FILE_SYSTEM_SUCCESS && done == size;
}

static bool valid_header(const GamePakHeader *header, uint64_t file_size)
{
    if (memcmp(header->magic, GAME_PAK_MAGIC, sizeof(GAME_PAK_MAGIC)) != 0)
        return false;
    if (header->version != GAME_PAK_VERSION || header->flags != 0 || header->entry_count == 0)
        return false;
    if (header->hash_bucket_count < 2 ||
        (header->hash_bucket_count & (header->hash_bucket_count - 1)) != 0 ||
        header->hash_bucket_count <= header->entry_count)
        return false;
    uint64_t entries_bytes = (uint64_t)header->entry_count * sizeof(GamePakEntry);
    uint64_t buckets_bytes = (uint64_t)header->hash_bucket_count * sizeof(uint32_t);
    if (entries_bytes > UINT64_MAX - buckets_bytes)
        return false;
    uint64_t table_bytes = entries_bytes + buckets_bytes;
    if (table_bytes > UINT64_MAX - (uint64_t)header->string_table_size)
        return false;
    if (table_bytes + (uint64_t)header->string_table_size != header->index_size)
        return false;
    if (header->index_offset < sizeof(GamePakHeader) || header->index_offset > file_size)
        return false;
    if (header->index_size > file_size - header->index_offset)
        return false;
    if (header->index_size > GAME_PAK_MAX_INDEX_BYTES || header->index_size > SIZE_MAX)
        return false;
    if (header->data_offset > file_size)
        return false;
    return true;
}

static bool valid_entries(const GamePak *pak, const GamePakHeader *header)
{
    if (pak->entries[0].kind != GAME_PAK_ENTRY_DIR || pak->entries[0].parent_index != GAME_PAK_NO_PARENT)
        return false;
    for (uint32_t index = 0; index < pak->entry_count; ++index) {
        const GamePakEntry *entry = &pak->entries[index];
        if (entry->kind != GAME_PAK_ENTRY_FILE && entry->kind != GAME_PAK_ENTRY_DIR)
            return false;
        if (entry->compression != GAME_PAK_COMPRESSION_NONE)
            return false;
        if (index > 0) {
            if (entry->parent_index >= pak->entry_count || entry->parent_index == index)
                return false;
            if (pak->entries[entry->parent_index].kind != GAME_PAK_ENTRY_DIR)
                return false;
        }
        if ((uint64_t)entry->name_offset + entry->name_length > pak->string_table_size)
            return false;
        if ((uint64_t)entry->key_offset + entry->key_length > pak->string_table_size)
            return false;
        if (entry->kind == GAME_PAK_ENTRY_DIR) {
            if (entry->first_child > pak->entry_count ||
                entry->child_count > pak->entry_count - entry->first_child)
                return false;
            for (uint32_t offset = 0; offset < entry->child_count; ++offset) {
                uint32_t child = entry->first_child + offset;
                if (child == 0 || pak->entries[child].parent_index != index)
                    return false;
            }
        } else {
            if (entry->data_offset < header->data_offset || entry->data_offset > pak->file_size)
                return false;
            if (entry->logical_size > pak->file_size - entry->data_offset)
                return false;
        }
    }
    bool has_empty = false;
    for (uint32_t slot = 0; slot < pak->hash_bucket_count; ++slot) {
        if (pak->buckets[slot] == GAME_PAK_EMPTY_BUCKET)
            has_empty = true;
        else if (pak->buckets[slot] >= pak->entry_count)
            return false;
    }
    return has_empty;
}

static void free_pak(GamePak *pak)
{
    if (!pak)
        return;
#ifdef __SWITCH__
    if (pak->pak_id)
        unregister_pak(pak);
    pthread_mutex_destroy(&pak->read_mutex);
#endif
    if (pak->descriptor >= 0)
        close(pak->descriptor);
    free(pak->mount_prefix);
    free(pak->entries);
    free(pak->buckets);
    free(pak->strings);
    free(pak);
}

RuntimeStatus game_pak_open(const char *path, const char *mount_prefix, GamePak **out_pak)
{
    if (!path || !out_pak)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_pak = NULL;
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0)
        return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
    struct stat info;
    if (fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < (off_t)sizeof(GamePakHeader)) {
        close(descriptor);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    uint64_t file_size = (uint64_t)info.st_size;
    unsigned char header_bytes[sizeof(GamePakHeader)];
    if (!pread_exact(descriptor, header_bytes, sizeof(header_bytes), 0)) {
        close(descriptor);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    GamePakHeader header;
    decode_header(header_bytes, &header);
    if (!valid_header(&header, file_size)) {
        close(descriptor);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    unsigned char *index_buffer = malloc((size_t)header.index_size);
    if (!index_buffer) {
        close(descriptor);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (!pread_exact(descriptor, index_buffer, (size_t)header.index_size, header.index_offset) ||
        game_pak_crc32(index_buffer, (size_t)header.index_size) != header.index_crc32) {
        free(index_buffer);
        close(descriptor);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    GamePak *pak = calloc(1, sizeof(*pak));
    if (!pak) {
        free(index_buffer);
        close(descriptor);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    atomic_init(&pak->refcount, 1);
    pak->descriptor = descriptor;
    pak->file_size = file_size;
    pak->entry_count = header.entry_count;
    pak->string_table_size = header.string_table_size;
    pak->hash_bucket_count = header.hash_bucket_count;
#ifdef __SWITCH__
    if (pthread_mutex_init(&pak->read_mutex, NULL)) {
        free(index_buffer);
        close(descriptor);
        free(pak);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
#endif
    pak->mount_prefix = strdup(mount_prefix ? mount_prefix : "");
    pak->mount_prefix_length = pak->mount_prefix ? strlen(pak->mount_prefix) : 0;
    pak->entries = malloc((size_t)header.entry_count * sizeof(*pak->entries));
    pak->buckets = malloc((size_t)header.hash_bucket_count * sizeof(*pak->buckets));
    pak->strings = malloc((size_t)header.string_table_size + 1);
    if (!pak->mount_prefix || !pak->entries || !pak->buckets || !pak->strings) {
        free(index_buffer);
        free_pak(pak);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    const unsigned char *cursor = index_buffer;
    for (uint32_t index = 0; index < header.entry_count; ++index) {
        decode_entry(cursor, &pak->entries[index]);
        cursor += sizeof(GamePakEntry);
    }
    for (uint32_t slot = 0; slot < header.hash_bucket_count; ++slot) {
        pak->buckets[slot] = read_u32_le(cursor);
        cursor += sizeof(uint32_t);
    }
    if (header.string_table_size)
        memcpy(pak->strings, cursor, header.string_table_size);
    pak->strings[header.string_table_size] = '\0';
    free(index_buffer);

    if (!valid_entries(pak, &header)) {
        free_pak(pak);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    pak->pak_id = atomic_fetch_add_explicit(&next_pak_id, 1, memory_order_relaxed);
#ifdef __SWITCH__
    register_pak(pak);
#endif
    *out_pak = pak;
    return RUNTIME_STATUS_OK;
}

GamePak *game_pak_retain(GamePak *pak)
{
    if (!pak)
        return NULL;
    atomic_fetch_add_explicit(&pak->refcount, 1, memory_order_relaxed);
    return pak;
}

void game_pak_release(GamePak *pak)
{
    if (!pak)
        return;
    if (atomic_fetch_sub_explicit(&pak->refcount, 1, memory_order_acq_rel) == 1)
        free_pak(pak);
}

void game_pak_close(GamePak *pak)
{
    game_pak_release(pak);
}

#ifdef __SWITCH__
int game_pak_open_fd(GamePak *pak, uint32_t entry_index)
{
    if (!pak) {
        errno = EINVAL;
        return -1;
    }
    int err = pthread_once(&pak_device_once, install_pak_device);
    if (err || pak_device_error) {
        errno = err ? err : pak_device_error;
        return -1;
    }
    char uri[64];
    snprintf(uri, sizeof(uri), "pak:/%llu/%u", (unsigned long long)pak->pak_id, entry_index);
    return open(uri, O_RDONLY);
}
#else
int game_pak_export_host_fd(const GamePak *pak, uint32_t entry_index)
{
    if (!pak) {
        errno = EINVAL;
        return -1;
    }
    char temp_path[] = "/tmp/carafe-pak-fd-XXXXXX";
    int fd = mkstemp(temp_path);
    if (fd < 0)
        return -1;
    unlink(temp_path);
    unsigned char *buffer = malloc(GAME_PAK_EXPORT_BUFFER_SIZE);
    if (!buffer) {
        close(fd);
        errno = ENOMEM;
        return -1;
    }
    uint64_t offset = 0;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    for (;;) {
        size_t count = 0;
        status = game_pak_read(pak, entry_index, offset, buffer, GAME_PAK_EXPORT_BUFFER_SIZE, &count);
        if (status != FILE_SYSTEM_SUCCESS || count == 0)
            break;
        size_t written = 0;
        while (written < count) {
            ssize_t n = write(fd, buffer + written, count - written);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                status = FILE_SYSTEM_IO_DEVICE_ERROR;
                break;
            }
            written += (size_t)n;
        }
        if (status != FILE_SYSTEM_SUCCESS)
            break;
        offset += count;
    }
    free(buffer);
    if (status != FILE_SYSTEM_SUCCESS || lseek(fd, 0, SEEK_SET) == (off_t)-1) {
        close(fd);
        errno = EIO;
        return -1;
    }
    return fd;
}
#endif

const char *game_pak_mount_prefix(const GamePak *pak)
{
    return pak ? pak->mount_prefix : "";
}

bool game_pak_strip_prefix(const GamePak *pak, const char *relative_path, const char **out_pak_path)
{
    if (!pak || !relative_path || !out_pak_path)
        return false;
    if (!pak->mount_prefix_length) {
        *out_pak_path = relative_path;
        return true;
    }
    const char *suffix = NULL;
    if (!file_system_utf8_prefix(relative_path, pak->mount_prefix, &suffix))
        return false;
    if (*suffix && *suffix != '/')
        return false;
    *out_pak_path = *suffix == '/' ? suffix + 1 : suffix;
    return true;
}

bool game_pak_lookup(const GamePak *pak, const char *pak_path, uint32_t *out_index)
{
    if (!pak || !pak_path || !out_index)
        return false;
    if (!*pak_path) {
        *out_index = 0;
        return true;
    }
    char normalized[FILE_SYSTEM_PATH_CAPACITY];
    size_t length = 0;
    if (!file_system_utf8_to_lower(pak_path, normalized, sizeof(normalized), &length))
        return false;
    uint64_t hash = game_pak_fnv1a64(normalized, length);
    uint32_t mask = pak->hash_bucket_count - 1;
    uint32_t slot = (uint32_t)hash & mask;
    for (uint32_t probe = 0; probe < pak->hash_bucket_count; ++probe) {
        uint32_t index = pak->buckets[slot];
        if (index == GAME_PAK_EMPTY_BUCKET)
            return false;
        const GamePakEntry *entry = &pak->entries[index];
        if (entry->hash == hash && entry->key_length == length &&
            memcmp(pak->strings + entry->key_offset, normalized, length) == 0) {
            *out_index = index;
            return true;
        }
        slot = (slot + 1) & mask;
    }
    return false;
}

const GamePakEntry *game_pak_entry(const GamePak *pak, uint32_t index)
{
    if (!pak || index >= pak->entry_count)
        return NULL;
    return &pak->entries[index];
}

const char *game_pak_entry_name(const GamePak *pak, uint32_t index, size_t *out_length)
{
    if (!pak || index >= pak->entry_count)
        return NULL;
    const GamePakEntry *entry = &pak->entries[index];
    if (out_length)
        *out_length = entry->name_length;
    return pak->strings + entry->name_offset;
}

uint32_t game_pak_entry_count(const GamePak *pak)
{
    return pak ? pak->entry_count : 0;
}

FileSystemIdentity game_pak_identity(uint32_t entry_index)
{
    return (FileSystemIdentity){
        .volume = GAME_PAK_DEVICE_ID,
        .file = (uint64_t)entry_index + 1,
        .valid = true
    };
}

void game_pak_stat_entry(const GamePak *pak, uint32_t entry_index, struct stat *out_info)
{
    memset(out_info, 0, sizeof(*out_info));
    const GamePakEntry *entry = game_pak_entry(pak, entry_index);
    if (!entry)
        return;
    out_info->st_dev = (dev_t)GAME_PAK_DEVICE_ID;
    out_info->st_ino = (ino_t)(entry_index + 1);
    out_info->st_nlink = 1;
    if (entry->kind == GAME_PAK_ENTRY_DIR) {
        out_info->st_mode = S_IFDIR | 0555;
        out_info->st_size = 0;
    } else {
        out_info->st_mode = S_IFREG | 0444;
        out_info->st_size = (off_t)entry->logical_size;
    }
}

FileSystemStatus game_pak_read(const GamePak *pak, uint32_t entry_index, uint64_t offset,
                               void *buffer, size_t size, size_t *out_count)
{
    if (!out_count)
        return FILE_SYSTEM_INVALID_PARAMETER;
    *out_count = 0;
    const GamePakEntry *entry = game_pak_entry(pak, entry_index);
    if (!entry || entry->kind != GAME_PAK_ENTRY_FILE)
        return FILE_SYSTEM_INVALID_HANDLE;
    if (entry->compression != GAME_PAK_COMPRESSION_NONE)
        return FILE_SYSTEM_NOT_SUPPORTED;
    if (size == 0 || offset >= entry->logical_size)
        return FILE_SYSTEM_SUCCESS;
    if (!buffer)
        return FILE_SYSTEM_INVALID_PARAMETER;
    uint64_t remaining = entry->logical_size - offset;
    size_t to_read = size < remaining ? size : (size_t)remaining;
    uint64_t disk_offset = entry->data_offset + offset;
    if (disk_offset > (uint64_t)INT64_MAX || to_read > (size_t)INT64_MAX - disk_offset)
        return FILE_SYSTEM_INVALID_PARAMETER;
#ifdef __SWITCH__
    if (pthread_mutex_lock(&((GamePak *)pak)->read_mutex))
        return FILE_SYSTEM_IO_DEVICE_ERROR;
#endif
    size_t done = 0;
    FileSystemStatus status = read_descriptor_at(pak->descriptor, disk_offset, buffer, to_read, &done);
#ifdef __SWITCH__
    if (pthread_mutex_unlock(&((GamePak *)pak)->read_mutex))
        abort();
#endif
    if (status == FILE_SYSTEM_SUCCESS)
        *out_count = done;
    return status;
}
