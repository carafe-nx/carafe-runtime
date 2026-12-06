#include "config_values.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__
#include "file_system.h"
#endif

static RuntimeStatus read_document(FILE *file, char **document, size_t *length)
{
    const size_t read_capacity = CARAFE_CONFIG_DOCUMENT_LIMIT + 1;
    *document = malloc(read_capacity);
    if (*document == NULL) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *length = fread(*document, 1, read_capacity, file);
    if (ferror(file)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (*length > CARAFE_CONFIG_DOCUMENT_LIMIT) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus open_failure(int error)
{
    if (error == ENOENT) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (error == EACCES || error == EPERM) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    return RUNTIME_STATUS_IO_ERROR;
}

RuntimeStatus config_read_document(FILE *file, CarafeConfig *out_config, bool override)
{
    char *document = NULL;
    size_t length = 0;
    RuntimeStatus status = read_document(file, &document, &length);
    if (status == RUNTIME_STATUS_OK) {
        status = override ? config_apply_override(out_config, document, length) :
                            config_parse(document, length, out_config);
    }
    free(document);
    return status;
}

static RuntimeStatus load_file(const char *path, CarafeConfig *out_config, bool override)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return open_failure(errno);
    RuntimeStatus status = config_read_document(file, out_config, override);
    return fclose(file) && status == RUNTIME_STATUS_OK ? RUNTIME_STATUS_IO_ERROR : status;
}

#ifdef __SWITCH__
static RuntimeStatus config_load_switch_base(const char *path, CarafeConfig *out_config)
{
    if (config_defaults(out_config) != RUNTIME_STATUS_OK)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (path && !*path)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (path)
        return load_file(path, out_config, false);
    RuntimeStatus status = load_file(CARAFE_CONFIG_PACKAGED_PATH, out_config, false);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        status = config_load_packaged(NULL, out_config);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        status = load_file(CARAFE_CONFIG_FILENAME, out_config, false);
    return status;
}

RuntimeStatus config_load_title_base(const char *path, CarafeConfig *out_config)
{
    RuntimeStatus status = config_load_switch_base(path, out_config);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        return status;
    status = file_system_mount_title_save(false);
    if (status == RUNTIME_STATUS_OK)
        return config_import_legacy("save:", out_config, NULL);
    return status == RUNTIME_STATUS_NOT_FOUND || status == RUNTIME_STATUS_NOT_SUPPORTED ?
           RUNTIME_STATUS_OK : status;
}

RuntimeStatus config_load_trial_snapshot(CarafeConfig *out_config)
{
    if (!out_config)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = file_system_mount_title_save(false);
    if (status != RUNTIME_STATUS_OK)
        return status;
    CarafeConfig *base = malloc(sizeof(*base));
    if (!base)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    status = config_load_switch_base(NULL, base);
    if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_NOT_FOUND)
        status = config_import_legacy("save:", base, out_config);
    if (status == RUNTIME_STATUS_OK && !base->legacy_trial_pending)
        status = RUNTIME_STATUS_NOT_FOUND;
    free(base);
    return status;
}
#endif

RuntimeStatus config_load(const char *path, CarafeConfig *out_config)
{
#ifdef __SWITCH__
    RuntimeStatus status;
    if (!path || strcmp(path, CARAFE_CONFIG_PACKAGED_PATH) == 0) {
        status = config_load_title_base(path, out_config);
        if (status == RUNTIME_STATUS_OK)
            status = load_file(CARAFE_CONFIG_SAVE_OVERRIDE_PATH, out_config, true);
    } else {
        status = config_load_switch_base(path, out_config);
    }
#else
    if (config_defaults(out_config) != RUNTIME_STATUS_OK || (path && !*path))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = load_file(path ? path : CARAFE_CONFIG_FILENAME, out_config, false);
#endif
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
}
