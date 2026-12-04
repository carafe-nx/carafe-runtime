#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ntstatus.h>
#define WIN32_NO_STATUS
#include <windef.h>
#include <winbase.h>
#include <winternl.h>
#include <../dlls/ntdll/unix/unix_private.h>

#include "file_system.h"
#include "logging.h"
#include "../wine_bridge_internal.h"

extern unixlib_handle_t __wine_unixlib_handle;
extern unixlib_handle_t wine_nx_get_ntdll_unixlib_handle(void);
extern void wine_nx_init_paths(void);
extern void __wine_syscall_dispatcher(void);
extern NTSTATUS WINAPI wine_nx_pe_unix_call_dispatcher(unixlib_handle_t handle, unsigned int code, void *arguments);
extern void wine_nx_start_user_shared_data_clock(void);
extern void wine_nx_load_apiset_dll(void);
extern NTSTATUS wine_nx_prepare_arm64ec_ntdll(HMODULE module);
extern NTSTATUS wine_nx_loader_bootstrap(const UNICODE_STRING *name);
extern NTSTATUS wine_nx_loader_fixup_main_imports(void);
extern NTSTATUS wine_nx_loader_attach_main(void);
extern void wine_nx_set_active_pe_teb(TEB *teb);
extern void horizon_pin_current_thread(ULONG_PTR requested_mask);
extern void horizon_trace(const char *format, ...);

extern void *wine_nx_syscall_dispatcher_ptr;
extern NTSTATUS (WINAPI *wine_nx_unix_call_dispatcher_ptr)(unixlib_handle_t, unsigned int, void *);

static const char sd_prefix[] = "sdmc:/switch/wine/drive_c/";
static const char romfs_prefix[] = "romfs:/switch/wine/drive_c/";
static const char log_directory[] = "sdmc:/switch/wine/logs";
static const char live_log[] = "sdmc:/switch/wine/logs/autorun_runtime.log";

enum { PE_COMMAND_CAPACITY = 32767, PE_NT_PREFIX_LENGTH = 4, RUNTIME_DIRECTORY_PERMISSIONS = 0777 };

static const char *resolve_guest_path(const char *path, char *buffer, size_t capacity)
{
    if (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) != 0 || access(path, R_OK) == 0)
        return path;
    int written = snprintf(buffer, capacity, "%s%s", romfs_prefix, path + sizeof(sd_prefix) - 1);
    if (written >= 0 && (size_t)written < capacity && access(buffer, R_OK) == 0)
        return buffer;
    return path;
}

static NTSTATUS read_guest_machine(const char *path, GuestMachine *machine)
{
    FILE *image = fopen(path, "rb");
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
    if (!valid || (file_header.Characteristics & IMAGE_FILE_DLL))
        return STATUS_INVALID_IMAGE_FORMAT;
    if ((file_header.Machine == GUEST_MACHINE_X64 || file_header.Machine == GUEST_MACHINE_ARM64) &&
        magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        *machine = file_header.Machine;
        return STATUS_SUCCESS;
    }
    return STATUS_IMAGE_MACHINE_TYPE_MISMATCH;
}

