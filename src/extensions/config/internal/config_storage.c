#include "config_values.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__
#include "file_system.h"
#endif

#ifndef __SWITCH__
enum { CONFIG_MAX_SAVE_CANDIDATES = 16 };

static atomic_uint_least32_t candidate_sequence;
#endif

bool config_is_switch_save_path(const char *path)
{
    static const char prefix[] = "save:/";
    if (!path || strncmp(path, prefix, sizeof(prefix) - 1) != 0)
        return false;
    for (const char *component = path + sizeof(prefix) - 1; *component;) {
        size_t length = strcspn(component, "/\\:");
        if (!length || (length == 1 && component[0] == '.') ||
            (length == 2 && component[0] == '.' && component[1] == '.'))
            return false;
        if (!component[length])
            return true;
        if (component[length] != '/')
            return false;
        component += length + 1;
    }
    return true;
}

#ifndef __SWITCH__
static RuntimeStatus write_candidate(FILE *file, const char *path, const char *json, size_t length)
{
    bool written = fwrite(json, 1, length, file) == length;
    if (fclose(file) != 0 || !written) {
        (void)remove(path);
        return RUNTIME_STATUS_IO_ERROR;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus stage_document(const char *path, const char *json, size_t length,
                                    char *candidate, size_t capacity)
{
    for (unsigned attempt = 0; attempt < CONFIG_MAX_SAVE_CANDIDATES; ++attempt) {
        uint_least32_t sequence = atomic_fetch_add_explicit(&candidate_sequence, 1, memory_order_relaxed);
        int filename_size = snprintf(candidate, capacity, "%s.new-%" PRIuLEAST32, path, sequence);
        if (filename_size < 0 || (size_t)filename_size >= capacity)
            return RUNTIME_STATUS_LIMIT_REACHED;
        FILE *file = fopen(candidate, "wbx");
        if (file)
            return write_candidate(file, candidate, json, length);
        if (errno != EEXIST)
            return errno == EACCES || errno == EPERM ? RUNTIME_STATUS_PERMISSION_DENIED : RUNTIME_STATUS_IO_ERROR;
    }
    return RUNTIME_STATUS_BUSY;
}

static RuntimeStatus persist_document(const char *path, const char *json, size_t length)
{
    char candidate[CARAFE_CONFIG_PATH_CAPACITY + sizeof(".new-4294967295")];
    RuntimeStatus status = stage_document(path, json, length, candidate, sizeof(candidate));
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (rename(candidate, path) != 0) {
        (void)remove(candidate);
        return RUNTIME_STATUS_IO_ERROR;
    }
    return RUNTIME_STATUS_OK;
}
#endif

static RuntimeStatus serialize_for_save(const CarafeConfig *config, const CarafeConfig *base, char *buffer,
                                        size_t capacity, size_t *out_length)
{
    return base ? config_serialize_delta(config, base, buffer, capacity, out_length) :
                  config_serialize(config, buffer, capacity, out_length);
}

RuntimeStatus config_save(const char *path, const CarafeConfig *config)
{
#ifdef __SWITCH__
    if (!path)
        path = CARAFE_CONFIG_SAVE_OVERRIDE_PATH;
    if (!config_is_switch_save_path(path) || path[strlen(path) - 1] == '/')
        return RUNTIME_STATUS_PERMISSION_DENIED;
#else
    if (!path)
        path = CARAFE_CONFIG_FILENAME;
#endif
    if (!*path || !config)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    CarafeConfig *validation = malloc(sizeof(*validation));
    if (!validation)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    const CarafeConfig *base = NULL;
    RuntimeStatus status = RUNTIME_STATUS_OK;
#ifdef __SWITCH__
    status = config_load_title_base(NULL, validation);
    base = validation;
#endif
    size_t length;
    if (status == RUNTIME_STATUS_OK)
        status = serialize_for_save(config, base, NULL, 0, &length);
    char *json = NULL;
    if (status == RUNTIME_STATUS_OK) {
        json = malloc(length + 1);
        status = json ? serialize_for_save(config, base, json, length + 1, &length) : RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (status == RUNTIME_STATUS_OK) {
        status = base ? config_apply_override(validation, json, length) : config_parse(json, length, validation);
    }
    free(validation);
    if (status == RUNTIME_STATUS_OK) {
#ifdef __SWITCH__
        status = file_system_replace_title_save(path, json, length);
#else
        status = persist_document(path, json, length);
#endif
    }
    free(json);
    return status;
}
