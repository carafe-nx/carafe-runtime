#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "../hid_devices.h"
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>
#include "file_system.h"
#include "logging.h"
#include "memory.h"
#include "registry.h"

#include "frontend_abi_internal.h"
#include "display_settings_abi.h"
#include "../native_file_lookup.h"

extern void carafe_runtime_tracef(const char *format, ...);

_Static_assert(GUEST_PE32_MAGIC == IMAGE_NT_OPTIONAL_HDR32_MAGIC &&
               GUEST_PE32_PLUS_MAGIC == IMAGE_NT_OPTIONAL_HDR64_MAGIC, "Wine PE header magic");

#define SWITCH_WINE_DRIVE_C FILE_SYSTEM_SWITCH_DRIVE_C
#define SWITCH_WINE_SD_DRIVE_C "sdmc:/switch/wine/drive_c"
#define SWITCH_WINE_USER_HOME SWITCH_WINE_DRIVE_C "/users/steamuser"

enum { RUNTIME_DIRECTORY_PERMISSIONS = 0777 };

static const char sd_prefix[] = SWITCH_WINE_SD_DRIVE_C "/";
static const char save_prefix[] = SWITCH_WINE_DRIVE_C "/";
static const char romfs_prefix[] = "romfs:/switch/wine/drive_c/";
static const char title_directory[] = "sdmc:/switch/carafe";
static const char standalone_log_directory[] = "sdmc:/switch/wine/logs";
static const char runtime_log_name[] = "carafe-runtime.log";

static RegistryStore *session_registry;
static char runtime_log_path[FILE_SYSTEM_PATH_CAPACITY];

const char *wine_frontend_resolve_guest_path(const char *path, char *buffer, size_t capacity)
{
    if (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) != 0)
        return path;
    int saved = snprintf(buffer, capacity, "%s%s", save_prefix, path + sizeof(sd_prefix) - 1);
    if (saved >= 0 && (size_t)saved < capacity && access(buffer, R_OK) == 0)
        return buffer;
    if (access(path, R_OK) == 0)
        return path;
    int written = snprintf(buffer, capacity, "%s%s", romfs_prefix, path + sizeof(sd_prefix) - 1);
    if (written >= 0 && (size_t)written < capacity && access(buffer, R_OK) == 0)
        return buffer;
    return path;
}

NTSTATUS wine_frontend_read_guest_machine(const char *path, GuestMachine *machine, GuestExecutionMode *mode)
{
    FILE *image = wine_native_open_read_file(wine_bridge_active_runtime(), path);
    if (!image)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    IMAGE_DOS_HEADER dos_header;
    DWORD signature;
    IMAGE_FILE_HEADER file_header;
    WORD magic;
    bool valid = fread(&dos_header, sizeof(dos_header), 1, image) == 1 &&
                 dos_header.e_magic == IMAGE_DOS_SIGNATURE && dos_header.e_lfanew >= (LONG)sizeof(dos_header) &&
                 fseek(image, dos_header.e_lfanew, SEEK_SET) == 0 && fread(&signature, sizeof(signature), 1, image) == 1 &&
                 signature == IMAGE_NT_SIGNATURE && fread(&file_header, sizeof(file_header), 1, image) == 1 &&
                 fread(&magic, sizeof(magic), 1, image) == 1;
    if (fclose(image) != 0)
        return STATUS_IO_DEVICE_ERROR;
    if (!valid || file_header.SizeOfOptionalHeader < sizeof(magic) ||
        (file_header.Characteristics & IMAGE_FILE_DLL))
        return STATUS_INVALID_IMAGE_FORMAT;
    if (processes_guest_pe_execution_mode(file_header.Machine, magic, mode) != RUNTIME_STATUS_OK)
        return STATUS_IMAGE_MACHINE_TYPE_MISMATCH;
    *machine = file_header.Machine;
    return STATUS_SUCCESS;
}

