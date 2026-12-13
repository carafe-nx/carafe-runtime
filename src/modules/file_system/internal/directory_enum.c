#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "file_system_internal.h"
#include "game_pak.h"

enum {
    FILE_SYSTEM_DOS_STAR = '<',
    FILE_SYSTEM_DOS_QUESTION = '>',
    FILE_SYSTEM_DOS_DOT = '"',
    FILE_SYSTEM_DOS_HASH_SEED = 0xbeef,
    FILE_SYSTEM_DOS_BASE_LENGTH = 8,
    FILE_SYSTEM_DOS_EXTENSION_LENGTH = 3,
    FILE_SYSTEM_DOS_PREFIX_LENGTH = 4,
    FILE_SYSTEM_DOS_HASH_RADIX_BITS = 5
};

static bool wildcard_matches(const uint16_t *name, size_t length, const uint16_t *mask, size_t mask_length)
{
    if (!mask_length)
        return true;
    if (length == 2 && name[0] == '.' && name[1] == '.')
        length = 1;
    size_t last_dot = length;
    for (size_t index = 0; index < length; ++index) {
        if (name[index] == '.')
            last_dot = index;
    }

    bool rows[3][FILE_SYSTEM_NAME_CAPACITY] = {{false}};
    bool *current = rows[0], *next = rows[1], *after_questions = rows[2];
    bool questions_at_end = false;
    next[length] = true;
    for (size_t position = mask_length; position--;) {
        uint16_t token = mask[position];
        if (token == FILE_SYSTEM_DOS_QUESTION && (position + 1 == mask_length || mask[position + 1] != token)) {
            memcpy(after_questions, next, (length + 1) * sizeof(*next));
            questions_at_end = position + 1 == mask_length;
        }
        bool accepts_empty = token == '*' || token == FILE_SYSTEM_DOS_STAR ||
            token == FILE_SYSTEM_DOS_QUESTION || token == FILE_SYSTEM_DOS_DOT;
        current[length] = accepts_empty && next[length];
        bool dos_suffix = false;
        for (size_t index = length; index--;) {
            switch (token) {
            case '*':
                current[index] = next[index] || current[index + 1];
                break;
            case FILE_SYSTEM_DOS_STAR:
                if (index == last_dot)
                    dos_suffix = false;
                dos_suffix = next[index] || dos_suffix;
                current[index] = position + 1 == mask_length ? last_dot < index || last_dot == length ||
                    last_dot + 1 == length : dos_suffix;
                break;
            case '?':
                current[index] = next[index + 1];
                break;
            case FILE_SYSTEM_DOS_QUESTION:
                current[index] = name[index] == '.'
                    ? (questions_at_end ? index + 1 == length : after_questions[index]) : next[index + 1];
                break;
            default:
                current[index] = file_system_uppercase(token == FILE_SYSTEM_DOS_DOT ? '.' : token) ==
                    file_system_uppercase(name[index]) && next[index + 1];
                break;
            }
        }
        bool *previous = next;
        next = current;
        current = previous;
    }
    return next[0];
}

static bool invalid_dos_character(uint16_t character, bool generated)
{
    static const char invalid[] = "\"*/:<>?\\|+=,;[] ";
    return character > 0x7f || character < 32 || strchr(invalid, (char)character) ||
        (generated && (character == '~' || character == '.'));
}

static bool legal_short_name(const uint16_t *name, size_t length)
{
    if (name[0] == '.')
        return length == 1 || (length == 2 && name[1] == '.');
    size_t dot = length;
    for (size_t index = 0; index < length; ++index) {
        if (invalid_dos_character(name[index], false))
            return false;
        if (name[index] == '.') {
            if (dot != length)
                return false;
            dot = index;
        }
    }
    if (dot == length)
        return length <= FILE_SYSTEM_DOS_BASE_LENGTH;
    size_t extension_length = length - dot - 1;
    return dot <= FILE_SYSTEM_DOS_BASE_LENGTH && extension_length &&
        extension_length <= FILE_SYSTEM_DOS_EXTENSION_LENGTH;
}

static uint16_t short_character(uint16_t character)
{
    return invalid_dos_character(character, true) ? '_' : (uint16_t)file_system_uppercase(character);
}

