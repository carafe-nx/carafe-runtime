#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_system_internal.h"
#include "game_pak.h"
#include "romfs_index.h"

static const char resource_device[] = "\\Device\\CarafeResources";

static bool separator(char character)
{
    return character == '/' || character == '\\';
}

const char *file_system_nt_namespace(const char *path)
{
    if (!strncmp(path, "\\??\\", 4) || !strncmp(path, "\\\\?\\", 4) || !strncmp(path, "\\\\.\\", 4))
        return path + 4;
    const char *suffix;
    if (file_system_utf8_prefix(path, "\\DosDevices\\", &suffix) ||
        file_system_utf8_prefix(path, "\\GLOBAL??\\", &suffix))
        return suffix;
    return path;
}

bool file_system_path_absolute(const char *path)
{
    if (!path || !*path)
        return false;
    if (path[0] == '/')
        return true;
#ifdef __SWITCH__
    const char *colon = strchr(path, ':');
    return colon && colon != path && colon[1] == '/' && !memchr(path, '/', (size_t)(colon - path));
#else
    return false;
#endif
}

static FileSystemStatus normalize_relative(const char *path, char *output, size_t capacity)
{
    size_t used = 0;
    while (*path) {
        while (separator(*path))
            ++path;
        const char *start = path;
        while (*path && !separator(*path)) {
            unsigned char character = (unsigned char)*path;
            if (character < 32 || strchr(":*?\"<>|", character))
                return FILE_SYSTEM_NAME_INVALID;
            ++path;
        }
        size_t length = (size_t)(path - start);
        if (!length || (length == 1 && start[0] == '.'))
            continue;
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            if (!used)
                return FILE_SYSTEM_NAME_INVALID;
            while (used && output[used - 1] != '/')
                --used;
            if (used)
                --used;
            continue;
        }
        if (length + (used != 0) >= capacity - used)
            return FILE_SYSTEM_NAME_TOO_LONG;
        if (used)
            output[used++] = '/';
        memcpy(output + used, start, length);
        used += length;
    }
    output[used] = '\0';
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus append_component(char *path, size_t capacity, const char *name)
{
    size_t length = strlen(path);
    size_t name_length = strlen(name);
    bool add_slash = length && path[length - 1] != '/';
    if (name_length + add_slash >= capacity - length)
        return FILE_SYSTEM_NAME_TOO_LONG;
    if (add_slash)
        path[length++] = '/';
    memcpy(path + length, name, name_length + 1);
#ifdef __SWITCH__
    if (!file_system_native_path_fits(path))
        return FILE_SYSTEM_NAME_TOO_LONG;
#endif
    return FILE_SYSTEM_SUCCESS;
}

static int path_exists(FileSystemState *state, const char *path, bool *missing_casefolded)
{
    FileSystemNativeEntryType entry = file_system_cached_type(state, path, missing_casefolded);
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN) {
        uint64_t generation = file_system_tree_generation(path);
#ifdef __SWITCH__
        entry = file_system_native_entry_type(path);
#else
        entry = file_system_romfs_entry_type(path);
#endif
        if (entry != FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN)
            file_system_cache_type(state, path, entry, false, generation);
    }
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_FILE || entry == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY)
        return 0;
    if (entry == FILE_SYSTEM_NATIVE_ENTRY_MISSING) {
        errno = ENOENT;
        return -1;
    }
    struct stat info;
    return file_system_cached_stat(state, path, &info);
}

