#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "async_io.h"
#include "file_system.h"
#include "logging.h"
#include "memory.h"
#include "runtime.h"
#include "../../../src/modules/file_system/internal/file_system_internal.h"
#include "../../../src/modules/file_system/internal/romfs_index.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum {
    ALL_SHARING = FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_WRITE | FILE_SYSTEM_SHARE_DELETE,
    READ_WRITE = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA,
    GAME_FILE_SIZE = 8
};

struct GuestProcess { unsigned test_id; };

typedef struct Fixture {
    RuntimeContext *runtime;
    GuestProcess first;
    GuestProcess second;
    char root[FILE_SYSTEM_PATH_CAPACITY];
    char drive_c[FILE_SYSTEM_PATH_CAPACITY];
} Fixture;

static void join_path(char *output, const char *root, const char *name)
{
    int written = snprintf(output, FILE_SYSTEM_PATH_CAPACITY, "%s/%s", root, name);
    CHECK(written > 0 && written < FILE_SYSTEM_PATH_CAPACITY);
}

static void start_fixture(Fixture *fixture)
{
    static const RuntimeModule synchronization = {.name = "synchronization"};
    static const RuntimeModule processes = {.name = "processes"};
    strcpy(fixture->root, "/tmp/carafe-file-system-XXXXXX");
    CHECK(mkdtemp(fixture->root));
    join_path(fixture->drive_c, fixture->root, "Drive_C");
    CHECK(!mkdir(fixture->drive_c, 0700));
    CHECK(runtime_create(&fixture->runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &synchronization) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &processes) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &logging_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &carafe_module_memory) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &async_io_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &carafe_module_file_system) == RUNTIME_STATUS_OK);
    CHECK(runtime_initialize(fixture->runtime) == RUNTIME_STATUS_OK);
    CHECK(file_system_set_roots(fixture->runtime, fixture->drive_c, fixture->root) == FILE_SYSTEM_SUCCESS);
}

static FileSystemReply execute(Fixture *fixture, GuestProcess *process, FileSystemOperation operation,
                                FileSystemRequest request, FileSystemStatus expected)
{
    FileSystemIoResult immediate = {FILE_SYSTEM_UNSUCCESSFUL, UINT64_MAX};
    request.immediate_result = &immediate;
    FileSystemReply reply;
    FileSystemStatus status = file_system_execute(fixture->runtime, process, operation, &request, &reply);
    if (status != expected)
        fprintf(stderr, "operation %#x produced %#x, expected %#x\n", (unsigned)operation, status, expected);
    CHECK(status == expected);
    CHECK(reply.io.status == status);
    if (status == FILE_SYSTEM_PENDING)
        CHECK(immediate.status == FILE_SYSTEM_UNSUCCESSFUL && immediate.information == UINT64_MAX);
    else
        CHECK(immediate.status == status && immediate.information == reply.io.information);
    return reply;
}

static ServerHandle open_path(Fixture *fixture, GuestProcess *process, const char *path, uint32_t access,
                               uint32_t share, uint32_t options, FileSystemDisposition disposition,
                               FileSystemStatus status)
{
    FileSystemRequest request = {.arguments.open = {path, access, share, options, disposition}};
    FileSystemReply reply = execute(fixture, process, FILE_SYSTEM_OP_OPEN, request, status);
    CHECK((reply.value.handle != SERVER_HANDLE_INVALID) == (status == FILE_SYSTEM_SUCCESS));
    return reply.value.handle;
}

static void make_file(Fixture *fixture, const char *path)
{
    ServerHandle file = open_path(fixture, NULL, path, READ_WRITE, ALL_SHARING, 0,
                                  FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_CLOSE, (FileSystemRequest){.handle = file}, FILE_SYSTEM_SUCCESS);
}

static void close_file(Fixture *fixture, GuestProcess *process, ServerHandle handle)
{
    execute(fixture, process, FILE_SYSTEM_OP_CLOSE, (FileSystemRequest){.handle = handle}, FILE_SYSTEM_SUCCESS);
}

static void test_paths(Fixture *fixture)
{
    ServerHandle directory = open_path(fixture, NULL, "C:\\Game", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    close_file(fixture, NULL, directory);
    make_file(fixture, "C:\\Game\\Éclair.TXT");

    char translated[FILE_SYSTEM_PATH_CAPACITY], expected[FILE_SYSTEM_PATH_CAPACITY];
    join_path(expected, fixture->drive_c, "Game/Éclair.TXT");
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "\\??\\c:\\GAME//.\\éclair.txt", false, translated,
                                 sizeof(translated)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(translated, expected));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "\\\\?\\z:\\drive_c\\Game\\other.bin", true, translated,
                                 sizeof(translated)) == FILE_SYSTEM_SUCCESS);
    join_path(expected, fixture->drive_c, "Game/other.bin");
    CHECK(!strcmp(translated, expected));
    CHECK(file_system_host_to_nt(fixture->runtime, expected, translated, sizeof(translated)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(translated, "\\??\\C:\\Game\\other.bin"));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "D:\\Game", false, translated,
                                 sizeof(translated)) == FILE_SYSTEM_PATH_NOT_FOUND);
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\..\\outside", false, translated,
                                 sizeof(translated)) == FILE_SYSTEM_NAME_INVALID);
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\Game", false, translated, 3) == FILE_SYSTEM_NAME_TOO_LONG);
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\", false, translated,
                                 sizeof(translated)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(translated, fixture->drive_c));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "\\DosDevices\\C:", false, translated,
                                 sizeof(translated)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(translated, fixture->drive_c));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\\xff", false, translated,
                                 sizeof(translated)) == FILE_SYSTEM_NAME_INVALID);
}