static RuntimeStatus connect_root(RuntimeContext *runtime, GuestMachine machine, GuestObjectHandle *process,
                                  GuestObjectHandle *thread, WineBridgeConnection **connection)
{
    GuestProcessCreateInfo creation = {.image_machine = machine, .access = GUEST_PROCESS_QUERY_LIMITED_ACCESS};
    RuntimeStatus status = processes_guest_process_create(runtime, 0, &creation, process);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestProcess *guest;
    ServerObject *reference;
    status = processes_guest_process_reference(runtime, process->id, process->handle, &guest, &reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = wine_bridge_bind_process(runtime, guest, NULL, NULL);
    server_object_release(reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThreadCreateInfo initial_thread = {.access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    status = processes_guest_thread_create(runtime, process->id, process->id, &initial_thread, thread);
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_connect(runtime, process->id, process->handle, thread->id, connection);
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_bind_current_connection(*connection);
    return status;
}

static NTSTATUS open_image_section(const char *path, const UNICODE_STRING *name, HANDLE *section)
{
    HANDLE file;
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, (UNICODE_STRING *)name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS status = open_unix_file(&file, path, FILE_READ_DATA | SYNCHRONIZE, &attributes, FILE_ATTRIBUTE_NORMAL,
                                    FILE_SHARE_READ | FILE_SHARE_DELETE, FILE_OPEN,
                                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (status != STATUS_SUCCESS) {
        horizon_trace("[BOOT] open image %s: %08x", path, (unsigned int)status);
        return status;
    }
    status = NtCreateSection(section, SECTION_MAP_READ | SECTION_MAP_EXECUTE | SECTION_QUERY,
                             NULL, NULL, PAGE_EXECUTE_READ, SEC_IMAGE, file);
    NTSTATUS closed = NtClose(file);
    if (status != STATUS_SUCCESS)
        horizon_trace("[BOOT] create SEC_IMAGE %s: %08x", path, (unsigned int)status);
    return status == STATUS_SUCCESS ? closed : status;
}

static NTSTATUS map_guest_image(const char *path, const UNICODE_STRING *name, GuestMachine machine)
{
    HANDLE section;
    NTSTATUS status = open_image_section(path, name, &section);
    if (status != STATUS_SUCCESS)
        return status;
    status = virtual_map_main_module(section, machine);
    NTSTATUS closed = NtClose(section);
    return NT_SUCCESS(status) ? closed : status;
}

static bool guest_nt_path(const char *path, WCHAR *buffer, size_t capacity)
{
    unsigned int drive = 'C';
    if (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) == 0)
        path += sizeof(sd_prefix) - 1;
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

static bool append_command_character(WCHAR *command, size_t *used, WCHAR character)
{
    if (*used == PE_COMMAND_CAPACITY - 1)
        return false;
    command[(*used)++] = character;
    return true;
}

static bool quote_argument(WCHAR *command, size_t *used, const WCHAR *argument)
{
    if ((*used && !append_command_character(command, used, ' ')) || !append_command_character(command, used, '"'))
        return false;
    for (;;) {
        size_t slashes = 0;
        while (*argument == '\\') {
            ++slashes;
            ++argument;
        }
        if (*argument == '"' || !*argument)
            slashes = slashes * 2 + (*argument == '"');
        for (size_t index = 0; index < slashes; ++index)
            if (!append_command_character(command, used, '\\'))
                return false;
        if (!*argument)
            return append_command_character(command, used, '"');
        if (!append_command_character(command, used, *argument++))
            return false;
    }
}

static RuntimeStatus build_command(const WineFrontendLaunch *launch, const WCHAR *dos_path, WCHAR *command)
{
    size_t used = 0;
    if (!quote_argument(command, &used, dos_path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    for (int index = 1; index < launch->argc; ++index) {
        size_t bytes = strlen(launch->argv[index]);
        if (bytes >= PE_COMMAND_CAPACITY)
            return RUNTIME_STATUS_LIMIT_REACHED;
        WCHAR *argument = malloc((bytes + 1) * sizeof(*argument));
        if (!argument)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        argument[ntdll_umbstowcs(launch->argv[index], bytes, argument, bytes)] = 0;
        bool appended = quote_argument(command, &used, argument);
        free(argument);
        if (!appended)
            return RUNTIME_STATUS_LIMIT_REACHED;
    }
    command[used] = 0;
    return RUNTIME_STATUS_OK;
}

static void set_parameter_string(WCHAR **cursor, UNICODE_STRING *output, const WCHAR *value, size_t length)
{
    output->Buffer = *cursor;
    output->Length = (USHORT)(length * sizeof(WCHAR));
    output->MaximumLength = output->Length + sizeof(WCHAR);
    memcpy(*cursor, value, output->Length);
    (*cursor)[length] = 0;
    *cursor += length + 1;
}

static RuntimeStatus configure_peb(const WineFrontendLaunch *launch, TEB *teb, const WCHAR *path)
{
    WCHAR *command = malloc(PE_COMMAND_CAPACITY * sizeof(*command));
    if (!command)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = build_command(launch, path, command);
    if (status != RUNTIME_STATUS_OK) {
        free(command);
        return status;
    }
    size_t path_length = wcslen(path), command_length = wcslen(command), directory_length = path_length;
    while (directory_length && path[directory_length - 1] != '\\')
        --directory_length;
    static const WCHAR environment[] = {'S','y','s','t','e','m','R','o','o','t','=','C',':','\\',
                                        'w','i','n','d','o','w','s',0,0};
    SIZE_T size = sizeof(RTL_USER_PROCESS_PARAMETERS) + sizeof(environment) +
                  (2 * path_length + command_length + directory_length + 4) * sizeof(WCHAR);
    RTL_USER_PROCESS_PARAMETERS *parameters = NULL;
    NTSTATUS allocated = NtAllocateVirtualMemory(NtCurrentProcess(), (void **)&parameters, 0, &size,
                                                  MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(allocated)) {
        free(command);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *parameters = (RTL_USER_PROCESS_PARAMETERS){.AllocationSize = size, .Size = size,
        .Flags = PROCESS_PARAMS_FLAG_NORMALIZED, .ProcessGroupId = HandleToULong(teb->ClientId.UniqueProcess)};
    WCHAR *cursor = (WCHAR *)(parameters + 1);
    set_parameter_string(&cursor, &parameters->ImagePathName, path, path_length);
    set_parameter_string(&cursor, &parameters->CurrentDirectory.DosPath, path, directory_length);
    set_parameter_string(&cursor, &parameters->WindowTitle, path, path_length);
    set_parameter_string(&cursor, &parameters->CommandLine, command, command_length);
    free(command);
    parameters->Environment = cursor;
    parameters->EnvironmentSize = sizeof(environment);
    memcpy(cursor, environment, sizeof(environment));
    teb->Peb->ProcessParameters = parameters;
    teb->Peb->ImageBaseAddress = main_module;
    teb->Peb->NumberOfProcessors = cpu_count;
    teb->Peb->ImageSubSystem = main_image_info.SubSystemType;
    teb->Peb->ImageSubSystemMajorVersion = main_image_info.MajorSubsystemVersion;
    teb->Peb->ImageSubSystemMinorVersion = main_image_info.MinorSubsystemVersion;
    set_load_order_app_name(parameters->ImagePathName.Buffer);
    return RUNTIME_STATUS_OK;
}

static NTSTATUS install_arm64ec_cpu(void)
{
    static const char key_path[] = "\\Registry\\Machine\\Software\\Microsoft\\Wow64\\amd64";
    static const WCHAR library[] = {'l','i','b','a','r','m','6','4','e','c','f','e','x','.','d','l','l',0};
    WCHAR path[sizeof(key_path)];
    for (size_t index = 0; index < sizeof(key_path); ++index)
        path[index] = (unsigned char)key_path[index];
    for (size_t index = 1; index < sizeof(key_path); ++index) {
        if (path[index] && path[index] != '\\')
            continue;
        UNICODE_STRING name = {.Buffer = path, .Length = index * sizeof(WCHAR),
                               .MaximumLength = sizeof(path)};
        OBJECT_ATTRIBUTES attributes;
        InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
        HANDLE key;
        NTSTATUS status = NtCreateKey(&key, KEY_CREATE_SUB_KEY | KEY_SET_VALUE, &attributes,
                                      0, NULL, REG_OPTION_NON_VOLATILE, NULL);
        if (!NT_SUCCESS(status))
            return status;
        if (!path[index]) {
            UNICODE_STRING default_value = {0};
            status = NtSetValueKey(key, &default_value, 0, REG_SZ, library, sizeof(library));
        }
        NTSTATUS closed = NtClose(key);
        if (!NT_SUCCESS(status) || !NT_SUCCESS(closed))
            return NT_SUCCESS(status) ? closed : status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS prepare_arm64ec(TEB *teb)
{
    NTSTATUS status = install_arm64ec_cpu();
    if (!NT_SUCCESS(status))
        return status;
    wine_nx_load_apiset_dll();
    char packaged[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = resolve_guest_path("sdmc:/switch/wine/drive_c/windows/system32/ntdll.dll", packaged, sizeof(packaged));
    HANDLE section;
    status = open_image_section(path, NULL, &section);
    if (!NT_SUCCESS(status))
        return status;
    HMODULE ntdll = NULL;
    SIZE_T size = 0;
    status = NtMapViewOfSection(section, NtCurrentProcess(), (void **)&ntdll, 0, 0, NULL, &size,
                                ViewShare, 0, PAGE_EXECUTE_READ);
    NTSTATUS closed = NtClose(section);
    if (status == STATUS_IMAGE_NOT_AT_BASE)
        status = virtual_relocate_module(ntdll);
    if (!NT_SUCCESS(status) || !NT_SUCCESS(closed))
        return NT_SUCCESS(status) ? closed : status;
    status = wine_nx_prepare_arm64ec_ntdll(ntdll);
    if (!NT_SUCCESS(status))
        return status;
    return init_thread_stack(teb, 0, main_image_info.MaximumStackSize, main_image_info.CommittedStackSize);
}

static RuntimeStatus report_startup_status(const char *step, NTSTATUS status)
{
    horizon_trace("[BOOT] %s: %08x", step, (unsigned int)status);
    return status == STATUS_SUCCESS ? RUNTIME_STATUS_OK :
           (status == STATUS_NOT_IMPLEMENTED || status == STATUS_IMAGE_MACHINE_TYPE_MISMATCH) ?
               RUNTIME_STATUS_NOT_SUPPORTED : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus launch_wine(const WineFrontendLaunch *launch, const char *path, GuestMachine machine)
{
    WCHAR name[FILE_SYSTEM_PATH_CAPACITY];
    if (!guest_nt_path(path, name, ARRAY_SIZE(name)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    UNICODE_STRING nt_name;
    init_unicode_string(&nt_name, name);
    main_image_info.Machine = machine;
    wine_nx_init_paths();
    __wine_unixlib_handle = wine_nx_get_ntdll_unixlib_handle();
    wine_nx_syscall_dispatcher_ptr = __wine_syscall_dispatcher;
    wine_nx_unix_call_dispatcher_ptr = wine_nx_pe_unix_call_dispatcher;
    horizon_trace("[BOOT] Wine virtual_init");
    RuntimeStatus status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    virtual_init();
    horizon_trace("[BOOT] Wine virtual_alloc_first_thread_data");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    struct thread_data *thread = virtual_alloc_first_thread_data();
    horizon_trace("[BOOT] Wine server_init_process");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    server_init_process(thread);
    horizon_trace("[BOOT] Wine init_environment");
    init_environment();
    NTSTATUS nt_status = map_guest_image(path, &nt_name, machine);
    if (!NT_SUCCESS(nt_status))
        return report_startup_status("map main image", nt_status);
    virtual_alloc_first_teb();
    TEB *teb = thread->teb;
    wine_nx_set_active_pe_teb(teb);
    init_cpu_info();
    status = configure_peb(launch, teb, name + PE_NT_PREFIX_LENGTH);
    if (status != RUNTIME_STATUS_OK)
        return status;
    wine_nx_start_user_shared_data_clock();
    if (machine == GUEST_MACHINE_X64) {
        nt_status = prepare_arm64ec(teb);
    } else {
        nt_status = wine_nx_loader_bootstrap(&nt_name);
        if (NT_SUCCESS(nt_status))
            nt_status = wine_nx_loader_fixup_main_imports();
        if (NT_SUCCESS(nt_status))
            nt_status = wine_nx_loader_attach_main();
    }
    if (!NT_SUCCESS(nt_status))
        return report_startup_status("prepare PE loader", nt_status);
    get_teb_data(thread)->syscall_table = KeServiceDescriptorTable;
    horizon_pin_current_thread(0);
    SERVER_START_REQ(init_process_done)
    {
        req->teb = wine_server_client_ptr(teb);
        req->peb = wine_server_client_ptr(teb->Peb);
        nt_status = wine_server_call(req);
        thread->suspend = reply->suspend;
    }
    SERVER_END_REQ;
    if (!NT_SUCCESS(nt_status))
        return report_startup_status("complete initial process", nt_status);
    horizon_trace("[BOOT] enter PE %p", main_image_info.TransferAddress);
    signal_start_thread(main_image_info.TransferAddress, teb->Peb, teb);
}

static RuntimeStatus run_frontend(void *context, const WineFrontendLaunch *launch)
{
    (void)context;
    static const char *const directories[] = {
        "sdmc:/switch", "sdmc:/switch/wine", "sdmc:/switch/wine/drive_c", log_directory
    };
    for (size_t index = 0; index < ARRAY_SIZE(directories); ++index)
        if (mkdir(directories[index], RUNTIME_DIRECTORY_PERMISSIONS) != 0 && errno != EEXIST)
            return RUNTIME_STATUS_IO_ERROR;
    RuntimeStatus status = logging_open(launch->runtime, live_log, 0);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!launch->argc || !launch->argv[0][0]) {
        horizon_trace("[BOOT] no guest executable in carafe.json or loader arguments");
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char packaged[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = resolve_guest_path(launch->argv[0], packaged, sizeof(packaged));
    horizon_trace("[BOOT] guest %s", path);
    GuestMachine machine;
    NTSTATUS image_status = read_guest_machine(path, &machine);
    if (image_status != STATUS_SUCCESS)
        return report_startup_status("read guest PE header", image_status);
    GuestObjectHandle process = {0}, thread = {0};
    WineBridgeConnection *connection = NULL;
    status = connect_root(launch->runtime, machine, &process, &thread, &connection);
    if (status == RUNTIME_STATUS_OK)
        status = launch_wine(launch, path, machine);
    if (connection) {
        RuntimeStatus disconnected = wine_bridge_disconnect(connection);
        if (status == RUNTIME_STATUS_OK)
            status = disconnected;
    }
    if (thread.id) {
        RuntimeStatus exited = processes_guest_thread_exit(launch->runtime, thread.id, EXIT_FAILURE);
        if (status == RUNTIME_STATUS_OK)
            status = exited;
    }
    if (process.id) {
        RuntimeStatus destroyed = processes_guest_process_destroy_failed(launch->runtime, process.id, EXIT_FAILURE);
        if (status == RUNTIME_STATUS_OK)
            status = destroyed;
    }
    if (status != RUNTIME_STATUS_OK)
        horizon_trace("[BOOT] startup ended: %s", runtime_status_to_string(status));
    return status;
}

const WineFrontendOps *wine_bridge_linked_frontend(void)
{
    static const WineFrontendOps operations = {.run = run_frontend};
    return &operations;
}
