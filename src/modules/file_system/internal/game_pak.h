#ifndef CARAFE_FILE_SYSTEM_GAME_PAK_H
#define CARAFE_FILE_SYSTEM_GAME_PAK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

#include "file_system.h"

enum {
    GAME_PAK_VERSION = 1,
    GAME_PAK_DEFAULT_BLOCK_SIZE = 65536,
    GAME_PAK_ENTRY_FILE = 1,
    GAME_PAK_ENTRY_DIR = 2,
    GAME_PAK_COMPRESSION_NONE = 0,
    GAME_PAK_NO_PARENT = UINT32_MAX,
    GAME_PAK_EMPTY_BUCKET = UINT32_MAX,
    GAME_PAK_DEVICE_ID = 0x43524650
};

typedef struct GamePakHeader {
    char magic[8];
    uint32_t version;
    uint32_t flags;
    uint32_t block_size;
    uint32_t entry_count;
    uint32_t string_table_size;
    uint32_t hash_bucket_count;
    uint64_t index_offset;
    uint64_t index_size;
    uint64_t data_offset;
    uint32_t index_crc32;
    uint32_t reserved;
} GamePakHeader;

typedef struct GamePakEntry {
    uint32_t parent_index;
    uint32_t first_child;
    uint32_t child_count;
    uint32_t name_offset;
    uint32_t name_length;
    uint32_t key_offset;
    uint32_t key_length;
    uint32_t kind;
    uint32_t compression;
    uint32_t reserved;
    uint64_t data_offset;
    uint64_t logical_size;
    uint64_t hash;
} GamePakEntry;

_Static_assert(sizeof(GamePakHeader) == 64, "GamePakHeader must be 64 bytes");
_Static_assert(sizeof(GamePakEntry) == 64, "GamePakEntry must be 64 bytes");

typedef struct GamePak GamePak;

RuntimeStatus game_pak_open(const char *path, const char *mount_prefix, GamePak **out_pak);
GamePak *game_pak_retain(GamePak *pak);
void game_pak_release(GamePak *pak);
void game_pak_close(GamePak *pak);
#ifdef __SWITCH__
int game_pak_open_fd(GamePak *pak, uint32_t entry_index);
#else
int game_pak_export_host_fd(const GamePak *pak, uint32_t entry_index);
#endif
const char *game_pak_mount_prefix(const GamePak *pak);
bool game_pak_strip_prefix(const GamePak *pak, const char *relative_path, const char **out_pak_path);
bool game_pak_lookup(const GamePak *pak, const char *pak_path, uint32_t *out_index);
const GamePakEntry *game_pak_entry(const GamePak *pak, uint32_t index);
const char *game_pak_entry_name(const GamePak *pak, uint32_t index, size_t *out_length);
uint32_t game_pak_entry_count(const GamePak *pak);
FileSystemIdentity game_pak_identity(uint32_t entry_index);
void game_pak_stat_entry(const GamePak *pak, uint32_t entry_index, struct stat *out_info);
FileSystemStatus game_pak_read(const GamePak *pak, uint32_t entry_index, uint64_t offset,
                               void *buffer, size_t size, size_t *out_count);
uint64_t game_pak_fnv1a64(const void *data, size_t size);
uint32_t game_pak_crc32(const void *data, size_t size);

#endif