static void test_bundled_resources(Fixture *fixture)
{
    char resources[FILE_SYSTEM_PATH_CAPACITY], host_path[FILE_SYSTEM_PATH_CAPACITY];
    join_path(resources, fixture->root, "resources");
    CHECK(mkdir(resources, 0700) == 0);
    join_path(host_path, resources, "table.bin");
    int descriptor = open(host_path, O_CREAT | O_WRONLY, 0600);
    CHECK(descriptor >= 0);
    CHECK(write(descriptor, "data", 4) == 4);
    CHECK(close(descriptor) == 0);

    FileSystemState *state = file_system_lock_state(fixture->runtime);
    CHECK(state);
    state->resource_root = resources;
    file_system_unlock_state();
    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_host_to_nt(fixture->runtime, host_path, nt_path, sizeof(nt_path)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(nt_path, "\\Device\\CarafeResources\\table.bin"));
    ServerHandle handle = open_path(fixture, &fixture->first, nt_path, FILE_SYSTEM_READ_DATA, ALL_SHARING, 0,
                                    FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemDescriptor exported;
    CHECK(file_system_export_descriptor(fixture->runtime, &fixture->first, handle, FILE_SYSTEM_READ_DATA,
                                        false, &exported) == FILE_SYSTEM_SUCCESS);
    char data[4];
    CHECK(read(exported.descriptor, data, sizeof(data)) == sizeof(data));
    CHECK(!memcmp(data, "data", sizeof(data)));
    CHECK(close(exported.descriptor) == 0);
    free(exported.name);
    close_file(fixture, &fixture->first, handle);
    open_path(fixture, &fixture->first, nt_path, READ_WRITE, ALL_SHARING, 0,
              FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_ACCESS_DENIED);
    open_path(fixture, &fixture->first, "\\Device\\CarafeResources\\..\\outside", FILE_SYSTEM_READ_DATA,
              ALL_SHARING, 0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_NAME_INVALID);
    state = file_system_lock_state(fixture->runtime);
    CHECK(state);
    state->resource_root = NULL;
    file_system_unlock_state();
    CHECK(unlink(host_path) == 0);
    CHECK(rmdir(resources) == 0);
}

static bool equal_name(const FileSystemDirectoryEntry *entry, const uint16_t *name, size_t length)
{
    return entry->name_length == length && !memcmp(entry->name, name, length * sizeof(*name));
}

static void test_directory_cursor(Fixture *fixture)
{
    make_file(fixture, "C:\\Game\\ÉLAN.txt");
    make_file(fixture, "C:\\Game\\NoExt");
    make_file(fixture, "C:\\Game\\Long File Name.txt");
    ServerHandle directory = open_path(fixture, NULL, "C:\\Game", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    static const uint16_t mask[] = {0x00e9, '*', '.', 'T', 'X', 'T'};
    static const uint16_t first_name[] = {0x00c9, 'c', 'l', 'a', 'i', 'r', '.', 'T', 'X', 'T'};
    static const uint16_t second_name[] = {0x00c9, 'L', 'A', 'N', '.', 't', 'x', 't'};
    FileSystemDirectoryEntry entry;
    FileSystemRequest request = {.handle = directory, .arguments.enumerate = {
        .mask = mask, .mask_length = sizeof(mask) / sizeof(*mask), .entries = &entry
    }};
    execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_BUFFER_TOO_SMALL);
    request.arguments.enumerate.capacity = 1;
    FileSystemReply reply = execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    CHECK(reply.io.information == 1 && entry.info.identity.valid);
    bool was_first = equal_name(&entry, first_name, sizeof(first_name) / sizeof(*first_name));
    if (!was_first)
        CHECK(equal_name(&entry, second_name, sizeof(second_name) / sizeof(*second_name)));
    request.arguments.enumerate.mask = NULL;
    request.arguments.enumerate.mask_length = 0;
    reply = execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    CHECK(reply.io.information == 1);
    if (was_first)
        CHECK(equal_name(&entry, second_name, sizeof(second_name) / sizeof(*second_name)));
    else
        CHECK(equal_name(&entry, first_name, sizeof(first_name) / sizeof(*first_name)));
    execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_NO_MORE_FILES);

    request.arguments.enumerate.restart = true;
    execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    if (was_first)
        CHECK(equal_name(&entry, first_name, sizeof(first_name) / sizeof(*first_name)));
    else
        CHECK(equal_name(&entry, second_name, sizeof(second_name) / sizeof(*second_name)));

    static const uint16_t dos_mask[] = {'N', 'o', 'E', 'x', 't', '>', '"'};
    static const uint16_t no_extension[] = {'N', 'o', 'E', 'x', 't'};
    request.arguments.enumerate.mask = dos_mask;
    request.arguments.enumerate.mask_length = sizeof(dos_mask) / sizeof(*dos_mask);
    execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    CHECK(equal_name(&entry, no_extension, sizeof(no_extension) / sizeof(*no_extension)));

    static const uint16_t short_mask[] = {'L', 'O', 'N', 'G', '~', '?', '?', '?', '.', 'T', 'X', 'T'};
    request.arguments.enumerate.mask = short_mask;
    request.arguments.enumerate.mask_length = sizeof(short_mask) / sizeof(*short_mask);
    execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    CHECK(entry.short_name_length == 12 && entry.name_length == 18);
    close_file(fixture, NULL, directory);
}

static void test_sharing_and_locks(Fixture *fixture)
{
    ServerHandle first = open_path(fixture, &fixture->first, "C:\\data.bin", READ_WRITE,
        FILE_SYSTEM_SHARE_READ, 0, FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    open_path(fixture, &fixture->second, "C:\\DATA.BIN", READ_WRITE, ALL_SHARING,
              0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SHARING_VIOLATION);
    open_path(fixture, &fixture->second, "C:\\DATA.BIN", FILE_SYSTEM_READ_DATA, FILE_SYSTEM_SHARE_READ,
              0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SHARING_VIOLATION);
    ServerHandle metadata = open_path(fixture, &fixture->second, "C:\\data.bin", 0, 0, 0,
                                      FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    close_file(fixture, &fixture->second, metadata);
    ServerHandle second = open_path(fixture, &fixture->second, "Z:\\Drive_C\\Data.bin", FILE_SYSTEM_READ_DATA,
        ALL_SHARING, 0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemRequest range = {.handle = first, .arguments.range = {.offset = 0, .length = 4, .key = 7, .exclusive = true}};
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_LOCK, range, FILE_SYSTEM_SUCCESS);
    range.handle = second;
    execute(fixture, &fixture->second, FILE_SYSTEM_OP_LOCK, range, FILE_SYSTEM_LOCK_NOT_GRANTED);
    char buffer[4];
    FileSystemRequest read = {.handle = second, .arguments.read = {.buffer = buffer, .size = sizeof(buffer), .offset = 0}};
    execute(fixture, &fixture->second, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_FILE_LOCK_CONFLICT);
    read.handle = first;
    read.arguments.read.key = 7;
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_END_OF_FILE);
    range.handle = first;
    range.arguments.range.key = 3;
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_UNLOCK, range, FILE_SYSTEM_RANGE_NOT_LOCKED);
    range.arguments.range.key = 7;
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_UNLOCK, range, FILE_SYSTEM_SUCCESS);
    range.arguments.range.exclusive = false;
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_LOCK, range, FILE_SYSTEM_SUCCESS);
    range.handle = second;
    execute(fixture, &fixture->second, FILE_SYSTEM_OP_LOCK, range, FILE_SYSTEM_SUCCESS);
    FileSystemRequest write = {.handle = first, .arguments.write = {.buffer = "test", .size = 4, .offset = 0, .key = 7}};
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_FILE_LOCK_CONFLICT);
    CHECK(runtime_notify_process_exited(fixture->runtime, &fixture->first) == RUNTIME_STATUS_OK);
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_INVALID_HANDLE);
    close_file(fixture, &fixture->second, second);
}

