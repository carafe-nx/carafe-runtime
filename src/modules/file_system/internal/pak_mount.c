#include <stdio.h>
#include <string.h>

#include "file_system_internal.h"
#include "game_pak.h"
#include "romfs_index.h"

static void reset_missed_cache(FileSystemState *state)
{
    memset(state->game_pak_missed_hashes, 0, sizeof(state->game_pak_missed_hashes));
    state->game_pak_missed_cursor = 0;
    state->game_pak_missed_count = 0;
}

static bool prefix_hash_is_missed(const FileSystemState *state, uint64_t hash)
{
    for (size_t index = 0; index < state->game_pak_missed_count; ++index) {
        if (state->game_pak_missed_hashes[index] == hash)
            return true;
    }
    return false;
}

static void record_missed_prefix(FileSystemState *state, uint64_t hash)
{
    state->game_pak_missed_hashes[state->game_pak_missed_cursor] = hash;
    state->game_pak_missed_cursor = (state->game_pak_missed_cursor + 1) % FILE_SYSTEM_GAME_PAK_MISSED_CAPACITY;
    if (state->game_pak_missed_count < FILE_SYSTEM_GAME_PAK_MISSED_CAPACITY)
        ++state->game_pak_missed_count;
}

static bool romfs_candidate_missing(const char *candidate)
{
    static const char romfs_prefix[] = "romfs:/";
    if (strncmp(candidate, romfs_prefix, sizeof(romfs_prefix) - 1) != 0)
        return false;
    FileSystemNativeEntryType entry_type = file_system_romfs_entry_type(candidate);
    return entry_type == FILE_SYSTEM_NATIVE_ENTRY_MISSING || entry_type == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
}

static bool format_pak_candidate(const char *root, const char *prefix, char *candidate, size_t capacity)
{
    size_t root_len = strlen(root);
    const char *root_sep = root_len && root[root_len - 1] != '/' ? "/" : "";
    const char *prefix_sep = prefix && *prefix ? "/" : "";
    const char *prefix_text = prefix ? prefix : "";
    int written = snprintf(candidate, capacity, "%s%s%s%sgame.pak", root, root_sep, prefix_text, prefix_sep);
    return written > 0 && (size_t)written < capacity;
}

static bool try_mount_pak_in_root(FileSystemState *state, const char *root, const char *prefix)
{
    char candidate[FILE_SYSTEM_PATH_CAPACITY];
    if (!format_pak_candidate(root, prefix, candidate, sizeof(candidate)))
        return false;
    if (romfs_candidate_missing(candidate))
        return false;
    GamePak *pak = NULL;
    if (game_pak_open(candidate, prefix, &pak) != RUNTIME_STATUS_OK)
        return false;
    state->game_pak = pak;
    return true;
}

static void try_mount_pak_in_layer(FileSystemState *state, const char *layer)
{
    static const char *const prefixes[] = {"", "game"};
    for (size_t index = 0; index < 2; ++index) {
        if (try_mount_pak_in_root(state, layer, prefixes[index]))
            return;
    }
}

static uint64_t hash_prefix_case_insensitive(const char *prefix)
{
    char lower[FILE_SYSTEM_PATH_CAPACITY];
    size_t lower_length = 0;
    if (file_system_utf8_to_lower(prefix, lower, sizeof(lower), &lower_length))
        return game_pak_fnv1a64(lower, lower_length);
    return game_pak_fnv1a64(prefix, strlen(prefix));
}

static bool format_dir_candidate(const char *root, const char *prefix, char *candidate, size_t capacity)
{
    size_t root_len = strlen(root);
    const char *root_sep = root_len && root[root_len - 1] != '/' ? "/" : "";
    int written = snprintf(candidate, capacity, "%s%s%s", root, root_sep, prefix);
    return written > 0 && (size_t)written < capacity;
}

static bool root_prefix_is_directory(FileSystemState *state, const char *root, const char *prefix)
{
    static const char romfs_prefix[] = "romfs:/";
    char candidate[FILE_SYSTEM_PATH_CAPACITY];
    if (!format_dir_candidate(root, prefix, candidate, sizeof(candidate)))
        return false;
    if (strncmp(candidate, romfs_prefix, sizeof(romfs_prefix) - 1) == 0)
        return file_system_romfs_entry_type(candidate) == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
    struct stat info;
    return file_system_cached_stat(state, candidate, &info) == 0 && S_ISDIR(info.st_mode);
}