RuntimeStatus wine_frontend_bind_root_registry(RuntimeContext *runtime, GuestProcess *guest)
{
    RegistryStore *store;
    RuntimeStatus status = registry_store_open_title(NULL, &store);
    if (status == RUNTIME_STATUS_OK) {
        if (windowing_hid_presented(runtime))
            status = wine_hid_register_interfaces(store);
        if (status == RUNTIME_STATUS_OK)
            status = registry_bind_guest(runtime, guest, store);
        if (status == RUNTIME_STATUS_OK) {
            session_registry = store;
            wine_bridge_display_settings_set_registry(store);
        } else
            registry_store_release(store);
    }
    return status;
}

static bool ensure_directory(const char *path)
{
    if (mkdir(path, RUNTIME_DIRECTORY_PERMISSIONS) == 0)
        return true;
    struct stat information;
    return errno == EEXIST && stat(path, &information) == 0 && S_ISDIR(information.st_mode);
}

RuntimeStatus wine_frontend_prepare_wine_profile(void)
{
    static const char *const directories[] = {
        "save:/switch", "save:/switch/wine", SWITCH_WINE_DRIVE_C,
        SWITCH_WINE_DRIVE_C "/Program Files", SWITCH_WINE_DRIVE_C "/Program Files (x86)",
        SWITCH_WINE_DRIVE_C "/windows", SWITCH_WINE_DRIVE_C "/windows/temp",
        SWITCH_WINE_DRIVE_C "/ProgramData", SWITCH_WINE_DRIVE_C "/users",
        SWITCH_WINE_DRIVE_C "/users/Public", SWITCH_WINE_DRIVE_C "/users/Public/Desktop",
        SWITCH_WINE_DRIVE_C "/users/Public/Documents", SWITCH_WINE_DRIVE_C "/users/Public/Downloads",
        SWITCH_WINE_DRIVE_C "/users/Public/Music", SWITCH_WINE_DRIVE_C "/users/Public/Pictures",
        SWITCH_WINE_DRIVE_C "/users/Public/Videos",
        SWITCH_WINE_USER_HOME, SWITCH_WINE_USER_HOME "/AppData", SWITCH_WINE_USER_HOME "/AppData/Local",
        SWITCH_WINE_USER_HOME "/AppData/Local/Temp",
        SWITCH_WINE_USER_HOME "/AppData/Local/Microsoft",
        SWITCH_WINE_USER_HOME "/AppData/Local/Microsoft/Windows",
        SWITCH_WINE_USER_HOME "/AppData/Local/Microsoft/Windows/INetCache",
        SWITCH_WINE_USER_HOME "/AppData/Local/Microsoft/Windows/INetCookies",
        SWITCH_WINE_USER_HOME "/AppData/Local/Microsoft/Windows/History",
        SWITCH_WINE_USER_HOME "/AppData/LocalLow", SWITCH_WINE_USER_HOME "/AppData/Roaming",
        SWITCH_WINE_USER_HOME "/Desktop", SWITCH_WINE_USER_HOME "/Documents", SWITCH_WINE_USER_HOME "/Downloads",
        SWITCH_WINE_USER_HOME "/Favorites", SWITCH_WINE_USER_HOME "/Music", SWITCH_WINE_USER_HOME "/Pictures",
        SWITCH_WINE_USER_HOME "/Recent", SWITCH_WINE_USER_HOME "/Saved Games",
        SWITCH_WINE_USER_HOME "/SendTo", SWITCH_WINE_USER_HOME "/Start Menu",
        SWITCH_WINE_USER_HOME "/Templates", SWITCH_WINE_USER_HOME "/Videos"
    };
    for (size_t index = 0; index < ARRAY_SIZE(directories); ++index) {
        if (!ensure_directory(directories[index])) {
            carafe_runtime_tracef("[BOOT] cannot prepare Windows profile directory: %s", directories[index]);
            return RUNTIME_STATUS_IO_ERROR;
        }
    }
    return file_system_commit_title_save();
}