static void test_identity(Fixture *fixture)
{
    char original[FILE_SYSTEM_PATH_CAPACITY], alias[FILE_SYSTEM_PATH_CAPACITY];
    join_path(original, fixture->drive_c, "data.bin");
    join_path(alias, fixture->drive_c, "alias.bin");
    CHECK(!link(original, alias));
    make_file(fixture, "C:\\different.bin");

    ServerHandle first = open_path(fixture, NULL, "C:\\Data.bin", FILE_SYSTEM_READ_DATA, ALL_SHARING, 0,
                                    FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    ServerHandle second = open_path(fixture, NULL, "C:\\alias.bin", 0, 0, 0,
                                     FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    ServerHandle third = open_path(fixture, NULL, "C:\\different.bin", 0, 0, 0,
                                    FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemReply first_info = execute(fixture, NULL, FILE_SYSTEM_OP_QUERY, (FileSystemRequest){.handle = first},
                                         FILE_SYSTEM_SUCCESS);
    FileSystemReply second_info = execute(fixture, NULL, FILE_SYSTEM_OP_QUERY, (FileSystemRequest){.handle = second},
                                          FILE_SYSTEM_SUCCESS);
    CHECK(first_info.value.info.identity.valid && first_info.value.info.identity.file != 0);
    CHECK(first_info.value.info.identity.file == second_info.value.info.identity.file);
    CHECK(first_info.value.info.identity.volume == second_info.value.info.identity.volume);

    uint32_t same = 2;
    FileSystemRequest request = {.handle = first, .arguments.control = {
        FILE_SYSTEM_COMPARE_FILE_IDENTITY, &second, sizeof(second), &same, sizeof(same)
    }};
    ServerRequest message = {FILE_SYSTEM_OP_CONTROL, &request, sizeof(request)};
    FileSystemReply answer;
    ServerReply reply = {&answer, sizeof(answer), 0};
    CHECK(server_bus_dispatch(runtime_server_bus(fixture->runtime), fixture->runtime, NULL, &message,
                              &reply) == RUNTIME_STATUS_OK);
    CHECK(reply.size == sizeof(answer) && answer.io.status == FILE_SYSTEM_SUCCESS && same == 1);
    request.arguments.control.input = &third;
    execute(fixture, NULL, FILE_SYSTEM_OP_CONTROL, request, FILE_SYSTEM_SUCCESS);
    CHECK(same == 0);
    close_file(fixture, NULL, first);
    close_file(fixture, NULL, second);
    close_file(fixture, NULL, third);
    CHECK(!unlink(alias));
}

static void test_namespace_handle_without_data_access(Fixture *fixture)
{
    const char *source = "C:\\namespace.bin";
    const char *destination = "C:\\renamed-namespace.bin";
    ServerHandle writer = open_path(fixture, NULL, source, FILE_SYSTEM_WRITE_DATA, ALL_SHARING, 0,
                                    FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    FileSystemRequest write = {.handle = writer, .arguments.write = {"data", 4, 0, 0}};
    execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_SUCCESS);
    close_file(fixture, NULL, writer);

    ServerHandle operation = open_path(fixture, NULL, source, FILE_SYSTEM_DELETE_ACCESS, ALL_SHARING, 0,
                                       FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemDescriptor descriptor;
    CHECK(file_system_export_descriptor(fixture->runtime, NULL, operation, 0, false, &descriptor) ==
          FILE_SYSTEM_INVALID_DEVICE_REQUEST);
    CHECK(descriptor.descriptor == -1);
    FileSystemRequest object = {.handle = operation};
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY, object, FILE_SYSTEM_SUCCESS).value.info.size == 4);
    char content;
    FileSystemRequest read = {.handle = operation, .arguments.read = {&content, 1, 0, 0}};
    execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_ACCESS_DENIED);

    FileSystemRequest rename = {.handle = operation, .arguments.rename = {destination, false}};
    execute(fixture, NULL, FILE_SYSTEM_OP_RENAME, rename, FILE_SYSTEM_SUCCESS);
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY, object, FILE_SYSTEM_SUCCESS).value.info.size == 4);
    object.arguments.delete_pending = true;
    execute(fixture, NULL, FILE_SYSTEM_OP_SET_DELETE, object, FILE_SYSTEM_SUCCESS);
    close_file(fixture, NULL, operation);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, (FileSystemRequest){.arguments.query_path = destination},
            FILE_SYSTEM_NAME_NOT_FOUND);
}

static void test_cache_and_mutation(Fixture *fixture)
{
    ServerHandle writer = open_path(fixture, NULL, "C:\\data.bin", READ_WRITE | FILE_SYSTEM_DELETE_ACCESS,
        ALL_SHARING, 0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    ServerHandle reader = open_path(fixture, NULL, "C:\\DATA.BIN", FILE_SYSTEM_READ_DATA, ALL_SHARING, 0,
        FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    char buffer[GAME_FILE_SIZE];
    FileSystemRequest read = {.handle = reader, .arguments.read = {buffer, sizeof(buffer), 0, 0}};
    execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_END_OF_FILE);
    FileSystemRequest query = {.arguments.query_path = "C:\\DATA.BIN"};
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS).value.info.size == 0);
    FileSystemRequest write = {.handle = writer, .arguments.write = {
        "abcd", 4, FILE_SYSTEM_USE_FILE_POSITION, 0
    }};
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_SUCCESS).io.information == 4);
    write.arguments.write.buffer = "EFGH";
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_SUCCESS).io.information == 4);
    char path[FILE_SYSTEM_PATH_CAPACITY];
    join_path(path, fixture->drive_c, "data.bin");
    struct stat disk_info;
    CHECK(!stat(path, &disk_info) && !disk_info.st_size);
    CHECK(file_system_stat_open_file(fixture->runtime, NULL, path, &disk_info) == FILE_SYSTEM_SUCCESS);
    CHECK(disk_info.st_size == GAME_FILE_SIZE);
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS).value.info.size == GAME_FILE_SIZE);
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_SUCCESS).io.information == GAME_FILE_SIZE);
    CHECK(!memcmp(buffer, "abcdEFGH", GAME_FILE_SIZE));

    write.arguments.write.buffer = "ZZ";
    write.arguments.write.size = 2;
    write.arguments.write.offset = 1;
    execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_SUCCESS);
    CHECK(!memcmp(buffer, "aZZdEFGH", GAME_FILE_SIZE));
    FileSystemRequest seek = {.handle = reader, .arguments.seek = {-2, FILE_SYSTEM_SEEK_END}};
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_SEEK, seek, FILE_SYSTEM_SUCCESS).value.position == 6);
    read.arguments.read.offset = FILE_SYSTEM_USE_FILE_POSITION;
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_SUCCESS).io.information == 2);
    CHECK(!memcmp(buffer, "GH", 2));
    FileSystemRequest truncate = {.handle = writer, .arguments.truncate_size = 3};
    execute(fixture, NULL, FILE_SYSTEM_OP_TRUNCATE, truncate, FILE_SYSTEM_SUCCESS);
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS).value.info.size == 3);
    execute(fixture, NULL, FILE_SYSTEM_OP_FLUSH, (FileSystemRequest){.handle = writer}, FILE_SYSTEM_SUCCESS);

    FileSystemRequest rename = {.handle = writer, .arguments.rename = {"C:\\different.bin", false}};
    execute(fixture, NULL, FILE_SYSTEM_OP_RENAME, rename, FILE_SYSTEM_NAME_COLLISION);
    rename.arguments.rename.replace = true;
    execute(fixture, NULL, FILE_SYSTEM_OP_RENAME, rename, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_NAME_NOT_FOUND);
    query.arguments.query_path = "C:\\different.bin";
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS).value.info.size == 3);
    execute(fixture, NULL, FILE_SYSTEM_OP_SET_DELETE, (FileSystemRequest){.handle = writer, .arguments.delete_pending = true},
            FILE_SYSTEM_SUCCESS);
    open_path(fixture, NULL, "C:\\different.bin", FILE_SYSTEM_READ_DATA, ALL_SHARING, 0,
              FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_DELETE_PENDING);
    close_file(fixture, NULL, writer);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS);
    close_file(fixture, NULL, reader);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_NAME_NOT_FOUND);
    join_path(path, fixture->drive_c, "different.bin");
    CHECK(file_system_stat_open_file(fixture->runtime, NULL, path, &disk_info) == FILE_SYSTEM_NAME_NOT_FOUND);
}