static bool prefix_is_directory_anywhere(FileSystemState *state, const char *prefix)
{
    for (size_t index = 0; index < FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++index) {
        const char *layer = state->drive_c_read_layers[index];
        if (layer && root_prefix_is_directory(state, layer, prefix))
            return true;
    }
    return state->drive_c && root_prefix_is_directory(state, state->drive_c, prefix);
}

static bool try_mount_pak_at_prefix_locked(FileSystemState *state, const char *prefix)
{
    uint64_t hash = hash_prefix_case_insensitive(prefix);
    if (prefix_hash_is_missed(state, hash))
        return false;
    for (size_t index = 0; index < FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++index) {
        const char *layer = state->drive_c_read_layers[index];
        if (layer && try_mount_pak_in_root(state, layer, prefix))
            return true;
    }
    if (state->drive_c && try_mount_pak_in_root(state, state->drive_c, prefix))
        return true;
    record_missed_prefix(state, hash);
    return false;
}

static bool truncate_to_max_depth(char *prefix, size_t max_depth)
{
    size_t depth = 0;
    for (char *cursor = prefix; *cursor; ++cursor) {
        if (*cursor != '/')
            continue;
        ++depth;
        if (depth >= max_depth) {
            *cursor = '\0';
            return true;
        }
    }
    return false;
}

static void strip_last_component(char *prefix)
{
    char *last_slash = strrchr(prefix, '/');
    if (last_slash)
        *last_slash = '\0';
    else
        prefix[0] = '\0';
}

static void probe_game_pak_ancestors_locked(FileSystemState *state, const char *relative)
{
    if (!state || state->game_pak || !relative || !*relative)
        return;
    char prefix[FILE_SYSTEM_PATH_CAPACITY];
    size_t length = strlen(relative);
    if (length >= sizeof(prefix))
        return;
    memcpy(prefix, relative, length + 1);
    while (length > 0 && prefix[length - 1] == '/')
        prefix[--length] = '\0';
    bool truncated = truncate_to_max_depth(prefix, FILE_SYSTEM_GAME_PAK_MAX_PROBE_DEPTH);
    if (!truncated && *prefix && !prefix_is_directory_anywhere(state, prefix))
        strip_last_component(prefix);
    while (*prefix) {
        if (try_mount_pak_at_prefix_locked(state, prefix))
            return;
        strip_last_component(prefix);
    }
}

void file_system_release_game_pak_locked(FileSystemState *state)
{
    if (!state)
        return;
    if (state->game_pak) {
        game_pak_release(state->game_pak);
        state->game_pak = NULL;
    }
    state->game_pak_probed = false;
    memset(state->game_pak_layers, 0, sizeof(state->game_pak_layers));
    reset_missed_cache(state);
}

void file_system_ensure_game_pak_locked(FileSystemState *state)
{
    if (!state)
        return;
    if (state->game_pak_probed &&
        memcmp(state->game_pak_layers, state->drive_c_read_layers, sizeof(state->game_pak_layers)) == 0)
        return;
    if (state->game_pak) {
        game_pak_release(state->game_pak);
        state->game_pak = NULL;
    }
    reset_missed_cache(state);
    for (size_t index = 0; index < FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++index) {
        if (state->drive_c_read_layers[index]) {
            try_mount_pak_in_layer(state, state->drive_c_read_layers[index]);
            if (state->game_pak)
                break;
        }
    }
#ifdef __SWITCH__
    if (!state->game_pak) {
        GamePak *pak = NULL;
        if (game_pak_open("romfs:/game.pak", "game", &pak) == RUNTIME_STATUS_OK)
            state->game_pak = pak;
    }
#endif
    memcpy(state->game_pak_layers, state->drive_c_read_layers, sizeof(state->game_pak_layers));
    state->game_pak_probed = true;
}

bool file_system_pak_lookup_relative(FileSystemState *state, const char *relative, uint32_t *out_entry_index)
{
    file_system_ensure_game_pak_locked(state);
    if (!state->game_pak && relative && *relative)
        probe_game_pak_ancestors_locked(state, relative);
    if (!state->game_pak || !relative)
        return false;
    if (file_system_is_whited_out(state, relative, NULL))
        return false;
    const char *pak_path = NULL;
    if (!game_pak_strip_prefix(state->game_pak, relative, &pak_path))
        return false;
    return game_pak_lookup(state->game_pak, pak_path, out_entry_index);
}
