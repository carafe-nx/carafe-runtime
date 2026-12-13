#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "../frontend_settings.h"
#include <string.h>
#include "file_system.h"
#include "logging.h"
#include "memory.h"

#include "frontend_abi_internal.h"

enum { PE_COMMAND_CAPACITY = 32767 };

#define SWITCH_WINE_DRIVE_C "save:/switch/wine/drive_c"
#define SWITCH_WINE_SD_DRIVE_C "sdmc:/switch/wine/drive_c"

#define SWITCH_WINE_USER_HOME SWITCH_WINE_DRIVE_C "/users/steamuser"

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

static void set_parameter_string_capacity(WCHAR **cursor, UNICODE_STRING *output, const WCHAR *value,
                                          size_t length, size_t capacity)
{
    output->Buffer = *cursor;
    output->Length = (USHORT)(length * sizeof(WCHAR));
    output->MaximumLength = (USHORT)(capacity * sizeof(WCHAR));
    memcpy(*cursor, value, output->Length);
    (*cursor)[length] = 0;
    *cursor += capacity;
}

static void set_parameter_string(WCHAR **cursor, UNICODE_STRING *output, const WCHAR *value, size_t length)
{
    set_parameter_string_capacity(cursor, output, value, length, length + 1);
}

typedef struct WineGuestEnvironment {
    WCHAR *data;
    size_t length, capacity;
} WineGuestEnvironment;

static void remove_guest_environment_key(WineGuestEnvironment *environment, const WCHAR *name, size_t length)
{
    for (WCHAR *entry = environment->data; *entry; entry += wcslen(entry) + 1) {
        WCHAR *separator = wcschr(entry, '=');
        if (!separator || (size_t)(separator - entry) != length || wcsnicmp(entry, name, length))
            continue;
        size_t entry_length = wcslen(entry) + 1;
        size_t tail = environment->length - (size_t)(entry - environment->data) - entry_length;
        memmove(entry, entry + entry_length, tail * sizeof(*entry));
        environment->length -= entry_length;
        return;
    }
}