static void test_directory_mutation_invalidates_cached_names(Fixture *fixture)
{
    FileSystemRequest source = {.arguments.query_path = "C:\\profile-new"};
    FileSystemRequest target = {.arguments.query_path = "C:\\profile-moved"};
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, source, FILE_SYSTEM_NAME_NOT_FOUND);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, target, FILE_SYSTEM_NAME_NOT_FOUND);
    ServerHandle directory = open_path(fixture, NULL, source.arguments.query_path, FILE_SYSTEM_DELETE_ACCESS,
        ALL_SHARING, FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, source, FILE_SYSTEM_SUCCESS).value.info.directory);
    FileSystemRequest rename = {.handle = directory, .arguments.rename = {target.arguments.query_path, false}};
    execute(fixture, NULL, FILE_SYSTEM_OP_RENAME, rename, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, source, FILE_SYSTEM_NAME_NOT_FOUND);
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, target, FILE_SYSTEM_SUCCESS).value.info.directory);
    FileSystemRequest remove = {.handle = directory, .arguments.delete_pending = true};
    execute(fixture, NULL, FILE_SYSTEM_OP_SET_DELETE, remove, FILE_SYSTEM_SUCCESS);
    close_file(fixture, NULL, directory);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, target, FILE_SYSTEM_NAME_NOT_FOUND);
}

#ifdef CARAFE_TEST_SAVE_LIFECYCLE
static unsigned directory_scans;
static unsigned entry_probes;
DIR *__real_opendir(const char *path);
FileSystemNativeEntryType __real_file_system_romfs_entry_type(const char *path);

FileSystemNativeEntryType __wrap_file_system_romfs_entry_type(const char *path)
{
    ++entry_probes;
    return __real_file_system_romfs_entry_type(path);
}

DIR *__wrap_opendir(const char *path)
{
    ++directory_scans;
    return __real_opendir(path);
}

static void test_cached_lookups(Fixture *fixture)
{
    FileSystemRequest query = {.arguments.query_path = "C:/cache-missing.dat"};
    unsigned scans = directory_scans;
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_NAME_NOT_FOUND);
    CHECK(directory_scans == scans + 1);
    unsigned probes = entry_probes;
    query.arguments.query_path = "C:/CACHE-MISSING.DAT";
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_NAME_NOT_FOUND);
    CHECK(directory_scans == scans + 1 && entry_probes == probes);

    char host[FILE_SYSTEM_PATH_CAPACITY];
    join_path(host, fixture->drive_c, "Cache-Missing.dat");
    ServerHandle file = open_path(fixture, NULL, "C:/Cache-Missing.dat", READ_WRITE | FILE_SYSTEM_DELETE_ACCESS,
                                  ALL_SHARING, 0, FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    query.arguments.query_path = "C:/Cache-Missing.dat";
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS);
    probes = entry_probes;
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_SUCCESS);
    CHECK(entry_probes == probes);
    FileSystemState *state = file_system_lock_state(fixture->runtime);
    CHECK(state && file_system_cached_type(state, host, NULL) == FILE_SYSTEM_NATIVE_ENTRY_FILE);
    file_system_unlock_state();
    FileSystemRequest destination = {.arguments.query_path = "C:/cached-new.dat"};
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, destination, FILE_SYSTEM_NAME_NOT_FOUND);
    FileSystemRequest rename = {.handle = file, .arguments.rename = {destination.arguments.query_path, false}};
    execute(fixture, NULL, FILE_SYSTEM_OP_RENAME, rename, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, destination, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, query, FILE_SYSTEM_NAME_NOT_FOUND);
    FileSystemRequest remove = {.handle = file, .arguments.delete_pending = true};
    execute(fixture, NULL, FILE_SYSTEM_OP_SET_DELETE, remove, FILE_SYSTEM_SUCCESS);
    close_file(fixture, NULL, file);
    execute(fixture, NULL, FILE_SYSTEM_OP_QUERY_PATH, destination, FILE_SYSTEM_NAME_NOT_FOUND);
}
#endif

static void test_medium_read_cache(Fixture *fixture)
{
    ServerHandle file = open_path(fixture, NULL, "C:/medium.dat", READ_WRITE | FILE_SYSTEM_DELETE_ACCESS,
                                  ALL_SHARING, FILE_SYSTEM_OPEN_DELETE_ON_CLOSE, FILE_SYSTEM_CREATE_NEW,
                                  FILE_SYSTEM_SUCCESS);
    FileSystemRequest truncate = {.handle = file, .arguments.truncate_size = FILE_SYSTEM_READ_BLOCK + 1};
    execute(fixture, NULL, FILE_SYSTEM_OP_TRUNCATE, truncate, FILE_SYSTEM_SUCCESS);
    unsigned char *data = malloc(FILE_SYSTEM_READ_BLOCK);
    CHECK(data);
    FileSystemRequest read = {.handle = file, .arguments.read = {data, FILE_SYSTEM_READ_BLOCK, 1, 0}};
    FileSystemState *state = file_system_lock_state(fixture->runtime);
    CHECK(state);
    size_t before = state->read_victim;
    file_system_unlock_state();
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_SUCCESS).io.information ==
              FILE_SYSTEM_READ_BLOCK);
        state = file_system_lock_state(fixture->runtime);
        CHECK(state && state->read_victim == (before + 2) % FILE_SYSTEM_READ_SLOTS);
        file_system_unlock_state();
    }
    free(data);
    close_file(fixture, NULL, file);
}

typedef struct TestDevice {
    const char *expected_suffix;
    unsigned opened;
    unsigned closed;
} TestDevice;