static void generate_short_name(FileSystemDirectoryEntry *entry)
{
    static const char hash_characters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345";
    const uint16_t *name = entry->name;
    size_t length = entry->name_length;
    if (legal_short_name(name, length))
        return;
    uint16_t hash = FILE_SYSTEM_DOS_HASH_SEED;
    size_t extension = length;
    bool seen_base = false;
    for (size_t index = 0; index < length; ++index) {
        uint32_t next = index + 1 < length ? file_system_lowercase(name[index + 1]) : 0;
        hash = (uint16_t)((hash << 3) ^ (hash >> 5) ^ file_system_lowercase(name[index]) ^ (next << 8));
        if (name[index] != '.')
            seen_base = true;
        else if (seen_base && index + 1 < length)
            extension = index;
    }

    size_t written = 0;
    for (size_t index = 0; index < extension && written < FILE_SYSTEM_DOS_PREFIX_LENGTH; ++index) {
        if (name[index] != '.')
            entry->short_name[written++] = short_character(name[index]);
    }
    while (written <= FILE_SYSTEM_DOS_PREFIX_LENGTH)
        entry->short_name[written++] = '~';
    for (size_t index = FILE_SYSTEM_DOS_EXTENSION_LENGTH; index--;) {
        unsigned value = (hash >> (index * FILE_SYSTEM_DOS_HASH_RADIX_BITS)) & 31u;
        entry->short_name[written++] = (uint16_t)hash_characters[value];
    }
    if (extension != length) {
        entry->short_name[written++] = '.';
        for (size_t index = extension + 1; index < length && index <= extension + FILE_SYSTEM_DOS_EXTENSION_LENGTH; ++index)
            entry->short_name[written++] = short_character(name[index]);
    }
    entry->short_name_length = (uint16_t)written;
}

static FileSystemStatus restart_enumeration(FileSystemOpenFile *file)
{
    if (!file->directory_dots)
        return FILE_SYSTEM_SUCCESS;
    FileSystemStatus status = file_system_close_lower_directory(file);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    file->pak_dir_cursor = 0;
    file->pak_current_child = UINT32_MAX;
    file->pak_dir_exhausted = false;
    if (!file->directory) {
        file->directory_exhausted = false;
        file->directory_dots = 0;
        return FILE_SYSTEM_SUCCESS;
    }
#ifdef __SWITCH__
    DIR *replacement = opendir(file->path);
    if (!replacement)
        return file_system_status_from_errno(errno);
    DIR *previous = file->directory;
    file->directory = replacement;
    file->directory_exhausted = false;
    file->directory_dots = 0;
    return closedir(previous) ? file_system_status_from_errno(errno) : FILE_SYSTEM_SUCCESS;
#else
    rewinddir(file->directory);
    file->directory_exhausted = false;
    file->directory_dots = 0;
    return FILE_SYSTEM_SUCCESS;
#endif
}

