#include "config_values.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__
#include <switch.h>
#include <sys/stat.h>
#endif

enum { CONFIG_MAX_SAVE_CANDIDATES = 16 };

static atomic_uint_least32_t candidate_sequence;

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

#ifdef __SWITCH__
static const char save_device[] = "save";
static bool owns_save_mount;

static Result create_title_save(uint64_t program_id)
{
    enum {
        DEVICE_SAVE_SIZE = 0x10000000,
        DEVICE_SAVE_JOURNAL_SIZE = 0x4000000,
        DEVICE_SAVE_AVAILABLE_SIZE = 0x4000
    };
    const FsSaveDataAttribute attribute = {.application_id = program_id, .save_data_type = FsSaveDataType_Device};
    const FsSaveDataCreationInfo creation = {
        .save_data_size = DEVICE_SAVE_SIZE,
        .journal_size = DEVICE_SAVE_JOURNAL_SIZE,
        .available_size = DEVICE_SAVE_AVAILABLE_SIZE,
        .owner_id = program_id,
        .save_data_space_id = FsSaveDataSpaceId_User
    };
    const FsSaveDataMetaInfo metadata = {0};
    return fsCreateSaveDataFileSystem(&attribute, &creation, &metadata);
}

RuntimeStatus config_mount_save(bool create_if_missing)
{
    if (fsdevGetDeviceFileSystem(save_device))
        return RUNTIME_STATUS_OK;
    uint64_t program_id;
    if (R_FAILED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    Result result = fsdevMountDeviceSaveData(save_device, program_id);
    if (R_FAILED(result)) {
        if (!create_if_missing)
            return RUNTIME_STATUS_NOT_FOUND;
        if (R_FAILED(create_title_save(program_id)) ||
            R_FAILED(fsdevMountDeviceSaveData(save_device, program_id)))
            return RUNTIME_STATUS_IO_ERROR;
    }
    owns_save_mount = true;
    return RUNTIME_STATUS_OK;
}

void config_unmount_save(void)
{
    if (owns_save_mount && fsdevUnmountDevice(save_device) == 0)
        owns_save_mount = false;
}
#endif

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

static RuntimeStatus publish_candidate(const char *candidate, const char *path)
{
    if (rename(candidate, path) == 0)
        return RUNTIME_STATUS_OK;
#ifdef __SWITCH__
    struct stat destination;
    if (stat(path, &destination) != 0 || !S_ISREG(destination.st_mode))
        return RUNTIME_STATUS_IO_ERROR;
    char previous[CARAFE_CONFIG_PATH_CAPACITY + sizeof(".previous")];
    int length = snprintf(previous, sizeof(previous), "%s.previous", path);
    if (length < 0 || (size_t)length >= sizeof(previous) || rename(path, previous) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    if (rename(candidate, path) != 0) {
        (void)rename(previous, path);
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (remove(previous) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return RUNTIME_STATUS_OK;
#else
    return RUNTIME_STATUS_IO_ERROR;
#endif
}

static RuntimeStatus persist_document(const char *path, const char *json, size_t length)
{
    char candidate[CARAFE_CONFIG_PATH_CAPACITY + sizeof(".new-4294967295")];
    RuntimeStatus status = stage_document(path, json, length, candidate, sizeof(candidate));
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = publish_candidate(candidate, path);
    if (status != RUNTIME_STATUS_OK) {
        (void)remove(candidate);
        return status;
    }
#ifdef __SWITCH__
    if (R_FAILED(fsdevCommitDevice("save")))
        return RUNTIME_STATUS_IO_ERROR;
#endif
    return RUNTIME_STATUS_OK;
}

RuntimeStatus config_save(const char *path, const CarafeConfig *config)
{
#ifdef __SWITCH__
    if (!path)
        path = CARAFE_CONFIG_SAVE_OVERRIDE_PATH;
    if (!config_is_switch_save_path(path) || path[strlen(path) - 1] == '/')
        return RUNTIME_STATUS_PERMISSION_DENIED;
    RuntimeStatus mount_status = config_mount_save(true);
    if (mount_status != RUNTIME_STATUS_OK)
        return mount_status;
#else
    if (!path)
        path = CARAFE_CONFIG_FILENAME;
#endif
    if (!*path)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    size_t length;
    RuntimeStatus status = config_serialize(config, NULL, 0, &length);
    if (status != RUNTIME_STATUS_OK)
        return status;
    char *json = malloc(length + 1);
    CarafeConfig *validated = malloc(sizeof(*validated));
    if (!json || !validated) {
        free(json);
        free(validated);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    status = config_serialize(config, json, length + 1, &length);
    if (status == RUNTIME_STATUS_OK)
        status = config_parse(json, length, validated);
    free(validated);
    if (status == RUNTIME_STATUS_OK)
        status = persist_document(path, json, length);
    free(json);
    return status;
}