static FileSystemStatus open_device(void *context, GuestProcess *process, const char *suffix,
                                     const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action)
{
    (void)process;
    TestDevice *device = context;
    CHECK(!strcmp(suffix, device->expected_suffix));
    CHECK(request->disposition == FILE_SYSTEM_OPEN_EXISTING);
    ++device->opened;
    *out_device = device;
    *out_action = FILE_SYSTEM_OPENED;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus dispatch_device(void *context, void *device, FileSystemOperation operation,
                                         const FileSystemRequest *request, FileSystemReply *reply)
{
    CHECK(context == device);
    if (operation != FILE_SYSTEM_OP_READ)
        return FILE_SYSTEM_NOT_SUPPORTED;
    if (!request->arguments.read.size)
        return FILE_SYSTEM_PENDING;
    *(char *)request->arguments.read.buffer = 'D';
    reply->io.information = 1;
    return FILE_SYSTEM_SUCCESS;
}

static void close_device(void *context, void *device)
{
    CHECK(context == device);
    ++((TestDevice *)device)->closed;
}

static void test_devices(Fixture *fixture)
{
    ServerHandle null_device = open_path(fixture, NULL, "\\??\\NUL", READ_WRITE, ALL_SHARING, 0,
                                          FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    char data;
    FileSystemRequest null_read = {.handle = null_device, .arguments.read = {&data, 1, 0, 0}};
    execute(fixture, NULL, FILE_SYSTEM_OP_READ, null_read, FILE_SYSTEM_END_OF_FILE);
    FileSystemRequest null_write = {.handle = null_device, .arguments.write = {"ignored", 7, 0, 0}};
    CHECK(execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, null_write, FILE_SYSTEM_SUCCESS).io.information == 7);
    close_file(fixture, NULL, null_device);

    TestDevice parent = {.expected_suffix = "\\other"};
    TestDevice child = {.expected_suffix = "\\Endpoint"};
    static const FileSystemDeviceOps operations = {open_device, dispatch_device, close_device};
    CHECK(file_system_register_device(fixture->runtime, "\\Device\\Bus", &operations, &parent) == FILE_SYSTEM_SUCCESS);
    CHECK(file_system_register_device(fixture->runtime, "\\Device\\Bus\\Pipe", &operations, &child) == FILE_SYSTEM_SUCCESS);
    CHECK(file_system_register_device(fixture->runtime, "\\DEVICE\\bus", &operations, &parent) == FILE_SYSTEM_NAME_COLLISION);
    ServerHandle first = open_path(fixture, &fixture->first, "\\device\\BUS\\pipe\\Endpoint",
        FILE_SYSTEM_READ_DATA, ALL_SHARING, 0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    ServerHandle second = open_path(fixture, &fixture->second, "\\Device\\Bus\\other",
        FILE_SYSTEM_READ_DATA, ALL_SHARING, 0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    open_path(fixture, NULL, "\\Device\\BusOther", FILE_SYSTEM_READ_DATA, ALL_SHARING, 0,
              FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_PATH_NOT_FOUND);
    FileSystemRequest request = {.handle = first, .arguments.read = {&data, 1, 0, 0}};
    CHECK(execute(fixture, &fixture->first, FILE_SYSTEM_OP_READ, request, FILE_SYSTEM_SUCCESS).io.information == 1);
    CHECK(data == 'D');
    request.arguments.read.size = 0;
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_READ, request, FILE_SYSTEM_PENDING);
    CHECK(file_system_unregister_device(fixture->runtime, "\\Device\\Bus\\Pipe") == FILE_SYSTEM_SUCCESS);
    execute(fixture, &fixture->first, FILE_SYSTEM_OP_CLOSE, (FileSystemRequest){.handle = first}, FILE_SYSTEM_INVALID_HANDLE);
    CHECK(runtime_notify_process_exited(fixture->runtime, &fixture->second) == RUNTIME_STATUS_OK);
    execute(fixture, &fixture->second, FILE_SYSTEM_OP_CLOSE, (FileSystemRequest){.handle = second}, FILE_SYSTEM_INVALID_HANDLE);
    CHECK(parent.opened == 1 && parent.closed == 1 && child.opened == 1 && child.closed == 1);
    CHECK(file_system_unregister_device(fixture->runtime, "\\Device\\Bus") == FILE_SYSTEM_SUCCESS);
}

typedef struct TestOverlay {
    const char *root;
    unsigned writes;
} TestOverlay;

static FileSystemStatus resolve_overlay(void *context, GuestProcess *process, char drive, const char *relative,
                                         bool modifying, char *out_path, size_t capacity)
{
    (void)process;
    TestOverlay *overlay = context;
    if (drive != 'C')
        return FILE_SYSTEM_NOT_SUPPORTED;
    if (!strcmp(relative, "hidden.bin"))
        return FILE_SYSTEM_NAME_NOT_FOUND;
    if (strcmp(relative, "mounted.bin"))
        return FILE_SYSTEM_NOT_SUPPORTED;
    overlay->writes += modifying;
    int written = snprintf(out_path, capacity, "%s/routed.bin", overlay->root);
    return written >= 0 && (size_t)written < capacity ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NAME_TOO_LONG;
}

static void test_overlay(Fixture *fixture)
{
    make_file(fixture, "C:\\hidden.bin");
    TestOverlay overlay = {.root = fixture->root};
    static const FileSystemOverlayProvider provider = {resolve_overlay};
    CHECK(file_system_register_overlay(fixture->runtime, &provider, &overlay) == FILE_SYSTEM_SUCCESS);
    CHECK(file_system_register_overlay(fixture->runtime, &provider, &overlay) == FILE_SYSTEM_NAME_COLLISION);
    make_file(fixture, "C:\\mounted.bin");
    CHECK(overlay.writes == 1);
    open_path(fixture, NULL, "C:\\hidden.bin", FILE_SYSTEM_READ_DATA, ALL_SHARING,
              0, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_NAME_NOT_FOUND);
    char output[FILE_SYSTEM_PATH_CAPACITY], expected[FILE_SYSTEM_PATH_CAPACITY];
    join_path(expected, fixture->root, "routed.bin");
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\mounted.bin", false, output,
                                 sizeof(output)) == FILE_SYSTEM_SUCCESS && !strcmp(output, expected));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\Game", false, output,
                                 sizeof(output)) == FILE_SYSTEM_SUCCESS);
    CHECK(file_system_unregister_overlay(fixture->runtime, &overlay) == FILE_SYSTEM_SUCCESS);
    CHECK(!unlink(expected));
}