static FileSystemStatus case_match_component(FileSystemState *state, char *path, size_t capacity,
                                            const char *name, bool missing_allowed)
{
    size_t parent_length = strlen(path);
    if (file_system_cached_type(state, path, NULL) == FILE_SYSTEM_NATIVE_ENTRY_MISSING)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    FileSystemStatus status = append_component(path, capacity, name);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    bool missing_casefolded;
    if (path_exists(state, path, &missing_casefolded) == 0)
        return FILE_SYSTEM_SUCCESS;
    if (errno != ENOENT)
        return file_system_status_from_errno(errno);
    if (missing_casefolded)
        return missing_allowed ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_PATH_NOT_FOUND;
    path[parent_length] = '\0';
    uint64_t generation = file_system_tree_generation(path);
    DIR *directory = opendir(path);
    if (!directory) {
        if (errno != ENOENT)
            return file_system_status_from_errno(errno);
        file_system_cache_type(state, path, FILE_SYSTEM_NATIVE_ENTRY_MISSING, false, generation);
        return FILE_SYSTEM_PATH_NOT_FOUND;
    }
    int scan_error = 0;
    bool found = false;
    char selected[FILE_SYSTEM_PATH_CAPACITY];
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            scan_error = file_system_directory_error(errno);
            break;
        }
        if (!file_system_utf8_equal(entry->d_name, name))
            continue;
        if (!found || strcmp(entry->d_name, selected) < 0) {
            size_t selected_length = strlen(entry->d_name);
            if (selected_length >= sizeof(selected)) {
                scan_error = ENAMETOOLONG;
                break;
            }
            memcpy(selected, entry->d_name, selected_length + 1);
            found = true;
        }
    }
    if (closedir(directory) && !scan_error)
        scan_error = errno;
    if (scan_error)
        return file_system_status_from_errno(scan_error);
    status = append_component(path, capacity, found ? selected : name);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (!found)
        file_system_cache_type(state, path, FILE_SYSTEM_NATIVE_ENTRY_MISSING, true, generation);
    if (!found && !missing_allowed)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus resolve_components(FileSystemState *state, const char *root, char *relative,
                                            char *output, size_t capacity)
{
    size_t root_length = strlen(root);
    if (root_length >= capacity)
        return FILE_SYSTEM_NAME_TOO_LONG;
    memcpy(output, root, root_length + 1);
    FileSystemStatus status = *relative ? append_component(output, capacity, relative) : FILE_SYSTEM_SUCCESS;
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    FileSystemNativeEntryType indexed_type;
    status = file_system_resolve_romfs_path(output, capacity, &indexed_type);
    if (status != FILE_SYSTEM_NOT_SUPPORTED)
        return status;
    if (!*relative)
        return FILE_SYSTEM_SUCCESS;
    if (path_exists(state, output, NULL) == 0)
        return FILE_SYSTEM_SUCCESS;
    if (errno != ENOENT)
        return file_system_status_from_errno(errno);
    output[root_length] = '\0';
    while (*relative) {
        char *next = strchr(relative, '/');
        if (next)
            *next = '\0';
        status = case_match_component(state, output, capacity, relative, next == NULL);
        if (status != FILE_SYSTEM_SUCCESS || !next)
            return status;
        relative = next + 1;
    }
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus ensure_save_directory(FileSystemState *state, const char *path)
{
    enum { SAVE_DIRECTORY_PERMISSIONS = 0777 };
#ifdef __SWITCH__
    if (!file_system_native_path_fits(path))
        return FILE_SYSTEM_NAME_TOO_LONG;
#endif
    if (mkdir(path, SAVE_DIRECTORY_PERMISSIONS) == 0) {
        file_system_note_mutation(state, path);
        return FILE_SYSTEM_SUCCESS;
    }
    struct stat info;
    if (errno != EEXIST || stat(path, &info))
        return file_system_status_from_errno(errno);
    return S_ISDIR(info.st_mode) ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NOT_A_DIRECTORY;
}

FileSystemStatus file_system_prepare_save_parent(FileSystemState *state, GuestProcess *process, const char *path)
{
    if ((!state->drive_c_read_layers[0] || state->overlay.resolve) && !state->game_pak)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    path = file_system_nt_namespace(path);
    if (file_system_uppercase((unsigned char)path[0]) != 'C' || path[1] != ':')
        return FILE_SYSTEM_PATH_NOT_FOUND;
    char relative[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = normalize_relative(path + 2, relative, sizeof(relative));
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    char *last_separator = strrchr(relative, '/');
    if (!last_separator)
        return FILE_SYSTEM_SUCCESS;
    *last_separator = '\0';
    char parent_name[FILE_SYSTEM_PATH_CAPACITY];
    int length = snprintf(parent_name, sizeof(parent_name), "C:/%s", relative);
    if (length < 0 || (size_t)length >= sizeof(parent_name))
        return FILE_SYSTEM_NAME_TOO_LONG;
    char lower[FILE_SYSTEM_PATH_CAPACITY];
    status = file_system_resolve_path(state, process, parent_name, false, lower, sizeof(lower));
    if (status == FILE_SYSTEM_SUCCESS) {
        struct stat info;
        if (stat(lower, &info))
            return file_system_status_from_errno(errno);
        if (!S_ISDIR(info.st_mode))
            return FILE_SYSTEM_NOT_A_DIRECTORY;
    } else if (status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND) {
        uint32_t pak_index = 0;
        if (!file_system_pak_lookup_relative(state, relative, &pak_index))
            return status;
        const GamePakEntry *entry = game_pak_entry(state->game_pak, pak_index);
        if (!entry || entry->kind != GAME_PAK_ENTRY_DIR)
            return FILE_SYSTEM_NOT_A_DIRECTORY;
    } else {
        return status;
    }
    char upper[FILE_SYSTEM_PATH_CAPACITY];
    memcpy(upper, state->drive_c, strlen(state->drive_c) + 1);
    char *component = relative;
    do {
        char *next = strchr(component, '/');
        if (next)
            *next++ = '\0';
        status = case_match_component(state, upper, sizeof(upper), component, true);
        if (status == FILE_SYSTEM_SUCCESS)
            status = ensure_save_directory(state, upper);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        component = next;
    } while (component);
    return FILE_SYSTEM_SUCCESS;
}

static const char *drive_c_layer(const FileSystemState *state, size_t layer)
{
    return layer ? state->drive_c_read_layers[layer - 1] : state->drive_c;
}

static FileSystemStatus resolve_layered_drive_c(FileSystemState *state, const char *path, char *relative,
                                                char *output, size_t capacity)
{
    FileSystemStatus missing = FILE_SYSTEM_PATH_NOT_FOUND;
    bool whited_out = false;
    for (size_t index = 0; index <= FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++index) {
        if (index > 0 && whited_out)
            break;
        const char *root = drive_c_layer(state, index);
        if (!root)
            continue;
        FileSystemStatus status = normalize_relative(path, relative, FILE_SYSTEM_PATH_CAPACITY);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        if (index == 0 && *relative)
            whited_out = file_system_is_whited_out(state, relative, NULL);
        status = resolve_components(state, root, relative, output, capacity);
        if (status != FILE_SYSTEM_SUCCESS && status != FILE_SYSTEM_PATH_NOT_FOUND &&
            status != FILE_SYSTEM_NAME_NOT_FOUND)
            return status;
        if (status != FILE_SYSTEM_SUCCESS) {
            if (status == FILE_SYSTEM_NAME_NOT_FOUND)
                missing = status;
            continue;
        }
        if (path_exists(state, output, NULL) == 0)
            return FILE_SYSTEM_SUCCESS;
        if (errno != ENOENT)
            return file_system_status_from_errno(errno);
        missing = FILE_SYSTEM_NAME_NOT_FOUND;
    }
    return missing;
}

FileSystemStatus file_system_resolve_path(FileSystemState *state, GuestProcess *process, const char *path,
                                          bool modifying, char *out_path, size_t capacity)
{
    if (!path || !*path || !out_path || !capacity)
        return FILE_SYSTEM_INVALID_PARAMETER;
    path = file_system_nt_namespace(path);
    if (!*path)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    const char *resource;
    if (state->resource_root && file_system_utf8_prefix(path, resource_device, &resource) &&
        (!*resource || separator(*resource))) {
        if (modifying)
            return FILE_SYSTEM_ACCESS_DENIED;
        if (!file_system_valid_utf8(resource))
            return FILE_SYSTEM_NAME_INVALID;
        char relative[FILE_SYSTEM_PATH_CAPACITY];
        FileSystemStatus status = normalize_relative(resource, relative, sizeof(relative));
        return status == FILE_SYSTEM_SUCCESS ?
            resolve_components(state, state->resource_root, relative, out_path, capacity) : status;
    }
    char drive = (char)file_system_uppercase((unsigned char)path[0]);
    if ((drive != 'C' && drive != 'Z') || path[1] != ':' || (path[2] && !separator(path[2])))
        return FILE_SYSTEM_PATH_NOT_FOUND;
    if (!file_system_valid_utf8(path + 2))
        return FILE_SYSTEM_NAME_INVALID;

    char relative[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = normalize_relative(path + 2, relative, sizeof(relative));
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (state->overlay.resolve) {
        memset(out_path, 0, capacity);
        status = state->overlay.resolve(state->overlay_context, process, drive, relative, modifying,
                                        out_path, capacity);
        if (status != FILE_SYSTEM_NOT_SUPPORTED) {
            if (status == FILE_SYSTEM_SUCCESS &&
                (!memchr(out_path, '\0', capacity) || !file_system_path_absolute(out_path)))
                return FILE_SYSTEM_NAME_INVALID;
#ifdef __SWITCH__
            if (status == FILE_SYSTEM_SUCCESS && !file_system_native_path_fits(out_path))
                return FILE_SYSTEM_NAME_TOO_LONG;
#endif
            return status;
        }
    }
#ifdef __SWITCH__
    if (drive == 'Z' && modifying && !strcmp(state->drive_z, "sdmc:/"))
        return FILE_SYSTEM_ACCESS_DENIED;
#endif
    if (drive == 'C' && !modifying && state->drive_c_read_layers[0])
        return resolve_layered_drive_c(state, path + 2, relative, out_path, capacity);
    return resolve_components(state, drive == 'C' ? state->drive_c : state->drive_z, relative, out_path, capacity);
}

FileSystemStatus file_system_nt_to_host(RuntimeContext *runtime, GuestProcess *process, const char *path,
                                        bool modifying, char *out_path, size_t capacity)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = file_system_resolve_path(state, process, path, modifying, out_path, capacity);
    file_system_unlock_state();
    return status;
}

static bool root_suffix(const char *path, const char *root, const char **out_suffix)
{
    if (!file_system_utf8_prefix(path, root, out_suffix))
        return false;
    const char *suffix = *out_suffix;
    if (*suffix && *suffix != '/' && root[strlen(root) - 1] != '/')
        return false;
    *out_suffix = suffix + (*suffix == '/');
    return true;
}

static bool native_root_suffix(const char *path, const char *root, const char **out_suffix)
{
    size_t length = strlen(root);
    if (strncmp(path, root, length) || (path[length] && path[length] != '/' && root[length - 1] != '/'))
        return false;
    *out_suffix = path + length;
    while (**out_suffix == '/')
        ++*out_suffix;
    return true;
}

const char *file_system_native_volume_path(const char *path)
{
    const char *suffix;
    if (native_root_suffix(path, FILE_SYSTEM_SWITCH_DRIVE_C, &suffix) ||
        native_root_suffix(path, FILE_SYSTEM_SWITCH_SD_DRIVE_C, &suffix) ||
        native_root_suffix(path, FILE_SYSTEM_SWITCH_ROMFS_DRIVE_C, &suffix))
        return "save:/";
    return path;
}

int file_system_native_layer_path(RuntimeContext *runtime, const char *path, bool from_read_layer,
                                  unsigned layer, char *out_path, size_t capacity)
{
    if (!path || !out_path || !capacity)
        return EINVAL;
    FileSystemState *state = runtime ? file_system_lock_state(runtime) : NULL;
    const char *suffix = NULL;
    if (state && state->drive_c_read_layers[0] && !state->overlay.resolve) {
        size_t last_root = from_read_layer ? FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT : 0;
        for (size_t index = 0; index <= last_root; ++index) {
            const char *root = drive_c_layer(state, index);
            if (root && native_root_suffix(path, root, &suffix))
                break;
        }
    }
    const char *root = suffix && layer <= FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT ? drive_c_layer(state, layer) :
                       !suffix && !layer ? path : NULL;
    int result = ENOENT;
    if (root) {
        size_t length = strlen(root);
        const char *separator = suffix && *suffix && root[length - 1] != '/' ? "/" : "";
        int written = snprintf(out_path, capacity, "%s%s%s", root, separator, suffix ? suffix : "");
        result = written < 0 || (size_t)written >= capacity ? ENAMETOOLONG : 0;
    }
    if (state)
        file_system_unlock_state();
    return result;
}

FileSystemStatus file_system_lower_directory(FileSystemState *state, const char *path, char *output, size_t capacity)
{
    if (!state->drive_c_read_layers[0] || state->overlay.resolve)
        return FILE_SYSTEM_NO_MORE_FILES;
    const char *relative_path = NULL;
    for (size_t layer = 0; layer <= FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++layer) {
        const char *root = drive_c_layer(state, layer);
        if (!root)
            continue;
        if (!relative_path) {
            if (!root_suffix(path, root, &relative_path))
                relative_path = NULL;
            continue;
        }
        char relative[FILE_SYSTEM_PATH_CAPACITY];
        FileSystemStatus status = normalize_relative(relative_path, relative, sizeof(relative));
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        status = resolve_components(state, root, relative, output, capacity);
        if (status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND)
            continue;
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        struct stat info;
        if (file_system_cached_stat(state, output, &info)) {
            if (errno == ENOENT)
                continue;
            return file_system_status_from_errno(errno);
        }
        return S_ISDIR(info.st_mode) ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NO_MORE_FILES;
    }
    return FILE_SYSTEM_NO_MORE_FILES;
}

FileSystemStatus file_system_reverse_path(FileSystemState *state, const char *path, char *output, size_t capacity)
{
    const char *resource;
    if (state->resource_root && root_suffix(path, state->resource_root, &resource)) {
        const size_t prefix_size = sizeof(resource_device);
        if (prefix_size >= capacity)
            return FILE_SYSTEM_NAME_TOO_LONG;
        FileSystemStatus status = normalize_relative(resource, output + prefix_size, capacity - prefix_size);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        memcpy(output, resource_device, prefix_size - 1);
        output[prefix_size - 1] = '\\';
        for (char *character = output + prefix_size; *character; ++character)
            if (*character == '/')
                *character = '\\';
        return FILE_SYSTEM_SUCCESS;
    }
    const char *relative_c;
    const char *relative_z;
    bool on_c = root_suffix(path, state->drive_c, &relative_c);
    for (size_t layer = 0; !on_c && layer < FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++layer)
        if (state->drive_c_read_layers[layer])
            on_c = root_suffix(path, state->drive_c_read_layers[layer], &relative_c);
    bool on_z = root_suffix(path, state->drive_z, &relative_z);
    if (!on_c && !on_z)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    bool use_c = on_c && (!on_z || relative_c >= relative_z);
    char prefix[] = "\\??\\C:\\";
    prefix[4] = use_c ? 'C' : 'Z';
    size_t length = sizeof(prefix) - 1;
    if (length >= capacity)
        return FILE_SYSTEM_NAME_TOO_LONG;
    FileSystemStatus status = normalize_relative(use_c ? relative_c : relative_z, output + length, capacity - length);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    memcpy(output, prefix, length);
    for (char *character = output + length; *character; ++character) {
        if (*character == '/')
            *character = '\\';
    }
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_host_to_nt(RuntimeContext *runtime, const char *path, char *out_path, size_t capacity)
{
    if (!file_system_path_absolute(path) || !out_path || !capacity)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = file_system_reverse_path(state, path, out_path, capacity);
    file_system_unlock_state();
    return status;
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
}

static void try_mount_pak_in_layer(FileSystemState *state, const char *layer)
{
    static const char *const suffixes[] = {"game.pak", "game/game.pak"};
    static const char *const prefixes[] = {"", "game"};
    for (size_t index = 0; index < 2; ++index) {
        char candidate[FILE_SYSTEM_PATH_CAPACITY];
        size_t layer_len = strlen(layer);
        const char *sep = layer_len && layer[layer_len - 1] != '/' ? "/" : "";
        int written = snprintf(candidate, sizeof(candidate), "%s%s%s", layer, sep, suffixes[index]);
        if (written < 0 || (size_t)written >= sizeof(candidate))
            continue;
        GamePak *pak = NULL;
        if (game_pak_open(candidate, prefixes[index], &pak) == RUNTIME_STATUS_OK) {
            state->game_pak = pak;
            return;
        }
    }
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

bool file_system_drive_c_relative(const FileSystemState *state, const char *path, char *out_relative, size_t capacity)
{
    if (!state || !path || !out_relative || !capacity)
        return false;
    const char *nt = file_system_nt_namespace(path);
    if (file_system_uppercase((unsigned char)nt[0]) == 'C' && nt[1] == ':' && (!nt[2] || separator(nt[2])))
        return normalize_relative(nt + 2, out_relative, capacity) == FILE_SYSTEM_SUCCESS;
    const char *suffix = NULL;
    if (state->drive_c && root_suffix(path, state->drive_c, &suffix))
        return normalize_relative(suffix, out_relative, capacity) == FILE_SYSTEM_SUCCESS;
    for (size_t index = 0; index < FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++index) {
        if (state->drive_c_read_layers[index] && root_suffix(path, state->drive_c_read_layers[index], &suffix))
            return normalize_relative(suffix, out_relative, capacity) == FILE_SYSTEM_SUCCESS;
    }
    return false;
}

static bool format_whiteout_path(const char *parent_dir, const char *name, char *output, size_t capacity)
{
    char lower[FILE_SYSTEM_NAME_CAPACITY];
    size_t lower_len = 0;
    if (!file_system_utf8_to_lower(name, lower, sizeof(lower), &lower_len))
        return false;
    size_t dir_len = strlen(parent_dir);
    const char *sep = dir_len && parent_dir[dir_len - 1] != '/' ? "/" : "";
    int written = snprintf(output, capacity, "%s%s.wh.%s", parent_dir, sep, lower);
    return written > 0 && (size_t)written < capacity;
}

static bool format_opaque_path(const char *dir_path, char *output, size_t capacity)
{
    size_t dir_len = strlen(dir_path);
    const char *sep = dir_len && dir_path[dir_len - 1] != '/' ? "/" : "";
    int written = snprintf(output, capacity, "%s%s.wh..wh..opq", dir_path, sep);
    return written > 0 && (size_t)written < capacity;
}

bool file_system_is_whited_out(FileSystemState *state, const char *relative, bool *out_parent_opaque)
{
    if (out_parent_opaque)
        *out_parent_opaque = false;
    if (!state || !state->drive_c || !relative || !*relative)
        return false;
    char save_dir[FILE_SYSTEM_PATH_CAPACITY];
    size_t root_len = strlen(state->drive_c);
    if (root_len >= sizeof(save_dir))
        return false;
    memcpy(save_dir, state->drive_c, root_len + 1);
    char copy[FILE_SYSTEM_PATH_CAPACITY];
    size_t rel_len = strlen(relative);
    if (rel_len >= sizeof(copy))
        return false;
    memcpy(copy, relative, rel_len + 1);

    char *component = copy;
    while (component && *component) {
        char *next = strchr(component, '/');
        if (next)
            *next++ = '\0';
        char wh_path[FILE_SYSTEM_PATH_CAPACITY];
        struct stat info;
        if (format_whiteout_path(save_dir, component, wh_path, sizeof(wh_path)) &&
            stat(wh_path, &info) == 0)
            return true;
        if (!next)
            break;
        if (case_match_component(state, save_dir, sizeof(save_dir), component, false) != FILE_SYSTEM_SUCCESS)
            return false;
        char opq_path[FILE_SYSTEM_PATH_CAPACITY];
        if (format_opaque_path(save_dir, opq_path, sizeof(opq_path)) && stat(opq_path, &info) == 0) {
            if (out_parent_opaque)
                *out_parent_opaque = true;
            return true;
        }
        component = next;
    }
    return false;
}

FileSystemStatus file_system_create_whiteout(FileSystemState *state, const char *relative)
{
    if (!state || !state->drive_c || !relative || !*relative)
        return FILE_SYSTEM_CANNOT_DELETE;
    char save_dir[FILE_SYSTEM_PATH_CAPACITY];
    size_t root_len = strlen(state->drive_c);
    if (root_len >= sizeof(save_dir))
        return FILE_SYSTEM_NAME_TOO_LONG;
    memcpy(save_dir, state->drive_c, root_len + 1);
    char copy[FILE_SYSTEM_PATH_CAPACITY];
    size_t rel_len = strlen(relative);
    if (rel_len >= sizeof(copy))
        return FILE_SYSTEM_NAME_TOO_LONG;
    memcpy(copy, relative, rel_len + 1);
    char *last_slash = strrchr(copy, '/');
    const char *leaf = last_slash ? last_slash + 1 : copy;
    if (last_slash) {
        *last_slash = '\0';
        char *component = copy;
        while (component && *component) {
            char *next = strchr(component, '/');
            if (next)
                *next++ = '\0';
            FileSystemStatus status = case_match_component(state, save_dir, sizeof(save_dir), component, true);
            if (status == FILE_SYSTEM_SUCCESS)
                status = ensure_save_directory(state, save_dir);
            if (status != FILE_SYSTEM_SUCCESS)
                return status;
            component = next;
        }
    }
    char wh_path[FILE_SYSTEM_PATH_CAPACITY];
    if (!format_whiteout_path(save_dir, leaf, wh_path, sizeof(wh_path)))
        return FILE_SYSTEM_NAME_TOO_LONG;
    int fd = open(wh_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return file_system_status_from_errno(errno);
    close(fd);
    file_system_note_mutation(state, wh_path);
    file_system_invalidate_stats(state);
    return FILE_SYSTEM_SUCCESS;
}

void file_system_remove_whiteout(FileSystemState *state, const char *relative, bool is_directory)
{
    if (!state || !state->drive_c || !relative || !*relative)
        return;
    char save_dir[FILE_SYSTEM_PATH_CAPACITY];
    size_t root_len = strlen(state->drive_c);
    if (root_len >= sizeof(save_dir))
        return;
    memcpy(save_dir, state->drive_c, root_len + 1);
    char copy[FILE_SYSTEM_PATH_CAPACITY];
    size_t rel_len = strlen(relative);
    if (rel_len >= sizeof(copy))
        return;
    memcpy(copy, relative, rel_len + 1);
    char *last_slash = strrchr(copy, '/');
    const char *leaf = last_slash ? last_slash + 1 : copy;
    if (last_slash) {
        *last_slash = '\0';
        char *component = copy;
        while (component && *component) {
            char *next = strchr(component, '/');
            if (next)
                *next++ = '\0';
            if (case_match_component(state, save_dir, sizeof(save_dir), component, false) != FILE_SYSTEM_SUCCESS)
                return;
            component = next;
        }
    }
    char wh_path[FILE_SYSTEM_PATH_CAPACITY];
    if (!format_whiteout_path(save_dir, leaf, wh_path, sizeof(wh_path)))
        return;
    if (unlink(wh_path) == 0) {
        file_system_note_mutation(state, wh_path);
        file_system_invalidate_stats(state);
        if (is_directory &&
            case_match_component(state, save_dir, sizeof(save_dir), leaf, false) == FILE_SYSTEM_SUCCESS) {
            char opq_path[FILE_SYSTEM_PATH_CAPACITY];
            if (format_opaque_path(save_dir, opq_path, sizeof(opq_path))) {
                int fd = open(opq_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                if (fd >= 0) {
                    close(fd);
                    file_system_note_mutation(state, opq_path);
                }
            }
        }
    }
}

bool file_system_pak_lookup_relative(FileSystemState *state, const char *relative, uint32_t *out_entry_index)
{
    file_system_ensure_game_pak_locked(state);
    if (!state->game_pak || !relative)
        return false;
    if (file_system_is_whited_out(state, relative, NULL))
        return false;
    const char *pak_path = NULL;
    if (!game_pak_strip_prefix(state->game_pak, relative, &pak_path))
        return false;
    return game_pak_lookup(state->game_pak, pak_path, out_entry_index);
}

bool file_system_pak_is_opaque_dir(FileSystemState *state, const char *save_dir_path)
{
    (void)state;
    if (!save_dir_path)
        return false;
    char opq_path[FILE_SYSTEM_PATH_CAPACITY];
    struct stat info;
    return format_opaque_path(save_dir_path, opq_path, sizeof(opq_path)) && stat(opq_path, &info) == 0;
}

bool file_system_pak_entry_whited_out(FileSystemState *state, const char *save_dir_path, const char *name)
{
    (void)state;
    if (!save_dir_path || !name)
        return false;
    char wh_path[FILE_SYSTEM_PATH_CAPACITY];
    struct stat info;
    return format_whiteout_path(save_dir_path, name, wh_path, sizeof(wh_path)) && stat(wh_path, &info) == 0;
}

bool file_system_pak_entry_shadowed(FileSystemState *state, const char *save_dir_path, const char *name)
{
    if (!save_dir_path || !name)
        return false;
    char candidate[FILE_SYSTEM_PATH_CAPACITY];
    size_t len = strlen(save_dir_path);
    if (len >= sizeof(candidate))
        return false;
    memcpy(candidate, save_dir_path, len + 1);
    return case_match_component(state, candidate, sizeof(candidate), name, false) == FILE_SYSTEM_SUCCESS;
}

static bool native_pak_lookup_locked(FileSystemState *state, const char *path, uint32_t *out_entry_index)
{
    if (!state || !path)
        return false;
    const char *suffix = NULL;
    for (size_t index = 0; index <= FILE_SYSTEM_DRIVE_C_READ_LAYER_COUNT; ++index) {
        const char *root = drive_c_layer(state, index);
        if (root && native_root_suffix(path, root, &suffix))
            break;
    }
    if (!suffix)
        return false;
    char relative[FILE_SYSTEM_PATH_CAPACITY];
    if (normalize_relative(suffix, relative, sizeof(relative)) != FILE_SYSTEM_SUCCESS)
        return false;
    return file_system_pak_lookup_relative(state, relative, out_entry_index);
}

bool file_system_native_pak_stat(RuntimeContext *runtime, const char *path, struct stat *out_info)
{
    if (!runtime || !path || !out_info)
        return false;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return false;
    uint32_t entry_index = 0;
    bool found = native_pak_lookup_locked(state, path, &entry_index);
    if (found)
        game_pak_stat_entry(state->game_pak, entry_index, out_info);
    file_system_unlock_state();
    return found;
}

int file_system_native_pak_open(RuntimeContext *runtime, const char *path)
{
    if (!runtime || !path) {
        errno = EINVAL;
        return -1;
    }
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state) {
        errno = ENOENT;
        return -1;
    }
    uint32_t entry_index = 0;
    int descriptor = -1;
    int open_errno = ENOENT;
    if (native_pak_lookup_locked(state, path, &entry_index)) {
        const GamePakEntry *entry = game_pak_entry(state->game_pak, entry_index);
        if (!entry) {
            open_errno = ENOENT;
        } else if (entry->kind == GAME_PAK_ENTRY_DIR) {
            open_errno = EISDIR;
        } else {
#ifdef __SWITCH__
            descriptor = game_pak_open_fd(state->game_pak, entry_index);
#else
            descriptor = game_pak_export_host_fd(state->game_pak, entry_index);
#endif
            open_errno = descriptor < 0 ? errno : 0;
        }
    }
    file_system_unlock_state();
    if (descriptor < 0)
        errno = open_errno;
    return descriptor;
}