static RuntimeStatus set_guest_environment(void *context, const char *name, const char *value)
{
    WineGuestEnvironment *environment = context;
#if CARAFE_ENABLE_CONFIG
    WCHAR key[CARAFE_CONFIG_NAME_CAPACITY];
#else
    enum { WINE_COMPAT_ENVIRONMENT_NAME_CAPACITY = 64 };
    WCHAR key[WINE_COMPAT_ENVIRONMENT_NAME_CAPACITY];
#endif
    size_t name_bytes = strlen(name), value_bytes = strlen(value);
    if (!name_bytes || name_bytes >= sizeof(key) / sizeof(*key))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    size_t key_length = ntdll_umbstowcs(name, name_bytes, key, sizeof(key) / sizeof(*key));
    if (key_length > name_bytes)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    remove_guest_environment_key(environment, key, key_length);
    if (environment->capacity - environment->length < key_length + value_bytes + 2)
        return RUNTIME_STATUS_LIMIT_REACHED;
    WCHAR *entry = environment->data + environment->length - 1;
    memcpy(entry, key, key_length * sizeof(*entry));
    entry[key_length] = '=';
    size_t converted = ntdll_umbstowcs(value, value_bytes, entry + key_length + 1, value_bytes);
    if (converted > value_bytes)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    entry[key_length + 1 + converted] = 0;
    entry[key_length + 2 + converted] = 0;
    environment->length += key_length + 2 + converted;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_frontend_configure_peb(const WineFrontendLaunch *launch, TEB *teb, const WCHAR *path)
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
    size_t directory_capacity = directory_length + 1 > MAX_PATH ? directory_length + 1 : MAX_PATH;
    static const WCHAR environment[] =
        u"ALLUSERSPROFILE=C:\\ProgramData\0"
        u"APPDATA=C:\\users\\steamuser\\AppData\\Roaming\0"
        u"HOMEDRIVE=C:\0"
        u"HOMEPATH=\\users\\steamuser\0"
        u"LOCALAPPDATA=C:\\users\\steamuser\\AppData\\Local\0"
        u"PATH=C:\\windows\\system32;C:\\windows\0"
        u"ProgramData=C:\\ProgramData\0"
        u"PUBLIC=C:\\users\\Public\0"
        u"SystemDrive=C:\0"
        u"SystemRoot=C:\\windows\0"
        u"TEMP=C:\\windows\\temp\0"
        u"TMP=C:\\windows\\temp\0"
        u"USERNAME=steamuser\0"
        u"USERPROFILE=C:\\users\\steamuser\0"
        u"WINEUSERNAME=steamuser\0"
        u"windir=C:\\windows\0";
    static const WCHAR system_dll_path[] = u";C:\\windows\\system32;C:\\windows";
    const WCHAR *renderer_dll_path = u"";
    size_t renderer_dll_path_length = 0;
#if CARAFE_ENABLE_CONFIG
    if (launch->config && launch->config->graphics.renderer == CARAFE_CONFIG_RENDERER_DXVK_VKD3D) {
        static const WCHAR vkd3d_path[] = u"C:\\vkd3d;";
        static const WCHAR vkd3d64_path[] = u"C:\\vkd3d64;";
        bool wow64 = carafe_runtime_image_machine() == GUEST_MACHINE_X86;
        renderer_dll_path = wow64 ? vkd3d_path : vkd3d64_path;
        renderer_dll_path_length = (wow64 ? ARRAY_SIZE(vkd3d_path) : ARRAY_SIZE(vkd3d64_path)) - 1;
    }
#endif
    const WCHAR *guest_environment = environment;
    size_t environment_bytes = sizeof(environment);
    WCHAR *configured_environment = NULL;
    {
        enum { GUEST_ENVIRONMENT_CAPACITY = 64 * 1024 };
        configured_environment = malloc(GUEST_ENVIRONMENT_CAPACITY * sizeof(*configured_environment));
        if (!configured_environment) {
            free(command);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        memcpy(configured_environment, environment, sizeof(environment));
        WineGuestEnvironment settings = {configured_environment, ARRAY_SIZE(environment), GUEST_ENVIRONMENT_CAPACITY};
        status = wine_frontend_emit_environment(launch->config, set_guest_environment, &settings);
        if (status != RUNTIME_STATUS_OK) {
            free(configured_environment);
            free(command);
            return status;
        }
        guest_environment = configured_environment;
        environment_bytes = settings.length * sizeof(*configured_environment);
    }
    SIZE_T size = sizeof(RTL_USER_PROCESS_PARAMETERS) + environment_bytes + sizeof(system_dll_path) +
                  (directory_length + renderer_dll_path_length) * sizeof(WCHAR) +
                  (2 * path_length + command_length + directory_capacity + 3) * sizeof(WCHAR);
    RTL_USER_PROCESS_PARAMETERS *parameters = NULL;
    NTSTATUS allocated = NtAllocateVirtualMemory(NtCurrentProcess(), (void **)&parameters, 0, &size,
                                                  MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(allocated)) {
        free(configured_environment);
        free(command);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *parameters = (RTL_USER_PROCESS_PARAMETERS){.AllocationSize = size, .Size = size,
        .Flags = PROCESS_PARAMS_FLAG_NORMALIZED, .ProcessGroupId = HandleToULong(teb->ClientId.UniqueProcess)};
    WCHAR *cursor = (WCHAR *)(parameters + 1);
    set_parameter_string(&cursor, &parameters->ImagePathName, path, path_length);
    set_parameter_string_capacity(&cursor, &parameters->CurrentDirectory.DosPath, path,
                                  directory_length, directory_capacity);
    set_parameter_string(&cursor, &parameters->WindowTitle, path, path_length);
    set_parameter_string(&cursor, &parameters->CommandLine, command, command_length);
    size_t dll_path_length = renderer_dll_path_length + directory_length + ARRAY_SIZE(system_dll_path) - 1;
    parameters->DllPath = (UNICODE_STRING){.Buffer = cursor, .Length = (USHORT)(dll_path_length * sizeof(WCHAR)),
        .MaximumLength = (USHORT)((dll_path_length + 1) * sizeof(WCHAR))};
    memcpy(cursor, renderer_dll_path, renderer_dll_path_length * sizeof(WCHAR));
    memcpy(cursor + renderer_dll_path_length, path, directory_length * sizeof(WCHAR));
    memcpy(cursor + renderer_dll_path_length + directory_length, system_dll_path, sizeof(system_dll_path));
    cursor += dll_path_length + 1;
    free(command);
    parameters->Environment = cursor;
    parameters->EnvironmentSize = environment_bytes;
    memcpy(cursor, guest_environment, environment_bytes);
    free(configured_environment);
    teb->Peb->ProcessParameters = parameters;
    teb->Peb->ImageBaseAddress = main_module;
    teb->Peb->NumberOfProcessors = cpu_count;
    teb->Peb->ImageSubSystem = main_image_info.SubSystemType;
    teb->Peb->ImageSubSystemMajorVersion = main_image_info.MajorSubsystemVersion;
    teb->Peb->ImageSubSystemMinorVersion = main_image_info.MinorSubsystemVersion;
    set_load_order_app_name(parameters->ImagePathName.Buffer);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_frontend_publish_bootstrap(RuntimeContext *runtime, TEB *teb, uintptr_t entry)
{
    WOW_TEB *wow_teb = get_wow_teb(teb);
    const GuestClientId client = {HandleToULong(teb->ClientId.UniqueProcess), HandleToULong(teb->ClientId.UniqueThread)};
    const GuestProcessEnvironment process = {.native_peb = (uintptr_t)teb->Peb,
        .wow64_peb = wow_teb ? wow_teb->Peb : 0,
        .process_parameters = (uintptr_t)teb->Peb->ProcessParameters,
        .environment = (uintptr_t)teb->Peb->ProcessParameters->Environment};
    const GuestThreadEnvironment thread = {.native_teb = (uintptr_t)teb,
        .wow64_teb = (uintptr_t)wow_teb,
        .tls_slots = (uintptr_t)teb->TlsSlots,
        .wow64_cpu_reserved = wow_teb ? (uintptr_t)teb->TlsSlots[WOW64_TLS_CPURESERVED] : 0};
    return processes_guest_publish_bootstrap(runtime, client, &process, &thread, entry);
}

static size_t child_parameter_string_capacity(const UNICODE_STRING *string)
{
    size_t terminated_size = (size_t)string->Length + sizeof(WCHAR);
    return string->MaximumLength > terminated_size ? string->MaximumLength : terminated_size;
}

NTSTATUS wine_frontend_clone_child_parameters(const RTL_USER_PROCESS_PARAMETERS *source,
                                       RTL_USER_PROCESS_PARAMETERS **out_parameters)
{
    static const size_t string_offsets[] = {
        offsetof(RTL_USER_PROCESS_PARAMETERS, CurrentDirectory.DosPath), offsetof(RTL_USER_PROCESS_PARAMETERS, DllPath),
        offsetof(RTL_USER_PROCESS_PARAMETERS, ImagePathName), offsetof(RTL_USER_PROCESS_PARAMETERS, CommandLine),
        offsetof(RTL_USER_PROCESS_PARAMETERS, WindowTitle), offsetof(RTL_USER_PROCESS_PARAMETERS, Desktop),
        offsetof(RTL_USER_PROCESS_PARAMETERS, ShellInfo), offsetof(RTL_USER_PROCESS_PARAMETERS, RuntimeInfo)
    };
    size_t size = sizeof(*source);
    for (size_t index = 0; index < ARRAY_SIZE(string_offsets); ++index) {
        const UNICODE_STRING *string = (const void *)((const char *)source + string_offsets[index]);
        if (string->Length % sizeof(WCHAR) || string->MaximumLength % sizeof(WCHAR) ||
            string->Length > string->MaximumLength ||
            (string->Length && !string->Buffer) || string->Length > USHRT_MAX - sizeof(WCHAR))
            return STATUS_INVALID_PARAMETER;
        size += child_parameter_string_capacity(string);
    }
    if ((source->EnvironmentSize && !source->Environment) || source->EnvironmentSize > UINT32_MAX - size)
        return STATUS_INVALID_PARAMETER;
    size += source->EnvironmentSize;
    SIZE_T mapped_size = size;
    RTL_USER_PROCESS_PARAMETERS *parameters = NULL;
    NTSTATUS status = NtAllocateVirtualMemory(NtCurrentProcess(), (void **)&parameters, 0, &mapped_size,
                                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(status))
        return status;
    *parameters = *source;
    parameters->Size = (ULONG)size;
    parameters->AllocationSize = (ULONG)mapped_size;
    parameters->CurrentDirectory.Handle = NULL;
    parameters->PackageDependencyData = NULL;
    memset(parameters->DLCurrentDirectory, 0, sizeof(parameters->DLCurrentDirectory));
    WCHAR *cursor = (WCHAR *)(parameters + 1);
    for (size_t index = 0; index < ARRAY_SIZE(string_offsets); ++index) {
        UNICODE_STRING *string = (void *)((char *)parameters + string_offsets[index]);
        const WCHAR *input = string->Buffer;
        if (input && !(source->Flags & PROCESS_PARAMS_FLAG_NORMALIZED))
            input = (const void *)((const char *)source + (uintptr_t)input);
        if (input)
            set_parameter_string_capacity(&cursor, string, input, string->Length / sizeof(WCHAR),
                                          child_parameter_string_capacity(string) / sizeof(WCHAR));
    }
    parameters->Flags |= PROCESS_PARAMS_FLAG_NORMALIZED;
    parameters->Environment = source->EnvironmentSize ? cursor : NULL;
    if (source->EnvironmentSize)
        memcpy(cursor, source->Environment, source->EnvironmentSize);
    *out_parameters = parameters;
    return STATUS_SUCCESS;
}