static FileSystemStatus prepare_scan(FileSystemOpenFile *file, const FileSystemRequest *request)
{
    size_t length = request->arguments.enumerate.mask_length;
    const uint16_t *mask = request->arguments.enumerate.mask;
    if (length >= FILE_SYSTEM_NAME_CAPACITY || (length && !mask))
        return FILE_SYSTEM_INVALID_PARAMETER;
    uint16_t *saved = NULL;
    if (length) {
        saved = malloc(length * sizeof(*saved));
        if (!saved)
            return FILE_SYSTEM_NO_MEMORY;
        memcpy(saved, mask, length * sizeof(*saved));
    }
    if (request->arguments.enumerate.restart) {
        FileSystemStatus status = restart_enumeration(file);
        if (status != FILE_SYSTEM_SUCCESS) {
            free(saved);
            return status;
        }
    }
    if (saved) {
        free(file->mask);
        file->mask = saved;
        file->mask_length = length;
    }
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_close_lower_directory(FileSystemOpenFile *file)
{
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (file->lower_directory && closedir(file->lower_directory))
        status = file_system_status_from_errno(errno);
    free(file->lower_directory_path);
    file->lower_directory = NULL;
    file->lower_directory_path = NULL;
    return status;
}

static FileSystemStatus advance_directory_layer(FileSystemState *state, FileSystemOpenFile *file)
{
    if (!file->layered_directory) {
        file->directory_exhausted = true;
        return FILE_SYSTEM_NO_MORE_FILES;
    }
    const char *current = file->lower_directory_path ? file->lower_directory_path : file->path;
    char next[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = file_system_lower_directory(state, current, next, sizeof(next));
    if (status != FILE_SYSTEM_SUCCESS) {
        if (status == FILE_SYSTEM_NO_MORE_FILES) {
            file->directory_exhausted = true;
            FileSystemStatus cleanup = file_system_close_lower_directory(file);
            if (cleanup != FILE_SYSTEM_SUCCESS)
                return cleanup;
        }
        return status;
    }
    char *path = strdup(next);
    if (!path)
        return FILE_SYSTEM_NO_MEMORY;
    DIR *directory = opendir(path);
    if (!directory) {
        int error = errno;
        free(path);
        return file_system_status_from_errno(error);
    }
    status = file_system_close_lower_directory(file);
    if (status != FILE_SYSTEM_SUCCESS) {
        closedir(directory);
        free(path);
        return status;
    }
    file->lower_directory = directory;
    file->lower_directory_path = path;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus next_pak_name(FileSystemState *state, FileSystemOpenFile *file, const char **name)
{
    if (!file->pak || !file->pak_is_dir || file->pak_dir_exhausted)
        return FILE_SYSTEM_NO_MORE_FILES;
    const GamePakEntry *dir_entry = game_pak_entry(file->pak, file->pak_entry_index);
    if (!dir_entry || dir_entry->kind != GAME_PAK_ENTRY_DIR) {
        file->pak_dir_exhausted = true;
        return FILE_SYSTEM_NO_MORE_FILES;
    }
    while (file->pak_dir_cursor < dir_entry->child_count) {
        uint32_t child_index = dir_entry->first_child + file->pak_dir_cursor++;
        const char *child_name = game_pak_entry_name(file->pak, child_index, NULL);
        if (!child_name)
            continue;
        if (file->directory) {
            if (file_system_pak_entry_whited_out(state, file->path, child_name))
                continue;
            if (file_system_pak_entry_shadowed(state, file->path, child_name))
                continue;
        }
        file->pak_current_child = child_index;
        *name = child_name;
        return FILE_SYSTEM_SUCCESS;
    }
    file->pak_dir_exhausted = true;
    return FILE_SYSTEM_NO_MORE_FILES;
}

static FileSystemStatus next_name(FileSystemState *state, FileSystemOpenFile *file, const char **name)
{
    file->pak_current_child = UINT32_MAX;
    if (file->directory_dots < 2) {
        *name = file->directory_dots++ == 0 ? "." : "..";
        return FILE_SYSTEM_SUCCESS;
    }
    if (file->directory && !file->directory_exhausted) {
        for (;;) {
            DIR *directory = file->lower_directory ? file->lower_directory : file->directory;
            errno = 0;
            struct dirent *entry = readdir(directory);
            if (entry) {
                if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                    !strncmp(entry->d_name, ".wh.", 4))
                    continue;
                *name = entry->d_name;
                return FILE_SYSTEM_SUCCESS;
            }
            int error = file_system_directory_error(errno);
            if (error)
                return file_system_status_from_errno(error);
            FileSystemStatus status = advance_directory_layer(state, file);
            if (status == FILE_SYSTEM_NO_MORE_FILES)
                break;
            if (status != FILE_SYSTEM_SUCCESS)
                return status;
        }
    }
    return next_pak_name(state, file, name);
}

static FileSystemStatus check_layer_visibility(FileSystemState *state, const FileSystemOpenFile *file,
                                                const char *path)
{
    char windows_path[FILE_SYSTEM_PATH_CAPACITY], visible_path[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = file_system_reverse_path(state, path, windows_path, sizeof(windows_path));
    if (status == FILE_SYSTEM_SUCCESS)
        status = file_system_resolve_path(state, file->process, windows_path, false, visible_path, sizeof(visible_path));
    if (status == FILE_SYSTEM_SUCCESS && strcmp(path, visible_path))
        return FILE_SYSTEM_NAME_NOT_FOUND;
    return status;
}

static FileSystemStatus entry_info(FileSystemState *state, const FileSystemOpenFile *file, const char *name,
                                    FileSystemInfo *output)
{
    if (file->pak_current_child != UINT32_MAX) {
        struct stat info;
        game_pak_stat_entry(file->pak, file->pak_current_child, &info);
        file_system_make_info(&info, output);
        return FILE_SYSTEM_SUCCESS;
    }
    if (!file->directory && file->pak && (!strcmp(name, ".") || !strcmp(name, ".."))) {
        uint32_t target_index = file->pak_entry_index;
        if (!strcmp(name, "..")) {
            const GamePakEntry *cur = game_pak_entry(file->pak, file->pak_entry_index);
            target_index = (cur && cur->parent_index != GAME_PAK_NO_PARENT) ? cur->parent_index : 0;
        }
        struct stat info;
        game_pak_stat_entry(file->pak, target_index, &info);
        file_system_make_info(&info, output);
        return FILE_SYSTEM_SUCCESS;
    }
    char path[FILE_SYSTEM_PATH_CAPACITY];
    const char *directory = file->lower_directory_path ? file->lower_directory_path : file->path;
    size_t length = strlen(directory);
    size_t name_length = strlen(name);
    bool add_slash = directory[length - 1] != '/';
    if (length + add_slash + name_length >= sizeof(path))
        return FILE_SYSTEM_NAME_TOO_LONG;
    memcpy(path, directory, length);
    if (add_slash)
        path[length++] = '/';
    memcpy(path + length, name, name_length + 1);
    if (file->lower_directory_path) {
        FileSystemStatus status = check_layer_visibility(state, file, path);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
    }
    const char *lookup = path;
    if (!strcmp(name, ".") || (!strcmp(name, "..") &&
        (!strcmp(file->path, state->drive_c) || !strcmp(file->path, state->drive_z)))) {
        lookup = file->path;
    } else if (!strcmp(name, "..")) {
        size_t parent = strlen(file->path);
        while (parent && path[parent - 1] != '/')
            --parent;
        if (parent > 1 && path[parent - 2] != ':')
            --parent;
        path[parent] = '\0';
    }
    struct stat info;
    if (file_system_cached_stat(state, lookup, &info))
        return file_system_status_from_errno(errno);
    file_system_make_info(&info, output);
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_enumerate(FileSystemState *state, FileSystemOpenFile *file,
                                       const FileSystemRequest *request, uint64_t *out_count)
{
    if (!file->directory && !(file->pak && file->pak_is_dir))
        return FILE_SYSTEM_NOT_A_DIRECTORY;
    if (!(file->access & FILE_SYSTEM_READ_DATA))
        return FILE_SYSTEM_ACCESS_DENIED;
    if (!request->arguments.enumerate.capacity)
        return FILE_SYSTEM_BUFFER_TOO_SMALL;
    if (!request->arguments.enumerate.entries)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    status = prepare_scan(file, request);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    while (*out_count < request->arguments.enumerate.capacity) {
        const char *name = NULL;
        status = next_name(state, file, &name);
        if (status == FILE_SYSTEM_NO_MORE_FILES) {
            status = *out_count ? FILE_SYSTEM_SUCCESS
                : file->enumeration_started ? FILE_SYSTEM_NO_MORE_FILES : FILE_SYSTEM_NO_SUCH_FILE;
            break;
        }
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        if (!name)
            return FILE_SYSTEM_UNSUCCESSFUL;
        FileSystemDirectoryEntry entry = {0};
        size_t length;
        if (!file_system_utf8_to_utf16(name, entry.name, FILE_SYSTEM_NAME_CAPACITY, &length))
            continue;
        entry.name_length = (uint16_t)length;
        generate_short_name(&entry);
        if (!wildcard_matches(entry.name, length, file->mask, file->mask_length) &&
            (!entry.short_name_length ||
             !wildcard_matches(entry.short_name, entry.short_name_length, file->mask, file->mask_length)))
            continue;
        status = entry_info(state, file, name, &entry.info);
        if (status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND)
            continue;
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        request->arguments.enumerate.entries[(*out_count)++] = entry;
    }
    file->enumeration_started = true;
    return status;
}