RuntimeStatus wine_frontend_locate_runtime_log(void)
{
    static const char *const directories[] = {
        "sdmc:/switch", "sdmc:/switch/wine"
    };
    for (size_t index = 0; index < ARRAY_SIZE(directories); ++index)
        if (!ensure_directory(directories[index]))
            return RUNTIME_STATUS_IO_ERROR;

    uint64_t program_id = 0;
    char directory[FILE_SYSTEM_PATH_CAPACITY];
    if (R_SUCCEEDED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) && program_id) {
        int length = snprintf(directory, sizeof(directory), "%s/%016" PRIx64, title_directory, program_id);
        if (length < 0 || (size_t)length > sizeof(directory) - sizeof("/logs"))
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (!ensure_directory(title_directory) || !ensure_directory(directory))
            return RUNTIME_STATUS_IO_ERROR;
        memcpy(directory + length, "/logs", sizeof("/logs"));
    } else {
        memcpy(directory, standalone_log_directory, sizeof(standalone_log_directory));
    }
    if (!ensure_directory(directory))
        return RUNTIME_STATUS_IO_ERROR;
    int length = snprintf(runtime_log_path, sizeof(runtime_log_path), "%s/%s", directory, runtime_log_name);
    if (length < 0 || (size_t)length >= sizeof(runtime_log_path)) {
        runtime_log_path[0] = 0;
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_frontend_open_runtime_log(RuntimeContext *runtime)
{
    RuntimeStatus status = wine_frontend_locate_runtime_log();
    if (status == RUNTIME_STATUS_OK)
        status = logging_open(runtime, runtime_log_path, 0);
    if (status != RUNTIME_STATUS_OK)
        runtime_log_path[0] = 0;
    return status;
}


RuntimeStatus wine_frontend_bind_child_registry(RuntimeContext *runtime, GuestProcess *guest)
{
    return registry_bind_guest(runtime, guest, session_registry);
}

void wine_frontend_release_registry(void)
{
    registry_store_release(session_registry);
    session_registry = NULL;
}

bool wine_frontend_guest_nt_path(const char *path, WCHAR *buffer, size_t capacity)
{
    unsigned int drive = 'C';
    if (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) == 0)
        path += sizeof(sd_prefix) - 1;
    else if (strncmp(path, save_prefix, sizeof(save_prefix) - 1) == 0)
        path += sizeof(save_prefix) - 1;
    else if (strncmp(path, romfs_prefix, sizeof(romfs_prefix) - 1) == 0)
        path += sizeof(romfs_prefix) - 1;
    else if (strncmp(path, "sdmc:/", sizeof("sdmc:/") - 1) == 0) {
        drive = 'Z';
        path += sizeof("sdmc:/") - 1;
    } else
        return false;
    const WCHAR prefix[] = {'\\', '?', '?', '\\', drive, ':', '\\'};
    size_t bytes = strlen(path);
    if (bytes >= capacity - ARRAY_SIZE(prefix))
        return false;
    memcpy(buffer, prefix, sizeof(prefix));
    size_t end = ARRAY_SIZE(prefix) + ntdll_umbstowcs(path, bytes, buffer + ARRAY_SIZE(prefix),
                                                       capacity - ARRAY_SIZE(prefix) - 1);
    for (size_t index = ARRAY_SIZE(prefix); index < end; ++index)
        if (buffer[index] == '/')
            buffer[index] = '\\';
    buffer[end] = 0;
    return true;
}


const char *wine_frontend_runtime_log_path(void)
{
    return runtime_log_path[0] ? runtime_log_path : NULL;
}

RuntimeStatus wine_frontend_locate_recovery(char *path, size_t capacity)
{
    uint64_t program_id;
    if (R_FAILED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) || !program_id)
        return RUNTIME_STATUS_NOT_FOUND;
    int length = snprintf(path, capacity, "%s/%016" PRIx64 "/carafe-error.txt", title_directory, program_id);
    return length < 0 || (size_t)length >= capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}