static void test_file_section(Fixture *fixture)
{
    ServerHandle file = open_path(fixture, NULL, "C:\\section.bin", READ_WRITE, ALL_SHARING, 0,
                                   FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    static const MemoryProtection protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE;
    FileSystemRequest write = {.handle = file, .arguments.write = {"map", 3, 0, 0}};
    execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_SUCCESS);
    char section_path[FILE_SYSTEM_PATH_CAPACITY], alias_path[FILE_SYSTEM_PATH_CAPACITY];
    char other_path[FILE_SYSTEM_PATH_CAPACITY];
    join_path(section_path, fixture->drive_c, "section.bin");
    join_path(alias_path, fixture->drive_c, "section-alias.bin");
    join_path(other_path, fixture->drive_c, "stat-unrelated.bin");
    ServerHandle other = open_path(fixture, NULL, "C:\\stat-unrelated.bin", READ_WRITE, ALL_SHARING, 0,
                                    FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_SUCCESS);
    FileSystemState *state = file_system_lock_state(fixture->runtime);
    struct stat info;
    CHECK(state && file_system_drain_writes(state) == FILE_SYSTEM_SUCCESS);
    CHECK(!link(section_path, alias_path));
    CHECK(!file_system_cached_stat(state, section_path, &info) && info.st_size == 3);
    CHECK(!file_system_cached_stat(state, alias_path, &info) && info.st_size == 3);
    file_system_unlock_state();
    SectionObject *section;
    CHECK(memory_section_create_file(fixture->runtime, NULL, file, MEMORY_PAGE_SIZE, protection,
                                     &section) == RUNTIME_STATUS_OK);
    state = file_system_lock_state(fixture->runtime);
    CHECK(state && state->sections);
    CHECK(!file_system_cached_stat(state, section_path, &info) && info.st_size == MEMORY_PAGE_SIZE);
    CHECK(!file_system_cached_stat(state, alias_path, &info) && info.st_size == MEMORY_PAGE_SIZE);
    CHECK(!file_system_cached_stat(state, other_path, &info) && info.st_size == 0);
    CHECK(!truncate(other_path, 1));
    CHECK(!file_system_cached_stat(state, other_path, &info) && info.st_size == 0);
    file_system_unlock_state();
    write.handle = other;
    execute(fixture, NULL, FILE_SYSTEM_OP_WRITE, write, FILE_SYSTEM_SUCCESS);
    state = file_system_lock_state(fixture->runtime);
    CHECK(state && file_system_drain_writes(state) == FILE_SYSTEM_SUCCESS);
    CHECK(!file_system_cached_stat(state, other_path, &info) && info.st_size == 3);
    file_system_unlock_state();
    close_file(fixture, NULL, other);
    CHECK(!unlink(other_path));
    GuestMemoryContext *memory;
    CHECK(memory_context_get(fixture->runtime, NULL, &memory) == RUNTIME_STATUS_OK);
    MemoryView view;
    CHECK(memory_section_map(memory, section, &(MemoryPlacement){0}, 0, 0, protection, &view) == RUNTIME_STATUS_OK);
    char *data = (char *)(uintptr_t)view.address;
    CHECK(!memcmp(data, "map", 3) && data[3] == 0);
    execute(fixture, NULL, FILE_SYSTEM_OP_TRUNCATE, (FileSystemRequest){.handle = file, .arguments.truncate_size = 0},
            FILE_SYSTEM_USER_MAPPED_FILE);
    close_file(fixture, NULL, file);
    memcpy(data, "MAP", 3);
    file = open_path(fixture, NULL, "C:\\section.bin", FILE_SYSTEM_READ_DATA, ALL_SHARING, 0,
                     FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    char actual[3];
    FileSystemRequest read = {.handle = file, .arguments.read = {actual, sizeof(actual), 0, 0}};
    execute(fixture, NULL, FILE_SYSTEM_OP_READ, read, FILE_SYSTEM_SUCCESS);
    CHECK(!memcmp(actual, "MAP", 3));
    CHECK(memory_section_unmap(memory, view.address) == RUNTIME_STATUS_OK);
    CHECK(memory_section_release(section) == RUNTIME_STATUS_OK);
    close_file(fixture, NULL, file);
    CHECK(!unlink(alias_path));
}

static void test_export_descriptor(Fixture *fixture)
{
    const char name[] = "C:\\section.bin";
    ServerHandle file = open_path(fixture, &fixture->first, name, FILE_SYSTEM_READ_DATA, ALL_SHARING,
                                  FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemDescriptor exported;
    CHECK(file_system_export_descriptor(fixture->runtime, &fixture->second, file, 0, false, &exported) ==
          FILE_SYSTEM_INVALID_HANDLE);
    CHECK(file_system_export_descriptor(fixture->runtime, &fixture->first, file, FILE_SYSTEM_WRITE_DATA, false,
                                        &exported) == FILE_SYSTEM_ACCESS_DENIED);
    CHECK(file_system_export_descriptor(fixture->runtime, &fixture->first, file, FILE_SYSTEM_READ_DATA, true,
                                        &exported) == FILE_SYSTEM_SUCCESS);
    CHECK(exported.descriptor >= 0 && exported.access == FILE_SYSTEM_READ_DATA &&
          exported.options == FILE_SYSTEM_OPEN_NON_DIRECTORY);
    const char expected[] = "\\??\\C:\\section.bin";
    CHECK(exported.name_length == sizeof(expected) - 1);
    for (size_t index = 0; index < exported.name_length; ++index)
        CHECK(exported.name[index] == (uint16_t)expected[index]);
    free(exported.name);
    close_file(fixture, &fixture->first, file);
    char data[3];
    CHECK(pread(exported.descriptor, data, sizeof(data), 0) == (ssize_t)sizeof(data));
    CHECK(!memcmp(data, "MAP", sizeof(data)) && !close(exported.descriptor));
}

static void remove_fixture(Fixture *fixture)
{
    CHECK(runtime_destroy(fixture->runtime) == RUNTIME_STATUS_OK);
    static const char *const files[] = {
        "Game/Éclair.TXT", "Game/ÉLAN.txt", "Game/NoExt", "Game/Long File Name.txt", "hidden.bin", "section.bin"
    };
    char path[FILE_SYSTEM_PATH_CAPACITY];
    for (size_t index = 0; index < sizeof(files) / sizeof(*files); ++index) {
        join_path(path, fixture->drive_c, files[index]);
        CHECK(!unlink(path));
    }
    join_path(path, fixture->drive_c, "Game");
    CHECK(!rmdir(path));
    CHECK(!rmdir(fixture->drive_c));
    CHECK(!rmdir(fixture->root));
}

static void test_directory_read_layers(Fixture *fixture)
{
    char host_root[FILE_SYSTEM_PATH_CAPACITY], packaged_root[FILE_SYSTEM_PATH_CAPACITY];
    char host_directory[FILE_SYSTEM_PATH_CAPACITY], packaged_directory[FILE_SYSTEM_PATH_CAPACITY];
    char host_copy[FILE_SYSTEM_PATH_CAPACITY], packaged_copy[FILE_SYSTEM_PATH_CAPACITY];
    char packaged_only[FILE_SYSTEM_PATH_CAPACITY];
    char packaged_fonts[FILE_SYSTEM_PATH_CAPACITY], packaged_font[FILE_SYSTEM_PATH_CAPACITY];
    join_path(host_root, fixture->root, "Host");
    join_path(packaged_root, fixture->root, "Packaged");
    join_path(host_directory, host_root, "game");
    join_path(packaged_directory, packaged_root, "GAME");
    join_path(host_copy, host_directory, "shared.dat");
    join_path(packaged_copy, packaged_directory, "SHARED.DAT");
    join_path(packaged_only, packaged_directory, "asset.dat");
    join_path(packaged_fonts, packaged_root, "Fonts");
    join_path(packaged_font, packaged_fonts, "bundled.ttf");
    CHECK(!mkdir(host_root, 0700) && !mkdir(packaged_root, 0700));
    CHECK(!mkdir(host_directory, 0700) && !mkdir(packaged_directory, 0700));
    CHECK(!mkdir(packaged_fonts, 0700));
    FILE *stream = fopen(host_copy, "wb");
    CHECK(stream && fputs("host", stream) >= 0 && !fclose(stream));
    stream = fopen(packaged_copy, "wb");
    CHECK(stream && fputs("packaged", stream) >= 0 && !fclose(stream));
    stream = fopen(packaged_only, "wb");
    CHECK(stream && fputs("asset", stream) >= 0 && !fclose(stream));
    stream = fopen(packaged_font, "wb");
    CHECK(stream && fputs("font", stream) >= 0 && !fclose(stream));
    CHECK(file_system_index_romfs_root(packaged_root) == RUNTIME_STATUS_OK);

    FileSystemState *state = file_system_lock_state(fixture->runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = host_root;
    state->drive_c_read_layers[1] = packaged_root;
    file_system_unlock_state();

    CHECK(open_path(fixture, NULL, "C:\\Fonts", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_CREATE_NEW, FILE_SYSTEM_NAME_COLLISION) == SERVER_HANDLE_INVALID);
    char upper_fonts[FILE_SYSTEM_PATH_CAPACITY];
    join_path(upper_fonts, fixture->drive_c, "Fonts");
    CHECK(access(upper_fonts, F_OK) == -1 && errno == ENOENT);
    ServerHandle font = open_path(fixture, NULL, "C:\\fonts\\BUNDLED.TTF", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    char content[sizeof("font")] = {0};
    FileSystemRequest read_font = {.handle = font, .arguments.read = {.buffer = content, .size = sizeof("font") - 1}};
    execute(fixture, NULL, FILE_SYSTEM_OP_READ, read_font, FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(content, "font"));
    close_file(fixture, NULL, font);

    ServerHandle directory = open_path(fixture, NULL, "C:\\Game", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    static const uint16_t shared_mask[] = u"shared.dat", asset_mask[] = u"asset.dat";
    FileSystemDirectoryEntry entries[2];
    FileSystemRequest request = {.handle = directory, .arguments.enumerate = {
        .mask = shared_mask, .mask_length = sizeof(shared_mask) / sizeof(*shared_mask) - 1,
        .entries = entries, .capacity = 2, .restart = true
    }};
    FileSystemReply reply = execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    CHECK(reply.io.information == 1 && entries[0].info.size == sizeof("host") - 1);
    request.arguments.enumerate.mask = asset_mask;
    request.arguments.enumerate.mask_length = sizeof(asset_mask) / sizeof(*asset_mask) - 1;
    reply = execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_SUCCESS);
    CHECK(reply.io.information == 1 && entries[0].info.size == sizeof("asset") - 1);
    close_file(fixture, NULL, directory);
    request.handle = open_path(fixture, NULL, "Z:\\Host\\game", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    execute(fixture, NULL, FILE_SYSTEM_OP_ENUMERATE, request, FILE_SYSTEM_NO_SUCH_FILE);
    close_file(fixture, NULL, request.handle);

    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\Game\\asset.dat", false, resolved,
                                 sizeof(resolved)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strcmp(resolved, packaged_only));
    CHECK(file_system_romfs_entry_type(packaged_only) == FILE_SYSTEM_NATIVE_ENTRY_FILE);
    CHECK(file_system_romfs_entry_type(packaged_directory) == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY);
    char relocated[FILE_SYSTEM_PATH_CAPACITY];
    join_path(relocated, fixture->root, "Relocated");
    CHECK(!rename(packaged_root, relocated));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\game\\ASSET.DAT", false, resolved,
                                 sizeof(resolved)) == FILE_SYSTEM_SUCCESS && !strcmp(resolved, packaged_only));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\game\\missing.dat", false, resolved,
                                 sizeof(resolved)) == FILE_SYSTEM_NAME_NOT_FOUND);
    CHECK(!rename(relocated, packaged_root));
    CHECK(file_system_nt_to_host(fixture->runtime, NULL, "C:\\Game\\asset.dat", true, resolved,
                                 sizeof(resolved)) == FILE_SYSTEM_SUCCESS);
    CHECK(!strncmp(resolved, fixture->drive_c, strlen(fixture->drive_c)));
    make_file(fixture, "C:\\Game\\new.dat");
    join_path(resolved, host_directory, "new.dat");
    CHECK(access(resolved, F_OK) == -1 && errno == ENOENT);
    join_path(resolved, packaged_directory, "new.dat");
    CHECK(access(resolved, F_OK) == -1 && errno == ENOENT);
    join_path(resolved, fixture->drive_c, "Game/new.dat");
    CHECK(!unlink(resolved));
    make_file(fixture, "C:\\Fonts\\new.ttf");
    join_path(resolved, fixture->drive_c, "Fonts/new.ttf");
    CHECK(!unlink(resolved) && !rmdir(upper_fonts));

    join_path(resolved, fixture->drive_c, "Fonts");
    stream = fopen(resolved, "wb");
    CHECK(stream && !fclose(stream));
    CHECK(open_path(fixture, NULL, "C:\\Fonts\\bundled.ttf", FILE_SYSTEM_READ_DATA, ALL_SHARING,
        FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_NOT_A_DIRECTORY) == SERVER_HANDLE_INVALID);
    CHECK(!unlink(resolved));

    file_system_release_romfs_index();
    state = file_system_lock_state(fixture->runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = NULL;
    state->drive_c_read_layers[1] = NULL;
    file_system_invalidate_stats(state);
    file_system_unlock_state();
    CHECK(!unlink(host_copy) && !unlink(packaged_copy) && !unlink(packaged_only) && !unlink(packaged_font));
    CHECK(!rmdir(packaged_fonts));
    CHECK(!rmdir(host_directory) && !rmdir(packaged_directory));
    CHECK(!rmdir(host_root) && !rmdir(packaged_root));
}

typedef struct SaveCommitFixture {
    FileSystemOpenFile *writer;
    FileSystemOpenFile *second_writer;
    FileSystemOpenFile *reader;
    bool fail_commit;
    unsigned commits;
} SaveCommitFixture;

static RuntimeStatus inspect_save_commit(void *context)
{
    SaveCommitFixture *fixture = context;
    CHECK(fixture->writer->descriptor == -1 && fixture->second_writer->descriptor == -1);
    CHECK(fixture->writer->descriptor_suspended && fixture->second_writer->descriptor_suspended);
    CHECK(fixture->reader->descriptor >= 0);
    char data[4];
    CHECK(pread(fixture->reader->descriptor, data, sizeof(data), 3) == (ssize_t)sizeof(data));
    CHECK(!memcmp(data, "save", sizeof(data)));
    ++fixture->commits;
    return fixture->fail_commit ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static void test_quiesced_save_commit(Fixture *runtime_fixture)
{
    char directory[] = "save:/carafe-host-XXXXXX";
    bool created_root = mkdir("save:", 0700) == 0;
    CHECK(created_root || errno == EEXIST);
    CHECK(mkdtemp(directory));
    char first_path[FILE_SYSTEM_PATH_CAPACITY], second_path[FILE_SYSTEM_PATH_CAPACITY];
    join_path(first_path, directory, "first");
    join_path(second_path, directory, "second");
    FileSystemOpenFile second_writer = {
        .path = second_path, .descriptor = open(second_path, O_WRONLY | O_CREAT | O_EXCL, 0600),
        .descriptor_mode = O_WRONLY, .position = 51
    };
    FileSystemOpenFile writer = {
        .next = &second_writer, .path = first_path, .descriptor = open(first_path, O_RDWR | O_CREAT | O_EXCL, 0600),
        .descriptor_mode = O_RDWR, .position = 73
    };
    FileSystemOpenFile reader = {
        .next = &writer, .path = first_path, .descriptor = open(first_path, O_RDONLY), .descriptor_mode = O_RDONLY
    };
    CHECK(reader.descriptor >= 0 && writer.descriptor >= 0 && second_writer.descriptor >= 0);
    CHECK(lseek(writer.descriptor, 2, SEEK_SET) == 2);
    CHECK(lseek(second_writer.descriptor, 19, SEEK_SET) == 19);
    FileSystemState *state = file_system_lock_state(runtime_fixture->runtime);
    CHECK(state && !state->files);
    state->files = &reader;
    size_t written;
    CHECK(file_system_cache_write(state, &writer, 3, "save", 4, &written) == FILE_SYSTEM_SUCCESS && written == 4);
    CHECK(state->save_dirty && state->save_dirty_bytes == 4 && state->write_size == 4);

    SaveCommitFixture fixture = {&writer, &second_writer, &reader, true, 0};
    CHECK(file_system_commit_save_locked(state, inspect_save_commit, &fixture) == FILE_SYSTEM_IO_DEVICE_ERROR);
    CHECK(state->save_dirty && !state->write_size && fixture.commits == 1);
    CHECK(lseek(writer.descriptor, 0, SEEK_CUR) == 2 && writer.position == 73);
    CHECK(lseek(second_writer.descriptor, 0, SEEK_CUR) == 19 && second_writer.position == 51);
    fixture.fail_commit = false;
    CHECK(file_system_commit_save_locked(state, inspect_save_commit, &fixture) == FILE_SYSTEM_SUCCESS);
    CHECK(!state->save_dirty && !state->save_dirty_bytes && fixture.commits == 2);
    CHECK(lseek(writer.descriptor, 0, SEEK_CUR) == 2 && writer.position == 73);
    CHECK(lseek(second_writer.descriptor, 0, SEEK_CUR) == 19 && second_writer.position == 51);

    CHECK(file_system_cache_write(state, &writer, 7, "!", 1, &written) == FILE_SYSTEM_SUCCESS && written == 1);
    file_system_unlock_state();
    CHECK(file_system_commit_save_quiesced(runtime_fixture->runtime) == FILE_SYSTEM_SUCCESS);
    char suffix;
    CHECK(pread(reader.descriptor, &suffix, 1, 7) == 1 && suffix == '!');
    state = file_system_lock_state(runtime_fixture->runtime);
    CHECK(state && !state->save_dirty && !state->write_size);
    state->files = NULL;
    file_system_unlock_state();
    CHECK(!close(reader.descriptor) && !close(writer.descriptor) && !close(second_writer.descriptor));
    CHECK(!unlink(first_path) && !unlink(second_path) && !rmdir(directory));
    if (created_root)
        CHECK(!rmdir("save:"));
}

static void test_native_volume_paths(void)
{
    CHECK(!strcmp(file_system_native_volume_path("romfs:/switch/wine/drive_c/users/default"), "save:/"));
    CHECK(!strcmp(file_system_native_volume_path("sdmc:/switch/wine/drive_c"), "save:/"));
    CHECK(!strcmp(file_system_native_volume_path("save:/switch/wine/drive_c/windows"), "save:/"));
    const char *const other_paths[] = {
        "sdmc:/Games/example", "romfs:/switch/wine/drive_cache", "romfs:/switch/wine/share", "ums0:/Games"
    };
    for (size_t index = 0; index < sizeof(other_paths) / sizeof(*other_paths); ++index)
        CHECK(file_system_native_volume_path(other_paths[index]) == other_paths[index]);
}

#ifdef CARAFE_TEST_SAVE_LIFECYCLE
void test_horizon_reparse_probe(void);
void test_save_file_times(RuntimeContext *runtime);
void test_device_read_cache(RuntimeContext *runtime);
void test_save_lifecycle(RuntimeContext *runtime);
void test_restart_save_commit(RuntimeContext *runtime);
#endif

void test_game_pak(RuntimeContext *runtime, const char *root_dir, const char *drive_c);
void test_game_pak_suite_extended(RuntimeContext *runtime, const char *root);

int main(void)
{
    Fixture fixture = {0};
    start_fixture(&fixture);
    test_paths(&fixture);
    test_bundled_resources(&fixture);
    test_directory_cursor(&fixture);
    test_directory_read_layers(&fixture);
    test_sharing_and_locks(&fixture);
    test_identity(&fixture);
    test_namespace_handle_without_data_access(&fixture);
    test_cache_and_mutation(&fixture);
    test_medium_read_cache(&fixture);
    test_quiesced_save_commit(&fixture);
    test_native_volume_paths();
#ifdef CARAFE_TEST_SAVE_LIFECYCLE
    test_horizon_reparse_probe();
    test_cached_lookups(&fixture);
    test_save_file_times(fixture.runtime);
    test_device_read_cache(fixture.runtime);
    test_save_lifecycle(fixture.runtime);
    test_restart_save_commit(fixture.runtime);
#endif
    test_directory_mutation_invalidates_cached_names(&fixture);
    test_file_section(&fixture);
    test_export_descriptor(&fixture);
    test_devices(&fixture);
    test_overlay(&fixture);
    test_game_pak(fixture.runtime, fixture.root, fixture.drive_c);
    test_game_pak_suite_extended(fixture.runtime, fixture.root);
    remove_fixture(&fixture);
    return EXIT_SUCCESS;
}
