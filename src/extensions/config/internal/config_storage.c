#include "config_values.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__
#include "file_system.h"
#include <sys/stat.h>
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

static RuntimeStatus prepare_document(const CarafeConfig *config, CarafeConfig *validation, bool delta,
                                      char **out_json, size_t *out_length)
{
    const CarafeConfig *base = delta ? validation : NULL;
    size_t length;
    RuntimeStatus status = serialize_for_save(config, base, NULL, 0, &length);
    if (status != RUNTIME_STATUS_OK)
        return status;
    char *json = malloc(length + 1);
    if (!json)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    status = serialize_for_save(config, base, json, length + 1, &length);
    if (status == RUNTIME_STATUS_OK)
        status = delta ? config_apply_override(validation, json, length) : config_parse(json, length, validation);
    if (status != RUNTIME_STATUS_OK) {
        free(json);
        return status;
    }
    *out_json = json;
    *out_length = length;
    return RUNTIME_STATUS_OK;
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
    bool delta = false;
    RuntimeStatus status = RUNTIME_STATUS_OK;
#ifdef __SWITCH__
    status = config_load_title_base(NULL, validation);
    delta = true;
#endif
    size_t length;
    char *json = NULL;
    if (status == RUNTIME_STATUS_OK)
        status = prepare_document(config, validation, delta, &json, &length);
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

#ifdef __SWITCH__
RuntimeStatus config_stage_title_override(RuntimeContext *runtime, const CarafeConfig *config, const CarafeConfig *base)
{
    if (!runtime || !config || !base)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    CarafeConfig *validation = malloc(sizeof(*validation));
    if (!validation)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *validation = *base;
    char *json = NULL;
    size_t length;
    RuntimeStatus status = prepare_document(config, validation, true, &json, &length);
    free(validation);
    if (status == RUNTIME_STATUS_OK)
        status = file_system_stage_title_save(runtime, CARAFE_CONFIG_SAVE_OVERRIDE_PATH, json, length);
    free(json);
    return status;
}

static const char title_settings_path[] = "save:/switch/wine/carafe";
static const char trial_filename[] = "trial.txt";
static const char failure_filename[] = "failures.txt";

static RuntimeStatus title_state_path(const char *root, const char *name, char *out_path, size_t capacity)
{
    int length = snprintf(out_path, capacity, "%s/%s", root, name);
    return length < 0 || (size_t)length >= capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

static RuntimeStatus ensure_title_settings(void)
{
    RuntimeStatus status = file_system_mount_title_save(true);
    if (status != RUNTIME_STATUS_OK)
        return status;
    static const char *const components[] = {"save:/switch", "save:/switch/wine", title_settings_path};
    enum { TITLE_SETTINGS_PERMISSIONS = 0777 };
    for (size_t index = 0; index < sizeof(components) / sizeof(*components); ++index) {
        struct stat info;
        if (mkdir(components[index], TITLE_SETTINGS_PERMISSIONS) &&
            (errno != EEXIST || stat(components[index], &info) || !S_ISDIR(info.st_mode)))
            return RUNTIME_STATUS_IO_ERROR;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus write_title_state(const char *name, const char *data, size_t length)
{
    char path[CARAFE_CONFIG_PATH_CAPACITY];
    RuntimeStatus status = title_state_path(title_settings_path, name, path, sizeof(path));
    if (status == RUNTIME_STATUS_OK)
        status = ensure_title_settings();
    return status == RUNTIME_STATUS_OK ? file_system_replace_title_save(path, data, length) : status;
}

RuntimeStatus config_save_trial_snapshot(const CarafeConfig *config)
{
    size_t length;
    RuntimeStatus status = config_serialize(config, NULL, 0, &length);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (length > CARAFE_CONFIG_DOCUMENT_LIMIT)
        return RUNTIME_STATUS_LIMIT_REACHED;
    char *snapshot = malloc(length + 1);
    if (!snapshot)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    status = config_serialize(config, snapshot, length + 1, &length);
    if (status == RUNTIME_STATUS_OK)
        status = write_title_state(trial_filename, snapshot, length);
    free(snapshot);
    return status;
}

static RuntimeStatus clear_title_state(const char *name)
{
    char root[CARAFE_CONFIG_PATH_CAPACITY], path[CARAFE_CONFIG_PATH_CAPACITY];
    if (config_volatile_title_root(root, sizeof(root))) {
        RuntimeStatus status = title_state_path(root, name, path, sizeof(path));
        if (status != RUNTIME_STATUS_OK || (remove(path) && errno != ENOENT))
            return RUNTIME_STATUS_IO_ERROR;
    }
    RuntimeStatus status = title_state_path(title_settings_path, name, path, sizeof(path));
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (remove(path))
        return errno == ENOENT ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
    return file_system_commit_title_save();
}

RuntimeStatus config_clear_trial(void)
{
    return clear_title_state(trial_filename);
}

RuntimeStatus config_clear_failures(void)
{
    return clear_title_state(failure_filename);
}

RuntimeStatus config_record_failure(uint32_t previous, uint32_t *out_count)
{
    if (!out_count)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t count = previous == UINT32_MAX ? previous : previous + 1;
    char text[sizeof("4294967295\n")];
    int length = snprintf(text, sizeof(text), "%" PRIu32 "\n", count);
    *out_count = count;
    return write_title_state(failure_filename, text, (size_t)length);
}
#endif
